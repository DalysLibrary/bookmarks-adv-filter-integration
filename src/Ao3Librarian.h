#pragma once

#include <string>
#include <vector>
#include "Ao3LibraryMetadata.h"

#include "Ao3CompactIndexRecord.h"

class Epub;

/**
 * @brief Utility class to scrape AO3 metadata from an EPUB file.
 * Handles FanFicFare-exported AO3 EPUBs and AO3-download (Calibre-style) EPUBs.
 */
class Ao3Librarian {
 public:
  /**
   * @brief True if spine 0 looks like an AO3-download preface (no ao3WorkId in OPF).
   */
  static bool sniffNativeAo3Preface(const Epub& epub);

  /**
   * @brief Scrapes metadata from the given EPUB and saves it to the sidecar.
   * @param epub The EPUB object (must be loaded).
   * @param force If true, overwrites existing library info.
   * @return true if successful or if info already exists.
   */
  static bool scrape(const Epub& epub, bool force = false);

  /**
   * @brief Reads the library info sidecar if it exists.
   * @param epub The EPUB object.
   * @param meta Out parameter for metadata.
   * @return true if metadata was found and is valid.
   */
  static bool getLibraryInfo(const Epub& epub, Ao3LibraryMetadata& meta);

  /**
   * @brief Scans the device cache for all identified AO3 fics.
   * @param out Vector to populate with metadata.
   */
  static void scanGlobalLibrary(std::vector<Ao3LibraryMetadata>& out);

  /**
   * @brief Quick check to see if any AO3 library info exists.
   */
  static bool hasAnyAo3Fics();

  /**
   * @brief Helper to map AO3 string ratings to our char codes.
   */
  static char mapRating(const char* ratingStr);

  /**
   * @brief Helper to map AO3 warning strings to our codes.
   */
  static char mapWarning(const char* warningStr);

  /**
   * @brief Writes a compact record into the main AO3 index.
   */
  static bool writeIndexRecord(const CompactIndexRecord& rec);

  /** Writes a compact record to an explicitly selected library index. */
  static bool writeIndexRecord(const CompactIndexRecord& rec, const char* indexPath);

  /** Reads the live record for a path from the index selected by Ao3Paths. */
  static bool readRecord(const std::string& epubPath, CompactIndexRecord& rec);

  /** True when this index has a live (not tombstoned) record with this hash. */
  static bool hasLiveHash(const char* indexPath, uint32_t cacheHash);
  static bool readLiveHash(const char* indexPath, uint32_t cacheHash, CompactIndexRecord& rec);
  /** Tombstone one live record. Does not look at where the file is stored. */
  static bool tombstoneHash(const char* indexPath, uint32_t cacheHash);
  /** Hide a main-index record without deleting the epub or freeing the slot. */
  static bool parkHash(uint32_t cacheHash);
  /** Put a parked main-index record back. Writes rec if the slot was lost. */
  static bool unparkHash(const CompactIndexRecord& rec);

  /** True when the selected index can accept another live record. */
  static bool hasRoom(const char* indexPath);

  // /.crosspoint/ao3_tag_text.tsv — the same file the computer indexer writes.
  // One line: 8 hex digits, the book path, then the tag text. Reader indexing
  // only adds a row when the PC indexer has not already supplied one, so a
  // complete Windows-generated row is never replaced by compact firmware data.
  static const char* kTagSearchPath;
  // Directory indexing loads the existing hash set once, then reuses it for
  // every book in the batch. This avoids one full SD-card TSV scan per EPUB.
  static void beginTagSearchBatch();
  static void endTagSearchBatch();
  static void appendTagSearch(const Epub& epub, uint32_t hash, const char tags[4][16]);
  static bool rebuildTagSearch();
  using TagSearchFn = void (*)(uint32_t hash, const char* text, size_t textLen, void* ctx);
  static void scanTagSearch(TagSearchFn fn, void* ctx);

  /**
   * @brief Marks a record as tombstoned (deleted) in the index.
   */
  static bool tombstoneRecord(const std::string& epubPath);
  static bool setRecordFinished(const std::string& epubPath, bool finished);
  static bool setRecordFlag(const std::string& epubPath, uint8_t bit, bool on);
  static bool setRecordStatus(const std::string& epubPath, uint8_t status);
  static int getRecordFlags(const std::string& epubPath);

  /**
   * @brief Tombstones any index record whose epub file or ao3_library_info
   *        sidecar no longer exists on disk (e.g. book was moved/renamed).
   * @return Number of records tombstoned, or -1 on index open failure.
   */
  static int sanitizeIndex();
  static int sanitizeIndex(const char* indexPath);

 private:
  /**
   * @brief Internal parser that handles the HTML streaming and anchor searching.
   */
  static bool parseTitlePage(const Epub& epub,
                             Ao3LibraryMetadata& meta,
                             std::string& scrapedWorkId,
                             std::string& scrapedDate,
                             char* scrapedFandom,
                             char* scrapedRel1,
                             char* scrapedRel2,
                             uint16_t* plannedChapters);
};
