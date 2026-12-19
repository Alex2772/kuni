#pragma once

#include <AUI/Common/AString.h>
#include <AUI/Common/AUtf8.hpp>

namespace util {

/**
 * @brief Lowercases a single codepoint, covering ASCII and Cyrillic (А-Я, Ё).
 */
constexpr char32_t foldCodepoint(char32_t codepoint) noexcept {
    if (codepoint >= 'A' && codepoint <= 'Z') {
        return codepoint + ('a' - 'A');
    }
    // А-Я (U+0410..U+042F) map onto а-я (U+0430..U+044F) by a uniform +0x20 offset.
    if (codepoint >= 0x410 && codepoint <= 0x42F) {
        return codepoint + 0x20;
    }
    // Ё (U+0401) is the only Cyrillic capital outside the А-Я range; it maps to ё (U+0451).
    if (codepoint == 0x401) {
        return 0x451;
    }
    return codepoint;
}

/**
 * @brief Lowercases ASCII and Cyrillic (А-Я, Ё) codepoints, leaving everything else as is.
 * @details
 * `AStringView::lowercase` applies `std::tolower` per byte, so it cannot fold multi-byte UTF-8
 * sequences, which leaves Cyrillic case-sensitive (see the note on `tokenize` in Diary.cpp). Every
 * codepoint folds onto a codepoint of the same UTF-8 length, therefore byte offsets of the folded
 * string match the original one exactly: a match position found here is valid in the source text.
 */
inline AString foldCase(AStringView text) {
    AString result;
    result.reserve(text.size());
    for (AChar c : AUtf8View(text.bytes())) {
        result += AChar(foldCodepoint(c.codepoint()));
    }
    return result;
}

}   // namespace util
