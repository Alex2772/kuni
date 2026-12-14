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
 * @brief One term of the query with the spellings it may match in a note.
 * @details
 * A run of separators in the term (a space, -, _ or .) matches a space, a hyphen, an underscore, a dot or
 * nothing in the note: the way a question spells a name is not always the way the notes spell it - a hyphen
 * in the question, a space in the notes. The expansion is bounded: of the runs only the first two are flexible,
 * the rest stay as written, so a term cannot turn into an unbounded set of spellings. Every spelling has its
 * own byte length and is matched in the folded text, whose byte offsets are the source's: the passages and the
 * bolding wrap the spelling the note actually uses.
 */
struct TermVariants {
    AString term;                 ///< the folded term as written; the key of the df and the snippet maps
    AVector<AString> spellings;   ///< the variants, the term as written included
    bool alphabetic = false;      ///< the term is letters only: a prefix of a longer word may be bolded
};

/**
 * @brief The spellings of a folded term: the cartesian product of the first two separator runs expanded over
 *        `{space, -, _, ., nothing, as written}` and the remaining runs as written.
 */
TermVariants makeTermVariants(const AString& foldedTerm);

/// True when any spelling of the term occurs in the folded text.
bool containsVariant(AStringView folded, const TermVariants& term);

/// The occurrences of the term over its spellings, counted at distinct positions so two spellings of one run
/// do not inflate the count.
int countVariantOccurrences(AStringView folded, const TermVariants& term);

/**
 * @brief The query's words as terms: split at every codepoint that is not a word codepoint, folded the way
 *        #entry_grep folds, the words shorter than {@link MIN_TERM_CODEPOINTS} codepoints ignored (a
 *        #entry_grep term that short is rejected as well), deduplicated, first occurrence first.
 */
AVector<TermVariants> queryTerms(AStringView query);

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
