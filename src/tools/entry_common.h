#pragma once

#include <AUI/Common/AString.h>
#include <AUI/Common/AUtf8.hpp>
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
