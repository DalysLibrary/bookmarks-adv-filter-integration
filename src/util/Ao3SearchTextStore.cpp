#include <Arduino.h>
#include <HalStorage.h>
#include <Logging.h>

#include <algorithm>
#include <cstring>
#include <memory>

#include "Ao3SearchText.h"

namespace ao3text {
namespace {

bool parsePrefix(const char prefix[9], uint32_t& hash) {
  char line[10];
  memcpy(line, prefix, 9);
  line[9] = '\0';
  const char* rest = nullptr;
  return parseLine(line, hash, &rest);
}

}  // namespace

bool appendLine(uint32_t hash, const char* path, const char* text) {
  char line[kMaxLineBytes];
  const size_t n = formatLine(line, sizeof(line), hash, path, text);
  if (n == 0) return false;

  if (!Storage.exists(kSearchTextPath)) {
    HalFile created;
    if (!Storage.openFileForWrite("AO3T", kSearchTextPath, created)) return false;
    created.close();
  }
  HalFile f = Storage.open(kSearchTextPath, O_RDWR);
  if (!f) return false;
  f.seek(f.size());
  const size_t written = f.write(reinterpret_cast<const uint8_t*>(line), n);
  f.close();
  return written == n;
}

bool pruneToHashes(const std::vector<uint32_t>& liveHashes) {
  if (!Storage.exists(kSearchTextPath)) return true;

  const char* tempPath = "/.crosspoint/ao3_tag_text.tsv.tmp";
  const char* backupPath = "/.crosspoint/ao3_tag_text.tsv.bak";
  Storage.remove(tempPath);

  HalFile in;
  if (!Storage.openFileForRead("AO3T", kSearchTextPath, in)) return false;

  HalFile out;
  if (!Storage.openFileForWrite("AO3T", tempPath, out)) {
    in.close();
    return false;
  }

  bool writeOk = true;
  uint8_t outBuf[512];
  size_t outLen = 0;
  const auto flushOut = [&]() {
    if (!writeOk || outLen == 0) return;
    if (out.write(outBuf, outLen) != outLen) writeOk = false;
    outLen = 0;
  };
  const auto emit = [&](const uint8_t* data, size_t len) {
    for (size_t i = 0; writeOk && i < len; ++i) {
      outBuf[outLen++] = data[i];
      if (outLen == sizeof(outBuf)) flushOut();
    }
  };

  char prefix[9];
  uint8_t prefixLen = 0;
  bool keep = false;
  const auto decide = [&]() {
    uint32_t hash = 0;
    keep = prefixLen == sizeof(prefix) && parsePrefix(prefix, hash) &&
           std::binary_search(liveHashes.begin(), liveHashes.end(), hash);
    if (keep) emit(reinterpret_cast<const uint8_t*>(prefix), sizeof(prefix));
  };
  const auto finishLine = [&]() {
    if (keep) emit(reinterpret_cast<const uint8_t*>("\n"), 1);
    prefixLen = 0;
    keep = false;
  };

  char chunk[512];
  int got;
  int rounds = 0;
  while (writeOk && (got = in.read(chunk, sizeof(chunk))) > 0) {
    for (int i = 0; writeOk && i < got; ++i) {
      const char c = chunk[i];
      if (c == '\n') {
        finishLine();
      } else if (c != '\r' && prefixLen < sizeof(prefix)) {
        prefix[prefixLen++] = c;
        if (prefixLen == sizeof(prefix)) decide();
      } else if (keep) {
        emit(reinterpret_cast<const uint8_t*>(&c), 1);
      }
    }
    if ((++rounds & 7) == 0) yield();
  }
  if (writeOk && prefixLen != 0) {
    if (prefixLen < sizeof(prefix)) decide();
    if (keep) emit(reinterpret_cast<const uint8_t*>("\n"), 1);
  }
  flushOut();
  in.close();
  out.close();

  if (!writeOk) {
    Storage.remove(tempPath);
    return false;
  }

  // Replace with a rollback path so a failed rename never destroys the existing search file.
  Storage.remove(backupPath);
  if (!Storage.rename(kSearchTextPath, backupPath)) {
    Storage.remove(tempPath);
    return false;
  }
  if (!Storage.rename(tempPath, kSearchTextPath)) {
    Storage.rename(backupPath, kSearchTextPath);
    Storage.remove(tempPath);
    return false;
  }
  Storage.remove(backupPath);
  return true;
}

void loadHashes(std::vector<uint32_t>& out) {
  out.clear();
  if (!Storage.exists(kSearchTextPath)) return;
  HalFile f;
  if (!Storage.openFileForRead("AO3T", kSearchTextPath, f)) return;
  const size_t estimatedRows = std::min(kSearchBookCapacity, std::max<size_t>(16, f.size() / 128));
  if (out.capacity() < estimatedRows) out.reserve(estimatedRows);

  // Only the fixed nine-byte prefix is needed. Do not buffer the rest of a
  // Windows-generated row: a complete dc:subject list can be many kilobytes.
  char prefix[9];
  uint8_t prefixLen = 0;
  const auto finishLine = [&]() {
    uint32_t hash = 0;
    if (prefixLen == sizeof(prefix) && parsePrefix(prefix, hash)) out.push_back(hash);
    prefixLen = 0;
  };
  char chunk[512];
  int got;
  int rounds = 0;
  while ((got = f.read(chunk, sizeof(chunk))) > 0) {
    for (int i = 0; i < got; ++i) {
      const char c = chunk[i];
      if (c == '\n') finishLine();
      else if (c != '\r' && prefixLen < sizeof(prefix)) prefix[prefixLen++] = c;
    }
    if ((++rounds & 7) == 0) yield();
  }
  if (prefixLen != 0) finishLine();
  f.close();

  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
}

void collectHits(const ao3search::Query& query, HitVector& hits) {
  hits.clear();
  if (query.empty() || !Storage.exists(kSearchTextPath)) return;
  if (hits.capacity() < kSearchBookCapacity) hits.reserve(kSearchBookCapacity);
  HalFile f;
  if (!Storage.openFileForRead("AO3T", kSearchTextPath, f)) return;

  // Search arbitrarily long PC-generated rows with bounded memory. The tail
  // overlap is larger than the longest retained query term even when every
  // source character is four-byte UTF-8, so words and phrases crossing a
  // chunk boundary still match.
  constexpr size_t kRawBytes = 512;
  constexpr size_t kOverlapBytes = 224;
  struct Work {
    char prefix[9];
    uint8_t prefixLen = 0;
    uint32_t hash = 0;
    bool valid = false;
    char raw[512];
    size_t rawLen = 0;
    char folded[513];
    uint8_t mask = 0;
  };
  auto work = std::unique_ptr<Work>(new Work());
  uint16_t seq = 0;
  bool warned = false;

  const auto searchChunk = [&]() {
    if (!work->valid || work->rawLen == 0) return;
    ao3search::foldInto(work->folded, sizeof(work->folded), work->raw, work->rawLen);
    work->mask = static_cast<uint8_t>(work->mask | query.foundMask(work->folded));
  };
  const auto compactChunk = [&]() {
    searchChunk();
    const size_t keep = std::min(work->rawLen, kOverlapBytes);
    if (keep != 0) memmove(work->raw, work->raw + work->rawLen - keep, keep);
    work->rawLen = keep;
  };
  const auto finishLine = [&]() {
    if (work->valid) searchChunk();
    if (work->valid) {
    if (hits.size() >= kMaxHits) {
      resolveHits(hits);  // squeeze out old duplicates; the newest line of each book is kept
      if (hits.size() >= kMaxHits) {
        if (!warned) {
          warned = true;
          LOG_ERR("AO3T", "tag file exceeds combined library search capacity; run Library Cleanup");
        }
          work->prefixLen = 0;
          work->valid = false;
          work->rawLen = 0;
          work->mask = 0;
          return;
        }
      }
      hits.push_back(Hit{work->hash, seq++, work->mask});
    }
    work->prefixLen = 0;
    work->valid = false;
    work->rawLen = 0;
    work->mask = 0;
  };

  char chunk[512];
  int got;
  int rounds = 0;
  while ((got = f.read(chunk, sizeof(chunk))) > 0) {
    for (int i = 0; i < got; ++i) {
      const char c = chunk[i];
      if (c == '\n') {
        finishLine();
        continue;
      }
      if (c == '\r') continue;
      if (work->prefixLen < sizeof(work->prefix)) {
        work->prefix[work->prefixLen++] = c;
        if (work->prefixLen == sizeof(work->prefix)) {
          work->valid = parsePrefix(work->prefix, work->hash);
        }
        continue;
      }
      if (!work->valid) continue;
      work->raw[work->rawLen++] = c;
      if (work->rawLen == kRawBytes) compactChunk();
    }
    if ((++rounds & 7) == 0) yield();
  }
  if (work->prefixLen != 0 || work->rawLen != 0) finishLine();
  f.close();

  resolveHits(hits);
}

}  // namespace ao3text
