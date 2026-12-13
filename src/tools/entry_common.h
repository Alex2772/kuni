#pragma once

#include <AUI/Common/AMap.h>
#include <AUI/Common/ASet.h>
#include <AUI/Common/AString.h>
#include <AUI/Common/AUtf8.hpp>
#include <AUI/Common/AVector.h>
#include <AUI/Json/AJson.h>

#include <algorithm>

#include <Diary.h>
#include "util/fold_case.h"
#include "util/json_utils.h"

// Alex2772 (10 Dec 2026):
// The model browses raw diary entries itself (entry_search/entry_read/entry_grep) instead of
// delegating to the summarising `ask` sub-agent: reading a memory in first person beats reading a
// retelling of it. These helpers are shared by that tool family.

namespace entry_tools {

using util::foldCase;

/**
 * @brief Number of Unicode characters (not bytes).
 */
inline std::size_t codepointLength(AStringView text) {
    return AUtf8View(text.bytes()).length();
}

/**
 * @brief The inbound link count of a note: how many distinct notes link to it, summed over the note's names from
 *       the all-notes link index ({@link Diary::noteLinkCounts}).
 * @details
 * The index counts per folded link target; a note is linked through any of its names (an entry through its note
 * name and its id, a digest through its id and its file name, a page through its title, its aliases and its file
 * name), so the names are summed. Two spellings folding onto the same string count once, and a name that nothing
 * links by costs nothing. That is the search-engine ranking of the whole tool family: the more notes link to a
 * note, the higher it stands.
 */
inline int inboundLinkCount(const AMap<AString, int>& index, AVector<AStringView> names) {
    int total = 0;
    ASet<AString> seen;
    for (const auto& name : names) {
        const auto folded = util::foldCase(name);
        if (folded.empty() || !seen.insert(folded).second) {
            continue;
        }
        if (auto it = index.find(folded); it != index.end()) {
            total += it->second;
        }
    }
    return total;
}

/**
 * @brief Cuts text to at most maxCodepoints Unicode characters, appending "…" when truncated.
 */
inline AString excerpt(AStringView text, std::size_t maxCodepoints) {
    if (codepointLength(text) <= maxCodepoints) {
        return AString(text.trim());
    }
    return AString(AUtf8View(text.bytes()).substr(0, maxCodepoints).bytes()) + "…";
}

/**
 * @brief Replaces line breaks with spaces, so the text fits into a single-line card.
 */
inline AString singleLine(AStringView text) {
    return text.replacedAll("\r", " ").replacedAll("\n", " ").trim();
}

/**
 * @brief Usage stats of an entry for the card lines ("read 3x, last read ..." / "never read").
 */
inline AString readStats(const Diary::EntryEx& entry) {
    if (entry.metadata.usageCount <= 0) {
        return "never read";
    }
    return "read {}x, last read {}"_format(entry.metadata.usageCount, entry.metadata.lastUsed);
}

/**
 * @brief True when an optional tool argument carries no value.
 * @details
 * An omitted argument reads back as an empty AJson (std::nullopt), a passed JSON null as nullptr;
 * both mean "not specified".
 */
inline bool isUnset(const AJson& value) {
    return value.isNull() || value.isEmpty();
}

/**
 * @brief Parses an optional integer tool argument.
 * @details
 * Strict-mode schemas declare optional parameters as nullable, so the model legitimately passes
 * JSON null: treat it as "not specified". Any other value is coerced through
 * `util::jsonAsLongInt` (which tolerates the quirks of smaller models) and clamped to 1..maxLimit.
 */
inline int parseLimit(const AJson& value, int defaultValue, int maxLimit) {
    if (isUnset(value)) {
        return defaultValue;
    }
    return std::clamp(static_cast<int>(util::jsonAsLongInt(value).valueOr(defaultValue)), 1, maxLimit);
}

}   // namespace entry_tools
