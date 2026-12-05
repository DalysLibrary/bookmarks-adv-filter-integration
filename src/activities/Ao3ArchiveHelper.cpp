#include "../Ao3Paths.h"
#include "Ao3ArchiveHelper.h"
#include "Ao3LibraryMetadata.h"
#include "CrossPointState.h"

#include <ArduinoJson.h>
#include <HalStorage.h>
#include <Logging.h>

#include <cstring>
#include <functional>
#include <memory>
#include <string>

#include "Ao3Librarian.h"
#include "Ao3LibraryQuery.h"
#include "Ao3MarkedForLaterStore.h"
#include "Ao3NewChaptersStore.h"
#include "Ao3WipsStore.h"
#include "RecentBooksStore.h"

namespace {

std::string loadAo3FolderSetting() {
    const char* path = "/.crosspoint/ao3_settings.json";
    if (!Storage.exists(path)) return "";
    String json = Storage.readFile(path);
    if (json.isEmpty()) return "";
    JsonDocument doc;
    if (deserializeJson(doc, json)) return "";
    return doc["ao3Folder"] | "";
    }

    std::string cachePathFor(const std::string& path) {
    return "/.crosspoint/epub_" + std::to_string(std::hash<std::string>{}(path));
    }

    void repointDashboardStores(const std::string& oldPath, const std::string& newPath) {
        // Load first so the update works on current data and the save persists it.
        MARKED_FOR_LATER_STORE.loadFromFile();
        MARKED_FOR_LATER_STORE.updatePath(oldPath, newPath);
        NEW_CHAPTERS_STORE.loadFromFile();
        NEW_CHAPTERS_STORE.updatePath(oldPath, newPath);
        AO3_WIPS_STORE.loadFromFile();
        AO3_WIPS_STORE.updatePath(oldPath, newPath);
    }

} // namespace

// Rewrites the filepath field of the ao3_library_info sidecar inside cacheDir.
// Reads and rewrites the whole struct (heap-allocated, ~1.3 KB), so it does not depend
// on how openFileForWrite treats an existing file.
bool patchSidecarPath(const std::string& cacheDir, const std::string& newPath) {
    if (newPath.size() >= sizeof(Ao3LibraryMetadata::filepath)) return false;
    const std::string infoPath = cacheDir + "/ao3_library_info";
    auto meta = std::unique_ptr<Ao3LibraryMetadata>(new Ao3LibraryMetadata());
    {
        HalFile f;
        if (!Storage.openFileForRead("AO3BKM", infoPath, f)) return false;
        const bool ok = f.read((uint8_t*)meta.get(), sizeof(Ao3LibraryMetadata)) ==
                        static_cast<int>(sizeof(Ao3LibraryMetadata));
        f.close();
        if (!ok || !meta->isValid()) return false;
    }
    memset(meta->filepath, 0, sizeof(meta->filepath));
    strncpy(meta->filepath, newPath.c_str(), sizeof(meta->filepath) - 1);

    HalFile f;
    if (!Storage.openFileForWrite("AO3BKM", infoPath, f)) return false;
    const bool ok = f.write((uint8_t*)meta.get(), sizeof(Ao3LibraryMetadata)) == sizeof(Ao3LibraryMetadata);
    f.close();
    return ok;
}

// Moves a fic between libraries: epub, cache dir, sidecar path, index record.
// The direction is implied by the paths: indexPathFor() routes the source record
// and the destination record. Any failure before the record is committed rolls
// everything back and returns false.
bool transferFic(const std::string& srcPath, const std::string& dstPath) {
    const std::string oldCache = cachePathFor(srcPath);
    const std::string newCache = cachePathFor(dstPath);
    const char* dstIndex = Ao3Paths::indexPathFor(dstPath);

    // Pre-flight: nothing is touched unless all of this holds.
    CompactIndexRecord rec;
    if (!Ao3Librarian::readRecord(srcPath, rec)) {
        LOG_ERR("AO3BKM", "No index record for: %s", srcPath.c_str());
        return false;
    }
    if (!Storage.exists((oldCache + "/ao3_library_info").c_str())) {
        LOG_ERR("AO3BKM", "No sidecar for: %s", srcPath.c_str());
        return false;
    }
    if (!Ao3Librarian::hasRoom(dstIndex)) {
        LOG_ERR("AO3BKM", "Destination index full: %s", dstIndex);
        return false;
    }

    // 1. Move the epub.
    if (!Storage.rename(srcPath.c_str(), dstPath.c_str())) {
        LOG_ERR("AO3BKM", "Rename failed: %s -> %s", srcPath.c_str(), dstPath.c_str());
        return false;
    }

    // 2. Re-key the cache dir. dstPath did not exist, so a cache already keyed to it is stale.
    if (Storage.exists(newCache.c_str())) Storage.removeDir(newCache.c_str());
    if (!Storage.rename(oldCache.c_str(), newCache.c_str())) {
        LOG_ERR("AO3BKM", "Cache rename failed, rolling back");
        Storage.rename(dstPath.c_str(), srcPath.c_str());
        return false;
    }

    // 3. Point the sidecar at the new path.
    if (!patchSidecarPath(newCache, dstPath)) {
        LOG_ERR("AO3BKM", "Sidecar patch failed, rolling back");
        Storage.rename(newCache.c_str(), oldCache.c_str());
        Storage.rename(dstPath.c_str(), srcPath.c_str());
        return false;
    }

    // 4. Write the record into the destination index (new hash, live, finished bit kept).
    rec.cacheHash = static_cast<uint32_t>(std::hash<std::string>{}(dstPath));
    rec.flags &= static_cast<uint8_t>(~0x01);
    if (!Ao3Librarian::writeIndexRecord(rec, dstIndex)) {
        LOG_ERR("AO3BKM", "Index write failed, rolling back");
        patchSidecarPath(newCache, srcPath);
        Storage.rename(newCache.c_str(), oldCache.c_str());
        Storage.rename(dstPath.c_str(), srcPath.c_str());
        return false;
    }

    // 5. Tombstone the source record last (routed by the source path).
    if (!Ao3Librarian::tombstoneRecord(srcPath)) {
        LOG_ERR("AO3BKM", "Source tombstone failed (non-fatal): %s", srcPath.c_str());
    }
    return true;
}

// Returns path if free, else "name (2).epub", "name (3).epub", ... Returns "" if none is free.
std::string uniquePath(const std::string& path) {
    if (!Storage.exists(path.c_str())) return path;
    const size_t slash = path.rfind('/');
    const size_t dot = path.rfind('.');
    const bool hasExt = dot != std::string::npos && (slash == std::string::npos || dot > slash);
    const std::string base = hasExt ? path.substr(0, dot) : path;
    const std::string ext = hasExt ? path.substr(dot) : "";
    for (int i = 2; i < 100; i++) {
        const std::string candidate = base + " (" + std::to_string(i) + ")" + ext;
        if (!Storage.exists(candidate.c_str())) return candidate;
    }
    return "";
}

namespace Ao3ArchiveHelper {

std::string ao3ReadRoot() {
    std::string root = loadAo3FolderSetting();
    while (root.size() > 1 && root.back() == '/') root.pop_back();
    if (root.empty() || root == "/") return "";
    return root + "/Read";
}

bool isInAo3ReadFolder(const std::string& path) {
    const std::string root = ao3ReadRoot();
    if (root.empty()) return false;
    return path.size() > root.size() + 1 &&
           path.compare(0, root.size(), root) == 0 &&
           path[root.size()] == '/';
}

static bool loadAnyRecord(uint32_t hash, CompactIndexRecord& rec) {
    if (Ao3Librarian::readLiveHash(Ao3Paths::MAIN_INDEX, hash, rec)) return true;
    if (Ao3Librarian::readLiveHash(Ao3Paths::BOOKMARKS_INDEX, hash, rec)) return true;
    return Ao3Librarian::readLiveHash(Ao3Paths::READ_INDEX, hash, rec);
}

std::string moveToReadIndex(const std::string& srcPath) {
    if (isInReadFolder(srcPath) || isInAo3ReadFolder(srcPath)) return "";
    const uint32_t hash = static_cast<uint32_t>(std::hash<std::string>{}(srcPath));
    if (Ao3Librarian::hasLiveHash(Ao3Paths::READ_INDEX, hash)) return srcPath;
    CompactIndexRecord rec;
    if (!loadAnyRecord(hash, rec)) return "";
    if (!Ao3Librarian::hasRoom(Ao3Paths::READ_INDEX)) return "";
    rec.cacheHash = hash;
    rec.flags = static_cast<uint8_t>(rec.flags & ~(kIndexTombstone | kIndexHeld));
    if (!Ao3Librarian::writeIndexRecord(rec, Ao3Paths::READ_INDEX)) return "";
    if (!Ao3Librarian::parkHash(hash) && !Ao3Librarian::hasLiveHash(Ao3Paths::BOOKMARKS_INDEX, hash)) {
        Ao3Librarian::tombstoneHash(Ao3Paths::READ_INDEX, hash);
        return "";
    }
    return srcPath;
}

std::string removeFromReadIndex(const std::string& srcPath) {
    if (isInReadFolder(srcPath) || isInAo3ReadFolder(srcPath)) return "";
    const uint32_t hash = static_cast<uint32_t>(std::hash<std::string>{}(srcPath));
    CompactIndexRecord rec;
    if (!Ao3Librarian::readLiveHash(Ao3Paths::READ_INDEX, hash, rec)) return "";
    rec.flags = static_cast<uint8_t>(rec.flags & ~(kIndexTombstone | kIndexHeld));
    if (!Ao3Librarian::unparkHash(rec)) return "";
    if (!Ao3Librarian::tombstoneHash(Ao3Paths::READ_INDEX, hash)) {
        Ao3Librarian::parkHash(hash);
        return "";
    }
    return srcPath;
}

std::string buildDestinationPath(const std::string& srcPath, const char* rootOverride) {
    const std::string ao3Folder = loadAo3FolderSetting();

    // Last component of ao3Folder becomes the archive subfolder name.
    // Fall back to "AO3 Fanfiction" when ao3Folder is empty or root.
    std::string subfolderName = "AO3 Fanfiction";
    if (!ao3Folder.empty() && ao3Folder != "/") {
        const size_t lastSlash = ao3Folder.rfind('/');
        subfolderName = (lastSlash != std::string::npos && lastSlash + 1 < ao3Folder.size())
                            ? ao3Folder.substr(lastSlash + 1)
                            : ao3Folder;
    }

    const std::string archiveRoot = rootOverride ? std::string(rootOverride) : std::string(READ_FOLDER_ROOT) + "/" + subfolderName;

    // Strip ao3Folder prefix to get relative path; fall back to filename only
    // if the book lives outside the configured ao3Folder.
    std::string relPart;
    bool underAo3Folder = false;

    if (!ao3Folder.empty()) {
        if (ao3Folder == "/") {
            if (srcPath.size() > 1 && srcPath[0] == '/') {
                underAo3Folder = true;
                relPart = srcPath.substr(1); // Strip only the leading slash
            }
        } else {
            if (srcPath.size() > ao3Folder.size() &&
                srcPath.compare(0, ao3Folder.size(), ao3Folder) == 0 &&
                srcPath[ao3Folder.size()] == '/') {
                underAo3Folder = true;
                relPart = srcPath.substr(ao3Folder.size() + 1);
            }
        }
    }

    // Fallback: If not under the designated AO3 folder, filename only
    if (!underAo3Folder) {
        const size_t lastSlash = srcPath.rfind('/');
        relPart = (lastSlash != std::string::npos)
                      ? srcPath.substr(lastSlash + 1)
                      : srcPath;
    }

    // Create the destination directory tree (pFlag=true = recursive).
    const size_t relLastSlash = relPart.rfind('/');
    const std::string dstDir =
        (relLastSlash != std::string::npos)
            ? archiveRoot + "/" + relPart.substr(0, relLastSlash)
            : archiveRoot;
    Storage.mkdir(dstDir.c_str(), true);

    // First candidate: no suffix.
    std::string dstPath = archiveRoot + "/" + relPart;
    if (!Storage.exists(dstPath.c_str())) return dstPath;

    // Collision resolution: suffix the filename only, preserve directory.
    const std::string dirPrefix =
        archiveRoot + "/" +
        (relLastSlash != std::string::npos ? relPart.substr(0, relLastSlash + 1) : "");
    const std::string filename =
        (relLastSlash != std::string::npos) ? relPart.substr(relLastSlash + 1) : relPart;
    const size_t dotPos  = filename.rfind('.');
    const std::string base = (dotPos != std::string::npos) ? filename.substr(0, dotPos) : filename;
    const std::string ext  = (dotPos != std::string::npos) ? filename.substr(dotPos)    : "";

    int suffix = 2;
    do {
        dstPath = dirPrefix + base + " (" + std::to_string(suffix) + ")" + ext;
        suffix++;
    } while (Storage.exists(dstPath.c_str()) && suffix < 100);

    return dstPath;
}

std::string archiveFic(const std::string& srcPath) {
    if (isInReadFolder(srcPath) || isInAo3ReadFolder(srcPath)) return "";
    const std::string root = ao3ReadRoot();
    if (root.empty()) return "";
    const uint32_t oldHash = static_cast<uint32_t>(std::hash<std::string>{}(srcPath));
    CompactIndexRecord rec;
    if (!loadAnyRecord(oldHash, rec)) return "";
    const bool wasBookmarked = Ao3Librarian::hasLiveHash(Ao3Paths::BOOKMARKS_INDEX, oldHash);
    if (!Ao3Librarian::hasRoom(Ao3Paths::READ_INDEX)) return "";

    const std::string dstPath = buildDestinationPath(srcPath, root.c_str());
    if (dstPath.empty() || !Storage.rename(srcPath.c_str(), dstPath.c_str())) return "";

    const std::string oldCache = cachePathFor(srcPath);
    const std::string newCache = cachePathFor(dstPath);
    if (Storage.exists(newCache.c_str())) Storage.removeDir(newCache.c_str());
    if (Storage.exists(oldCache.c_str()) && !Storage.rename(oldCache.c_str(), newCache.c_str())) {
        Storage.rename(dstPath.c_str(), srcPath.c_str());
        return "";
    }
    if (!patchSidecarPath(newCache, dstPath)) {
        if (Storage.exists(newCache.c_str())) Storage.rename(newCache.c_str(), oldCache.c_str());
        Storage.rename(dstPath.c_str(), srcPath.c_str());
        return "";
    }

    rec.cacheHash = static_cast<uint32_t>(std::hash<std::string>{}(dstPath));
    rec.flags = static_cast<uint8_t>(rec.flags & ~(kIndexTombstone | kIndexHeld));
    if (!Ao3Librarian::writeIndexRecord(rec, Ao3Paths::READ_INDEX)) {
        patchSidecarPath(newCache, srcPath);
        Storage.rename(newCache.c_str(), oldCache.c_str());
        Storage.rename(dstPath.c_str(), srcPath.c_str());
        return "";
    }
    Ao3Librarian::tombstoneHash(Ao3Paths::MAIN_INDEX, oldHash);
    Ao3Librarian::tombstoneHash(Ao3Paths::BOOKMARKS_INDEX, oldHash);
    Ao3Librarian::tombstoneHash(Ao3Paths::READ_INDEX, oldHash);
    if (wasBookmarked) Ao3Librarian::writeIndexRecord(rec, Ao3Paths::BOOKMARKS_INDEX);

    RECENT_BOOKS.updatePath(srcPath, dstPath, oldCache, newCache);
    if (APP_STATE.openEpubPath == srcPath) {
        APP_STATE.openEpubPath = dstPath;
        APP_STATE.saveToFile();
    }
    MARKED_FOR_LATER_STORE.removeByPath(srcPath);
    NEW_CHAPTERS_STORE.removeByPath(srcPath);
    AO3_WIPS_STORE.removeBook(srcPath);
    return dstPath;
}

std::string restoreFic(const std::string& srcPath) {
    if (isInAo3ReadFolder(srcPath)) {
        std::string ao3Folder = loadAo3FolderSetting();
        while (ao3Folder.size() > 1 && ao3Folder.back() == '/') ao3Folder.pop_back();
        const std::string root = ao3ReadRoot();
        const std::string original = ao3Folder + "/" + srcPath.substr(root.size() + 1);
        const size_t slash = original.rfind('/');
        if (slash != std::string::npos) Storage.mkdir(original.substr(0, slash).c_str(), true);
        if (!Storage.rename(srcPath.c_str(), original.c_str())) return "";
        const std::string oldCache = cachePathFor(srcPath);
        const std::string newCache = cachePathFor(original);
        if (Storage.exists(oldCache.c_str())) Storage.rename(oldCache.c_str(), newCache.c_str());
        patchSidecarPath(newCache, original);
        const uint32_t oldHash = static_cast<uint32_t>(std::hash<std::string>{}(srcPath));
        const uint32_t newHash = static_cast<uint32_t>(std::hash<std::string>{}(original));
        CompactIndexRecord rec;
        const bool wasBookmarked = Ao3Librarian::hasLiveHash(Ao3Paths::BOOKMARKS_INDEX, oldHash);
        if (Ao3Librarian::readLiveHash(Ao3Paths::READ_INDEX, oldHash, rec) ||
            Ao3Librarian::readLiveHash(Ao3Paths::BOOKMARKS_INDEX, oldHash, rec)) {
            rec.cacheHash = newHash;
            rec.flags = static_cast<uint8_t>(rec.flags & ~(kIndexTombstone | kIndexHeld));
            Ao3Librarian::writeIndexRecord(rec, Ao3Paths::MAIN_INDEX);
            if (wasBookmarked) Ao3Librarian::writeIndexRecord(rec, Ao3Paths::BOOKMARKS_INDEX);
        }
        Ao3Librarian::tombstoneHash(Ao3Paths::READ_INDEX, oldHash);
        Ao3Librarian::tombstoneHash(Ao3Paths::BOOKMARKS_INDEX, oldHash);
        RECENT_BOOKS.updatePath(srcPath, original, oldCache, newCache);
        if (APP_STATE.openEpubPath == srcPath) {
            APP_STATE.openEpubPath = original;
            APP_STATE.saveToFile();
        }
        return original;
    }
    // Older moves into /read still restore from the sidecar's original path.
    const std::string currentCachePath = "/.crosspoint/epub_" +
                                         std::to_string(std::hash<std::string>{}(srcPath));
    const std::string infoPath = currentCachePath + "/ao3_library_info";

    if (!Storage.exists(infoPath.c_str())) {
        LOG_ERR("AO3ARC", "ao3_library_info not found for: %s", srcPath.c_str());
        return "";
    }

    Ao3LibraryMetadata meta;
    {
        HalFile f;
        if (!Storage.openFileForRead("AO3ARC", infoPath, f)) {
            LOG_ERR("AO3ARC", "Failed to open ao3_library_info for: %s", srcPath.c_str());
            return "";
        }
        if (f.read((uint8_t*)&meta, sizeof(meta)) != sizeof(meta) || !meta.isValid()) {
            LOG_ERR("AO3ARC", "Invalid ao3_library_info for: %s", srcPath.c_str());
            return "";
        }
    }

    const std::string originalPath(meta.filepath);
    if (originalPath.empty()) {
        LOG_ERR("AO3ARC", "Empty original path in ao3_library_info for: %s", srcPath.c_str());
        return "";
    }

    // Recreate the original directory in case it no longer exists.
    const size_t lastSlash = originalPath.rfind('/');
    if (lastSlash != std::string::npos) {
        const std::string originalDir = originalPath.substr(0, lastSlash);
        Storage.mkdir(originalDir.c_str(), true);
    }

    // Move the file back.
    if (!Storage.rename(srcPath.c_str(), originalPath.c_str())) {
        LOG_ERR("AO3ARC", "Restore rename failed: %s -> %s",
                srcPath.c_str(), originalPath.c_str());
        return "";
    }

    // Re-key cache dir back to the original path hash.
    const std::string newCachePath = "/.crosspoint/epub_" +
                                     std::to_string(std::hash<std::string>{}(originalPath));
    if (Storage.exists(currentCachePath.c_str())) {
        if (!Storage.rename(currentCachePath.c_str(), newCachePath.c_str())) {
            LOG_ERR("AO3ARC", "Failed to restore cache dir %s -> %s (non-fatal)",
                    currentCachePath.c_str(), newCachePath.c_str());
        }
    }

    // Repoint recents entry.
    RECENT_BOOKS.updatePath(srcPath, originalPath, currentCachePath, newCachePath);

    // Repoint resume pointer if needed.
    if (APP_STATE.openEpubPath == srcPath) {
        APP_STATE.openEpubPath = originalPath;
        APP_STATE.saveToFile();
    }

    LOG_INF("AO3ARC", "Restored: %s -> %s", srcPath.c_str(), originalPath.c_str());
    return originalPath;
}

std::string bookmarkFic(const std::string& srcPath) {
    // Files already moved by older firmware stay on the old path. New bookmarks
    // do not move the epub: the same record joins the bookmarks index and the
    // main-index slot is parked so a later folder scan does not add it back.
    if (Ao3Paths::isInBookmarks(srcPath) || isInReadFolder(srcPath)) {
        LOG_ERR("AO3BKM", "Not an in-place bookmark: %s", srcPath.c_str());
        return "";
    }

    const uint32_t hash = static_cast<uint32_t>(std::hash<std::string>{}(srcPath));
    if (Ao3Librarian::hasLiveHash(Ao3Paths::BOOKMARKS_INDEX, hash)) return srcPath;

    CompactIndexRecord rec;
    if (!Ao3Librarian::readRecord(srcPath, rec)) {
        LOG_ERR("AO3BKM", "No index record for: %s", srcPath.c_str());
        return "";
    }
    if (!Ao3Librarian::hasRoom(Ao3Paths::BOOKMARKS_INDEX)) {
        LOG_ERR("AO3BKM", "Destination index full: %s", Ao3Paths::BOOKMARKS_INDEX);
        return "";
    }

    rec.cacheHash = hash;
    rec.flags = static_cast<uint8_t>(rec.flags & ~(kIndexTombstone | kIndexHeld));
    if (!Ao3Librarian::writeIndexRecord(rec, Ao3Paths::BOOKMARKS_INDEX)) {
        LOG_ERR("AO3BKM", "Index write failed: %s", srcPath.c_str());
        return "";
    }
    if (!Ao3Librarian::parkHash(hash)) {
        Ao3Librarian::tombstoneHash(Ao3Paths::BOOKMARKS_INDEX, hash);
        LOG_ERR("AO3BKM", "Could not park main record: %s", srcPath.c_str());
        return "";
    }

    LOG_INF("AO3BKM", "Bookmarked in place: %s", srcPath.c_str());
    return srcPath;
}

    
std::string restoreBookmark(const std::string& srcPath) {
    // Older firmware moved the file. Those still come back by path.
    if (!Ao3Paths::isInBookmarks(srcPath)) {
        const uint32_t hash = static_cast<uint32_t>(std::hash<std::string>{}(srcPath));
        CompactIndexRecord rec;
        if (!Ao3Librarian::readLiveHash(Ao3Paths::BOOKMARKS_INDEX, hash, rec)) {
            LOG_ERR("AO3BKM", "Not a bookmarked fic: %s", srcPath.c_str());
            return "";
        }
        rec.flags = static_cast<uint8_t>(rec.flags & ~(kIndexTombstone | kIndexHeld));
        if (!Ao3Librarian::unparkHash(rec)) return "";
        if (!Ao3Librarian::tombstoneHash(Ao3Paths::BOOKMARKS_INDEX, hash)) {
            Ao3Librarian::parkHash(hash);
            return "";
        }
        LOG_INF("AO3BKM", "Bookmark removed in place: %s", srcPath.c_str());
        return srcPath;
    }

    std::string ao3Folder = loadAo3FolderSetting();
    while (ao3Folder.size() > 1 && ao3Folder.back() == '/') ao3Folder.pop_back();
    if (ao3Folder.empty()) {
        LOG_ERR("AO3BKM", "No AO3 folder configured, cannot restore");
        return "";
    }

    // Bookmarks mirror the path relative to ao3Folder: strip the prefix and re-root.
    const std::string relPart = srcPath.substr(sizeof(Ao3Paths::BOOKMARKS_PREFIX) - 1);
    const std::string wanted = (ao3Folder == "/") ? "/" + relPart : ao3Folder + "/" + relPart;

    const size_t lastSlash = wanted.rfind('/');
    if (lastSlash != 0) {
        Storage.mkdir(wanted.substr(0, lastSlash).c_str(), true);
    }

    const std::string dstPath = uniquePath(wanted);
    if (dstPath.empty() || !transferFic(srcPath, dstPath)) return "";

    RECENT_BOOKS.updatePath(srcPath, dstPath, cachePathFor(srcPath), cachePathFor(dstPath));
    if (APP_STATE.openEpubPath == srcPath) {
        APP_STATE.openEpubPath = dstPath;
        APP_STATE.saveToFile();
    }

    repointDashboardStores(srcPath, dstPath);
    LOG_INF("AO3BKM", "Restored bookmark: %s -> %s", srcPath.c_str(), dstPath.c_str());
    return dstPath;
}

}
