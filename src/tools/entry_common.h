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
 * @brief A letter or a digit of any script; the neighbours of a match decide whether the match sits inside a
 *        longer word. A non-ASCII codepoint counts as a word character unless it lives in a punctuation or
 *        symbol block: Cyrillic, Greek, Latin extended, CJK and the rest of the letter blocks are word
 *        characters, the dash-ellipsis-quote and emoji blocks are not.
 */
constexpr bool isWordCodepoint(char32_t cp) noexcept {
    if ((cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) {
        return true;
    }
    if (cp < 0x80) {
        return false;   // the rest of ASCII: a space, punctuation, the link's brackets
    }
    if (cp >= 0x2000 && cp <= 0x206F) {
        return false;   // general punctuation: dash, ellipsis, guillemets, quotes
    }
    if (cp >= 0x20A0 && cp <= 0x20CF) {
        return false;   // currency symbols
    }
    if (cp >= 0x2100 && cp <= 0x2BFF) {
        return false;   // letterlike symbols, arrows, math and misc symbols
    }
    if (cp >= 0x2E00 && cp <= 0x2E7F) {
        return false;   // supplemental punctuation
    }
    if (cp >= 0x3000 && cp <= 0x303F) {
        return false;   // CJK punctuation
    }
    if (cp >= 0xFE00 && cp <= 0xFE0F) {
        return false;   // variation selectors
    }
    if (cp >= 0x1F000) {
        return false;   // emoji and symbols
    }
    return true;
}

/**
 * @brief A letter of any script; a digit is not a letter. An alphabetic term may be bolded as a prefix of a
 *        longer word, a term carrying a digit or another non-letter only as a whole word.
 */
constexpr bool isLetterCodepoint(char32_t cp) noexcept {
    if ((cp >= '0' && cp <= '9') || (cp >= 0x660 && cp <= 0x669) || (cp >= 0x966 && cp <= 0x96F) ||
        (cp >= 0xFF10 && cp <= 0xFF19)) {
        return false;   // ASCII, Arabic-Indic, Devanagari and fullwidth digits
    }
    return isWordCodepoint(cp);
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
