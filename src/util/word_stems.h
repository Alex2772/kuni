#pragma once

#include <AUI/Common/AString.h>
#include <AUI/Common/AStringView.h>
#include <AUI/Common/AUtf8.hpp>
#include <AUI/Common/AVector.h>

#include <cstddef>

// The stem rule of the exact-text searches and of the lexical boost of Diary::query: a folded letters-only
// term of at least #util::MIN_STEM_TERM_CODEPOINTS codepoints has stems - the term without its last one and
// two codepoints, each trim kept while at least #util::MIN_STEM_CODEPOINTS remain - and a stem matches only
// as the beginning of a longer word: the codepoint right after it is a letter (#util::isWordCodepoint), so
// «картотека» finds «картотеку» and misses a truncated «картотек». The flag behind the rule
// (misc.search_inflection) is the caller's business; everything here works on the folded text the way
// util::foldCase produces it, and the exact spelling keeps matching either way.

namespace util {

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
 * @brief A term shorter than this earns no inflection stems even with misc.search_inflection on.
 */
inline constexpr std::size_t MIN_STEM_TERM_CODEPOINTS = 5;

/**
 * @brief A stem shorter than this is not kept: of {@link MIN_STEM_TERM_CODEPOINTS}-codepoint terms only the
 *        one-codepoint trim survives.
 */
inline constexpr std::size_t MIN_STEM_CODEPOINTS = 4;

/**
 * @brief The inflection stems of a folded term: the term without its last one and two codepoints, each trim
 *        kept while at least {@link MIN_STEM_CODEPOINTS} remain.
 * @details
 * Empty unless the term is letters only (no digits, separators or punctuation, in any script) of at least
 * {@link MIN_STEM_TERM_CODEPOINTS} codepoints.
 */
inline AVector<AString> wordStems(AStringView foldedTerm) {
    AVector<AString> stems;
    const auto total = AUtf8View(foldedTerm.bytes()).length();
    if (total < MIN_STEM_TERM_CODEPOINTS) {
        return stems;
    }
    bool alphabetic = true;
    for (AChar c : AUtf8View(foldedTerm.bytes())) {
        alphabetic = alphabetic && isLetterCodepoint(c.codepoint());
    }
    if (!alphabetic) {
        return stems;
    }
    for (std::size_t cut = 1; cut <= 2; ++cut) {
        if (total - cut >= MIN_STEM_CODEPOINTS) {
            stems << AString(AUtf8View(foldedTerm.bytes()).substr(0, total - cut).bytes());
        }
    }
    return stems;
}

/**
 * @brief True when the occurrence of a stem at `bytePos` of the folded text is the beginning of a longer
 *        word: the codepoint right after it is a letter (#isWordCodepoint), so the stem as a truncated whole
 *        word (nothing follows, a space, punctuation) is not a match. The folded byte offsets are the
 *        source's, so the check on the folded text holds for the source.
 */
inline bool stemContinuesWithALetter(AStringView foldedText, std::size_t bytePos, std::size_t byteLen) noexcept {
    if (bytePos + byteLen >= foldedText.size()) {
        return false;
    }
    for (AChar c : AUtf8View(foldedText.bytes().substr(bytePos + byteLen))) {
        return isWordCodepoint(c.codepoint());
    }
    return false;
}

/**
 * @brief True when the folded word begins with one of the stems of the folded term and continues with a
 *        letter - the inflected-form match of the lexical boost: a query token in one form matches an entry
 *        token holding another form of the same word, never the stem as a truncated whole word.
 */
inline bool wordStartsWithAStem(AStringView foldedWord, AStringView foldedTerm) {
    for (const auto& stem : wordStems(foldedTerm)) {
        if (foldedWord.startsWith(stem) && stemContinuesWithALetter(foldedWord, 0, stem.size())) {
            return true;
        }
    }
    return false;
}

}   // namespace util
