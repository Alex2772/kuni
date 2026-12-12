#pragma once

#include <AUI/Common/ASet.h>
#include <AUI/Common/AString.h>

namespace util {

/**
 * @brief Splits text into a set of lowercase word tokens for lexical matching.
 * @details
 * A "word" is a maximal run of alphanumeric bytes (ASCII letters/digits, or any UTF-8
 * continuation/multi-byte sequence, which covers Cyrillic and other non-ASCII alphabets since
 * those bytes are always > 0x7F and thus not touched as delimiters). Everything else (spaces,
 * punctuation, quotes, etc.) is treated as a separator. Tokens shorter than 2 bytes are dropped
 * as they carry little discriminative power (and are noisy for CJK-less languages).
 *
 * The `[[wikilinks]]` of a note need no special casing: `[`, `|` and `]` are separators, so the
 * words inside a link (`[[Лиса|Пётр Смирнов]]`) tokenize like any other words. `lowercase` folds
 * ASCII only, so Cyrillic tokens keep their case (the keyword boost compensates by comparing
 * case-folded, see util/fold_case.h).
 */
inline ASet<AString> tokenize(AStringView text) {
    ASet<AString> tokens;
    const auto lower = text.lowercase();
    const auto& bytes = lower.bytes();
    size_t tokenStart = AString::NPOS;
    auto flush = [&](size_t end) {
        if (tokenStart == AString::NPOS) {
            return;
        }
        if (end - tokenStart >= 2) {
            tokens << AString(bytes.substr(tokenStart, end - tokenStart));
        }
        tokenStart = AString::NPOS;
    };
    for (size_t i = 0; i < bytes.size(); ++i) {
        const auto c = static_cast<unsigned char>(bytes[i]);
        const bool isWordByte = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 0x80;
        if (isWordByte) {
            if (tokenStart == AString::NPOS) {
                tokenStart = i;
            }
        } else {
            flush(i);
        }
    }
    flush(bytes.size());
    return tokens;
}

}   // namespace util
