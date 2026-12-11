#pragma once
#include <stdint.h>
#include <string.h>

enum class SortMode : uint8_t {
    ALPHABETIC  = 0,
    WORD_COUNT  = 1,
    DATE_ADDED  = 2,
    SERIES      = 3,
    AUTHOR      = 4
};

// How the reading-status and publication-status groups combine.
// Inside a group a book may match any ticked row. ALL (the default) requires
// every group that has a tick. ANY lets a book match any such group.
enum class CombineMode : uint8_t {
    ALL = 0,
    ANY = 1
};

struct SortFilterState {
    char     fandom[32] = {};
    char     relationship[32] = {};
    bool     relationshipNoneOnly = false;
    SortMode sortMode = SortMode::ALPHABETIC;
    bool     ascending = true;
    uint64_t titleInitials = 0;
    uint64_t authorInitials = 0;
    uint8_t  statusMask = 0x07;      // bits 0-2 all on: Unread, Reading, Finished. Untick hides that one.
    uint8_t  publicationMask = 0x0F; // bit0 WIP, bit1 waiting, bit2 new chapter, bit3 author finished. All on means no AO3 filter.
    CombineMode combine = CombineMode::ALL;
    // Legacy pre-1.7 key retained for state-file migration. New code mirrors
    // query into it when saving so older builds can still open the state file.
    char     textQuery[32] = {};
    // Native AvesO3 1.7 library search state. Scope: 0 All, 1 Title,
    // 2 Author, 3 Series. In All, TSV path/tag text is searched as well.
    char     query[32] = {};
    uint8_t  searchIn = 0;
    uint8_t  explicitFilter = 0;
};

inline bool filterFieldsDiffer(const SortFilterState& a, const SortFilterState& b) {
    return strcmp(a.fandom, b.fandom) != 0 || strcmp(a.relationship, b.relationship) != 0 ||
           a.relationshipNoneOnly != b.relationshipNoneOnly || a.titleInitials != b.titleInitials ||
           a.authorInitials != b.authorInitials || a.statusMask != b.statusMask ||
           a.publicationMask != b.publicationMask || a.combine != b.combine ||
           strcmp(a.textQuery, b.textQuery) != 0 ||
           strcmp(a.query, b.query) != 0 || a.searchIn != b.searchIn ||
           a.explicitFilter != b.explicitFilter;
}
