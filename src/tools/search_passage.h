#pragma once

#include <AUI/Common/AMap.h>
#include <AUI/Common/AString.h>
#include <AUI/Common/AStringView.h>
#include <AUI/Common/AVector.h>

#include <cstddef>

#include "entry_common.h"

// Alex2772 (14 Dec 2026):
// The passage machinery of a search-engine hit, shared by #entry_grep and #entry_search: the query's terms
// with the spellings they may match, the lines that carry them, a window around every term and the bolding
// at word boundaries. Extracted from entry_grep.cpp when the entry_search cards became hits of the same
// shape; #entry_grep prints byte for byte what it printed with this code inline.

namespace search_passage {

/**
 * @brief A term shorter than this is not searchable: the minimum a #entry_grep pattern or term is held to.
 */
inline constexpr std::size_t MIN_TERM_CODEPOINTS = 2;

/**
 * @brief A term shorter than this earns no inflection stems even with `misc.search_inflection` on.
 */
inline constexpr std::size_t MIN_STEM_TERM_CODEPOINTS = 5;

/**
 * @brief A stem shorter than this is not kept: of {@link MIN_STEM_TERM_CODEPOINTS}-codepoint terms only the
 *        one-codepoint trim survives.
 */
inline constexpr std::size_t MIN_STEM_CODEPOINTS = 4;

/**
 * @brief One term of the query with the spellings it may match in a note.
 * @details
 * A run of separators in the term (a space, -, _ or .) matches a space, a hyphen, an underscore, a dot or
 * nothing in the note: the way a question spells a name is not always the way the notes spell it - a hyphen
 * in the question, a space in the notes. The expansion is bounded: of the runs only the first two are flexible,
 * the rest stay as written, so a term cannot turn into an unbounded set of spellings. Every spelling has its
 * own byte length and is matched in the folded text, whose byte offsets are the source's: the passages and the
 * bolding wrap the spelling the note actually uses.
 *
 * Behind `misc.search_inflection` a letters-only term (in any script) of at least
 * {@link MIN_STEM_TERM_CODEPOINTS} codepoints also matches its stems - the term without its last one and two
 * codepoints, each trim kept while at least {@link MIN_STEM_CODEPOINTS} remain. A stem is its own list, next
 * to the spellings: an exact spelling and a stem matching at the same position count as one occurrence, and a
 * stem matches only as the beginning of a longer word - it must be followed by a letter codepoint
 * (#entry_tools::isWordCodepoint).
 */
struct TermVariants {
    AString term;                 ///< the folded term as written; the key of the df and the snippet maps
    AVector<AString> spellings;   ///< the variants, the term as written included
    AVector<AString> stems;       ///< inflection stems behind `misc.search_inflection`; empty while the key is
                                  ///< off, for a term carrying a non-letter or a separator, or shorter than
                                  ///< {@link MIN_STEM_TERM_CODEPOINTS} codepoints
    bool alphabetic = false;      ///< the term is letters only: a prefix of a longer word may be bolded
};

/**
 * @brief The spellings of a folded term: the cartesian product of the first two separator runs expanded over
 *        `{space, -, _, ., nothing, as written}` and the remaining runs as written. With `inflection` (the
 *        `misc.search_inflection` knob) a letters-only term of at least {@link MIN_STEM_TERM_CODEPOINTS}
 *        codepoints also gets its stems (see #TermVariants).
 */
TermVariants makeTermVariants(const AString& foldedTerm, bool inflection = false);

/// True when any spelling or stem of the term occurs in the folded text (a stem only as the beginning of a
/// longer word).
bool containsVariant(AStringView folded, const TermVariants& term);

/// The occurrences of the term over its spellings and stems, counted at distinct positions so two spellings of
/// one run - or an exact spelling and its stem - do not inflate the count.
int countVariantOccurrences(AStringView folded, const TermVariants& term);

/**
 * @brief The query's words as terms: split at every codepoint that is not a word codepoint, folded the way
 *        #entry_grep folds, the words shorter than {@link MIN_TERM_CODEPOINTS} codepoints ignored (a
 *        #entry_grep term that short is rejected as well), deduplicated, first occurrence first. `inflection`
 *        is the `misc.search_inflection` knob, passed on to #makeTermVariants.
 */
AVector<TermVariants> queryTerms(AStringView query, bool inflection = false);

/**
 * @brief One line of a candidate, for the passage selection: its span in the searched text, its trimmed text, the
 *        indices of the query's matched terms it carries, and how many of them.
 */
struct LinePiece {
    int start = 0;
    int len = 0;
    AString text;
    AVector<int> terms;
    int distinct = 0;

    /**
     * @brief The line is the note's own title: its first line, or - a digest, a page - the `# title` line the
     *        body repeats. The passage prefers a content line over it.
     */
    bool titleLine = false;
};

/**
 * @brief The lines of the text that carry at least one of the terms, in text order; `titleLine` is left false -
 *        the caller knows which of the lines is the note's own title.
 */
AVector<LinePiece> termLines(AStringView text, const AVector<TermVariants>& terms);

/**
 * @brief The passage of one hit: the lines that carry the terms - the first line that carries every one of
 *        them, otherwise the smallest set that covers them, the rarest uncovered term first, at most
 *        `maxLines` lines - each printed line a window around every matched term still not visible, at most
 *        three fragments per line, the words of the query in bold where the match begins at a word boundary.
 * @details
 * `maxCodepoints` (0 = unlimited) cuts the plain passage to the budget before the bolding, `…` where something
 * was cut away - cut before the bolding, so `**` never dangles. The defaults are #entry_grep's shape: three
 * lines, no budget.
 */
AString hitPassage(
    const AVector<LinePiece>& lines,
    const AVector<AString>& matchedTerms,
    const AVector<TermVariants>& matchedVariants,
    const AMap<AString, int>& termDf,
    std::size_t maxLines = 3,
    std::size_t maxCodepoints = 0);

}   // namespace search_passage
