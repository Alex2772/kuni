//
// entry_grep: case-insensitive substring search over every note of the vault - diary entries (long-term memory),
// memory digests and pages. Substring rather than regex: the pattern comes from an LLM, and exact matching is
// easier to get right for both sides.
//
// `any_of` widens the search to "any of these words"; `all_of` narrows it to "every word required". The hits are
// ranked the way a search engine ranks pages: by inbound links - how many distinct notes link to the note (a
// digest is also linked by each of its sources, see Diary::noteLinkCounts) - and ties go newest first, so the
// match count no longer decides the order.
//
// Alex2772 (10 Dec 2026):
// any_of (multi-word probe) was added after measuring the recall eval: it is the strongest single path into the
// diary, while a single exact phrase is much weaker.
//
// Alex2772 (13 Dec 2026):
// one search over every note, as in a search engine: the model asks for a name and a hobby in one query (all_of),
// gets a hit list of pages, digests and entries - a page the query names by its exact title or alias first - and
// opens a hit with the tool its kind names (the footer). Relevance has more weight than the number of links: the
// score is idf-saturated term occurrences (BM25's saturation and length normalisation), lines that carry all the
// query's words at weight 1, a word in the note's own name at weight 2, and links at 0.1·ln(1 + links); ties go
// newest first. A hit is a link and the passage that answers the query: the heading `## [[name]]` (the same name
// the open tool takes), then the note's line that holds the most of the query's terms - a window around every
// term still not visible, at most three fragments per line, the words of the query in bold where the match
// begins at a word boundary (an alphabetic term also as a prefix of a longer word, a term with a digit only as
// a whole word), links bolded whole, a line bold as a whole left as is. links= and the kind labels stay out of model's
// sight; the ranking alone uses them.
//

#include "entry_grep.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <range/v3/view/take.hpp>

#include "entry_common.h"
#include "page_common.h"

namespace {
constexpr int DEFAULT_MAX_RESULTS = 20;
constexpr int MAX_RESULTS = 50;
constexpr std::size_t SNIPPET_WINDOW = 240;
constexpr std::size_t SNIPPET_AROUND = 120;
constexpr std::size_t SNIPPET_SENTENCE_SLACK = 40;
constexpr int SNIPPET_FRAGMENTS_MAX = 3;
constexpr std::size_t MIN_PATTERN_CODEPOINTS = 2;

enum class NoteKind {
    ENTRY,
    DIGEST,
    PAGE,
};

AString cpSlice(AStringView text, std::size_t cpStart, std::size_t cpCount) {
    return AString(AUtf8View(text.bytes()).substr(cpStart, cpCount).bytes());
}

bool isSentencePunctuation(AStringView cp) { return cp == "." || cp == "!" || cp == "?"; }

/**
 * @brief Cuts a long line to a window of about {@link SNIPPET_WINDOW} codepoints around the first occurrence of
 *        the given term, preferably at sentence bounds, `…` where something was cut away.
 */
AString snippetWindow(AStringView line, const AString& rarest) {
    if (rarest.empty()) {
        return AString(line).trim(" \t");
    }
    const auto foldedLine = entry_tools::foldCase(line);
    const auto bytePos = foldedLine.find(rarest);
    const auto total = entry_tools::codepointLength(line);
    if (bytePos == std::string_view::npos || total <= SNIPPET_WINDOW) {
        return AString(line).trim(" \t");
    }
    const auto rareCp = AUtf8View(line.bytes().substr(0, bytePos)).length();
    auto cpStart = rareCp > SNIPPET_AROUND ? rareCp - SNIPPET_AROUND : 0;
    auto cpEnd = std::min(total, cpStart + SNIPPET_WINDOW);
    if (cpEnd == total && cpEnd - cpStart < SNIPPET_WINDOW) {
        cpStart = cpEnd - SNIPPET_WINDOW;
    }
    // a sentence boundary may move the start earlier, but only within the window's own leading part - never past
    // the anchored term
    const auto leadingFrom = rareCp > SNIPPET_SENTENCE_SLACK ? rareCp - SNIPPET_SENTENCE_SLACK : 0;
    for (std::size_t i = cpStart; i > leadingFrom;) {
        --i;
        if (isSentencePunctuation(AUtf8View(line.bytes()).substr(i, 1).bytes())) {
            cpStart = i + 1;
            break;
        }
    }
    const auto lastSentenceEnd = rareCp + 1 > cpEnd - SNIPPET_SENTENCE_SLACK ? rareCp + 1 : cpEnd - SNIPPET_SENTENCE_SLACK;
    for (std::size_t i = cpEnd; i-- > lastSentenceEnd;) {
        if (isSentencePunctuation(AUtf8View(line.bytes()).substr(i, 1).bytes())) {
            cpEnd = i + 1;
            break;
        }
    }
    AString out;
    if (cpStart > 0) {
        out += "…";
    }
    out += cpSlice(line, cpStart, cpEnd - cpStart).trim(" \t");
    if (cpEnd < total) {
        out += "…";
    }
    return out;
}

/**
 * @brief The passage of one line: a window around every matched term of the line that no window shows yet, the
 *        rarest first, at most {@link SNIPPET_FRAGMENTS_MAX} fragments joined with ` … ` - a single window
 *        anchored on the rarest term alone would hide a term standing far away on the same line.
 */
AString snippetFragments(AStringView line, const AVector<int>& lineTerms, const AVector<AString>& matchedTerms,
                         const AMap<AString, int>& termDf) {
    if (lineTerms.empty()) {
        return snippetWindow(line, AString {});
    }
    auto order = lineTerms;   // stable: ties keep the query's order
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        return termDf.at(matchedTerms[std::size_t(a)]) < termDf.at(matchedTerms[std::size_t(b)]);
    });
    AString fragments = snippetWindow(line, matchedTerms[std::size_t(order.first())]);
    int count = 1;
    for (auto it = order.begin() + 1; it != order.end() && count < SNIPPET_FRAGMENTS_MAX; ++it) {
        const auto& term = matchedTerms[std::size_t(*it)];
        if (entry_tools::foldCase(fragments).contains(entry_tools::foldCase(term))) {
            continue;   // the term is visible in one of the fragments already
        }
        fragments += " … ";
        fragments += snippetWindow(line, term);
        ++count;
    }
    return fragments;
}

/**
 * @brief The title part of a note name: the name without its leading date and time ("2026-07-08 05-30-38
 *        Анастасия …" loses the stamp, "1000" loses everything). Empty when the name is a stamp or an id only.
 */
AString titlePartOfName(AStringView name) {
    auto isStampByte = [](char c) {
        return (c >= '0' && c <= '9') || c == '-' || c == ':' || c == ' ' || c == '.' || c == 'T' || c == '\t';
    };
    std::size_t i = 0;
    while (i < name.size()) {
        const auto byte = static_cast<unsigned char>(name[i]);
        if (isStampByte(static_cast<char>(byte))) {
            ++i;
        } else if (byte == 0xE2 && i + 2 < name.size()) {
            i += 3;   // the en or em dash of a time range, three UTF-8 bytes
        } else {
            break;
        }
    }
    return AString(AStringView(name).substr(i)).trim(" \t");
}

/**
 * @brief The line stripped of the markup an opening title line carries: a leading heading marker, `**` pairs and
 *        escaped characters, trimmed - what remains is comparable with the note's title, folded.
 */
AString stripTitleMarkup(AStringView line) {
    // owned AString, not a view: trim() yields a view into the temporary
    const AString text = AString(line).trim(" \t");
    std::size_t begin = 0;
    while (begin < text.size() && (text[begin] == '#' || text[begin] == '*' || text[begin] == '\\' ||
                                   text[begin] == ' ')) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin && (text[end - 1] == '#' || text[end - 1] == '*' || text[end - 1] == '\\' ||
                           text[end - 1] == ' ')) {
        --end;
    }
    return AString(AStringView(text).substr(begin, end - begin)).replacedAll("\\", "");
}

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
 * @brief The spellings of a term: the cartesian product of the first two separator runs expanded over
 *        `{space, -, _, ., nothing, as written}` and the remaining runs as written.
 */
TermVariants makeTermVariants(const AString& foldedTerm) {
    auto isSeparator = [](char c) { return c == ' ' || c == '-' || c == '_' || c == '.'; };
    bool alphabetic = !foldedTerm.empty();
    for (AChar c : AUtf8View(foldedTerm.bytes())) {
        if (!entry_tools::isLetterCodepoint(c.codepoint())) {
            alphabetic = false;
        }
    }
    // the term cut into segments: literals and separator runs, starting and ending with a literal
    AVector<AString> segments;
    AVector<std::size_t> runSegments;
    std::size_t i = 0;
    AString literal;
    while (i < foldedTerm.size()) {
        if (isSeparator(foldedTerm[i])) {
            segments << literal;
            literal.clear();
            const auto runStart = i;
            while (i < foldedTerm.size() && isSeparator(foldedTerm[i])) {
                ++i;
            }
            segments << AString(AStringView(foldedTerm).substr(runStart, i - runStart));
            runSegments << segments.size() - 1;
        } else {
            literal += foldedTerm[i];
            ++i;
        }
    }
    segments << literal;
    // the options of each run segment: the first two runs expand, the rest stay as written
    AVector<AVector<AString>> options;
    int expanded = 0;
    for (std::size_t k = 0; k < runSegments.size(); ++k) {
        const auto& run = segments[std::size_t(runSegments[k])];
        if (expanded < 2) {
            ++expanded;
            options << AVector<AString> { " ", "-", "_", ".", "", run };
        } else {
            options << AVector<AString> { run };
        }
    }
    AVector<AString> spellings { AString {} };
    std::size_t runSeen = 0;
    for (std::size_t k = 0; k < segments.size(); ++k) {
        AVector<AString> next;
        if (runSeen < runSegments.size() && runSegments[runSeen] == k) {
            for (const auto& spelling : spellings) {
                for (const auto& option : options[runSeen]) {
                    next << spelling + option;
                }
            }
            ++runSeen;
        } else {
            for (const auto& spelling : spellings) {
                next << spelling + segments[k];
            }
        }
        spellings = std::move(next);
    }
    return TermVariants { .term = foldedTerm, .spellings = std::move(spellings), .alphabetic = alphabetic };
}

/// The first position of any spelling of the term in the folded text, npos when none.
std::size_t findVariant(AStringView folded, const TermVariants& term) {
    for (const auto& spelling : term.spellings) {
        if (spelling.empty()) {
            continue;
        }
        const auto pos = folded.find(spelling);
        if (pos != AString::NPOS) {
            return pos;
        }
    }
    return AString::NPOS;
}

/// True when any spelling of the term occurs in the folded text.
bool containsVariant(AStringView folded, const TermVariants& term) {
    return findVariant(folded, term) != AString::NPOS;
}

/// The occurrences of the term over its spellings, counted at distinct positions so two spellings of one run
/// do not inflate the count.
int countVariantOccurrences(AStringView folded, const TermVariants& term) {
    ASet<std::size_t> positions;
    for (const auto& spelling : term.spellings) {
        if (spelling.empty()) {
            continue;
        }
        for (auto pos = folded.find(spelling); pos != AString::NPOS; pos = folded.find(spelling, pos + spelling.size())) {
            positions << pos;
        }
    }
    return int(positions.size());
}

char32_t prevCodepoint(AStringView bytes, std::size_t bytePos) noexcept {
    if (bytePos == 0) {
        return 0;
    }
    std::size_t lead = bytePos - 1;
    while (lead > 0 && (static_cast<std::uint8_t>(bytes[lead]) & 0xC0) == 0x80) {
        --lead;
    }
    for (AChar c : AUtf8View(bytes.substr(lead, bytePos - lead))) {
        return c.codepoint();
    }
    return 0;
}

char32_t nextCodepoint(AStringView bytes, std::size_t bytePos) noexcept {
    if (bytePos >= bytes.size()) {
        return 0;
    }
    for (AChar c : AUtf8View(bytes.substr(bytePos))) {
        return c.codepoint();
    }
    return 0;
}

/**
 * @brief The bolding rule: the match must begin at a word boundary - a suffix or an infix is never bolded - and
 *        it may end inside a longer word only when the term is letters only: an alphabetic term bolds as a
 *        prefix (a query word is usually a stem), a term carrying a digit or another non-letter bolds only as a
 *        whole word. The edges of the searched text count as boundaries.
 */
bool boldableOccurrence(AStringView bytes, std::size_t bytePos, std::size_t byteLen, const TermVariants& term) noexcept {
    if (entry_tools::isWordCodepoint(prevCodepoint(bytes, bytePos))) {
        return false;
    }
    return !entry_tools::isWordCodepoint(nextCodepoint(bytes, bytePos + byteLen)) || term.alphabetic;
}

/**
 * @brief True when the text holds the term at least once at a boldable position; the folded byte offsets of
 *        {@link util::foldCase} match the source, so the neighbours are checked on the source itself.
 */
bool hasBoldableOccurrence(AStringView text, const TermVariants& term) {
    const auto folded = entry_tools::foldCase(text);
    for (const auto& spelling : term.spellings) {
        if (spelling.empty()) {
            continue;
        }
        for (auto pos = folded.find(spelling); pos != AString::NPOS;
             pos = folded.find(spelling, pos + spelling.size())) {
            if (boldableOccurrence(text.bytes(), pos, spelling.size(), term)) {
                return true;
            }
        }
    }
    return false;
}

/**
 * @brief Wraps every occurrence of every term in a plain (link-free) text: `**term**` in the spelling the note
 *        uses (any spelling the term may match); at one position the longest match wins. A match that begins
 *        inside a longer word is passed over:
 *        it makes the note a hit, but the emphasis goes to matches that begin at a word boundary.
 */
AString boldPlain(AStringView text, const AVector<TermVariants>& terms) {
    AString result;
    std::size_t start = 0;
    const auto bytes = text.bytes();
    for (;;) {
        const auto folded = entry_tools::foldCase(AStringView(bytes.substr(start)));
        std::size_t bestPos = AString::NPOS;
        std::size_t bestLen = 0;
        for (const auto& term : terms) {
            std::size_t termPos = AString::NPOS;
            std::size_t termLen = 0;
            for (const auto& spelling : term.spellings) {
                if (spelling.empty()) {
                    continue;
                }
                for (auto pos = folded.find(spelling); pos != AString::NPOS;
                     pos = folded.find(spelling, pos + spelling.size())) {
                    if (!boldableOccurrence(bytes, start + pos, spelling.size(), term)) {
                        continue;   // begins inside a longer word: visible as is, not bolded
                    }
                    if (pos < termPos || (pos == termPos && spelling.size() > termLen)) {
                        termPos = pos;
                        termLen = spelling.size();
                    }
                    break;   // this spelling's earliest boldable occurrence is its candidate
                }
            }
            if (termPos < bestPos || (termPos == bestPos && termLen > bestLen)) {
                bestPos = termPos;
                bestLen = termLen;
            }
        }
        if (bestPos == AString::NPOS) {
            break;
        }
        result += AString(bytes.substr(start, bestPos));
        result += "**";
        result += AString(bytes.substr(start + bestPos, bestLen));
        result += "**";
        start += bestPos + bestLen;
    }
    result += AString(bytes.substr(start));
    return result;
}

/**
 * @brief Bolds a `[[…]]` segment: a term that is the target, or part of it, bolds the whole link
 *        (`**[[target]]**`, `**[[target|alias]]**`); a term inside the visible alias of `[[target|alias]]` bolds
 *        the alias only, `[[target|**alias**]]`. The bolding rule of the plain text applies to any spelling the
 *        term may match: the link's brackets are boundaries, so a match that begins at the target's or the
 *        alias's edge qualifies.
 */
AString boldLink(AStringView inner, const AVector<TermVariants>& terms) {
    const auto bar = inner.find('|');
    if (bar != std::string_view::npos) {
        const auto target = inner.substr(0, bar);
        for (const auto& term : terms) {
            if (hasBoldableOccurrence(target, term)) {
                return "**[[" + AString(inner) + "]]**";
            }
        }
        const auto alias = inner.substr(bar + 1);
        for (const auto& term : terms) {
            if (hasBoldableOccurrence(alias, term)) {
                return "[[" + AString(target) + "|**" + AString(alias) + "**]]";
            }
        }
        return "[[" + AString(inner) + "]]";
    }
    for (const auto& term : terms) {
        if (hasBoldableOccurrence(inner, term)) {
            return "**[[" + AString(inner) + "]]**";
        }
    }
    return "[[" + AString(inner) + "]]";
}

/**
 * @brief Bolds the query's terms in the passage: plain text occurrence by occurrence, `[[…]]` segments by the
 *        link rules. The heading is never bolded - it never goes through here. A passage line that is bold as a
 *        whole in the source already starts and ends with `**`: a bold inside would nest, so it is printed as is.
 */
AString boldPassage(AStringView passage, const AVector<TermVariants>& terms) {
    if (passage.startsWith("**") && passage.endsWith("**") && passage.size() >= 4) {
        return AString(passage);
    }
    AString result;
    const auto bytes = passage.bytes();
    std::size_t start = 0;
    for (;;) {
        const auto open = bytes.find("[[", start);
        if (open == std::string_view::npos) {
            result += boldPlain(AStringView(bytes.substr(start)), terms);
            break;
        }
        result += boldPlain(AStringView(bytes.substr(start, open - start)), terms);
        const auto close = bytes.find("]]", open + 2);
        if (close == std::string_view::npos) {
            // an unterminated link (the snippet window cut it): the tail stays as it is
            result += AString(bytes.substr(open));
            break;
        }
        result += boldLink(AStringView(bytes.substr(open + 2, close - open - 2)), terms);
        start = close + 2;
    }
    return result;
}

// Alex2772 (13 Dec 2026): the passage shows every term of the query. The line of the earliest term position
// usually quotes the common term of a two-term query and hides the rare one - measured on the owner's two-word
// probe: 8 of 20 passages named the common word only. So the passage is the smallest set of lines that covers the
// matched terms: the line with the most distinct terms first, then, rarest uncovered term first, the first line
// that carries it; at most three lines.
/**
 * @brief One line of a candidate, for the snippet selection: its span in the searched text, its trimmed text, the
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
 * @brief The lines of the passage, in print order: the first line that carries every matched term of the query;
 *        otherwise the smallest set of lines that covers them - the line with the most distinct terms first, then,
 *        for each term still uncovered (the rarest first, by df over the searched notes), the first line that
 *        carries it - at most three lines.
 */
AVector<int> selectPassageLines(const AVector<LinePiece>& lines, const AVector<AString>& matchedTerms,
                                const AMap<AString, int>& termDf) {
    // a content line wins over the title line: the note's own name repeated as the first line (a digest's or a
    // page's `# title` line included) hides the line that states the fact. When only the title line carries the
    // terms, it is shown as is.
    AVector<std::size_t> pool;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (!lines[i].titleLine) {
            pool << i;
        }
    }
    if (pool.empty()) {
        for (std::size_t i = 0; i < lines.size(); ++i) {
            pool << i;
        }
    }
    AVector<int> chosen;
    for (std::size_t i = 0; i < pool.size(); ++i) {
        if (lines[pool[i]].terms.size() == matchedTerms.size()) {
            chosen << int(pool[i]);
            return chosen;
        }
    }
    std::size_t best = 0;
    for (std::size_t i = 1; i < pool.size(); ++i) {
        if (lines[pool[i]].distinct > lines[pool[best]].distinct) {
            best = i;
        }
    }
    chosen << int(pool[best]);
    ASet<int> covered(lines[pool[best]].terms.begin(), lines[pool[best]].terms.end());
    AVector<int> remaining;
    for (std::size_t t = 0; t < matchedTerms.size(); ++t) {
        if (!covered.contains(int(t))) {
            remaining << int(t);
        }
    }
    std::stable_sort(remaining.begin(), remaining.end(), [&](int a, int b) {
        return termDf.at(matchedTerms[a]) < termDf.at(matchedTerms[b]);
    });
    for (int ti : remaining) {
        if (covered.contains(ti) || chosen.size() == 3) {
            continue;
        }
        for (std::size_t i = 0; i < pool.size(); ++i) {
            if (lines[pool[i]].terms.contains(ti)) {
                chosen << int(pool[i]);
                for (int t : lines[pool[i]].terms) {
                    covered << t;
                }
                break;
            }
        }
    }
    return chosen;
}
}   // namespace

OpenAITools::Tool tools::entryGrep(Diary& diary) {
    return {
        .name = "entry_grep",
        .description = "Finds any of YOUR notes - diary entries (long-term memory), memory digests and pages - "
                       "containing an exact word, name or phrase, case-insensitive (Latin and Cyrillic). Each hit "
                       "is a link and the passage that answers the query: the heading `## [[name]]` and the note's "
                       "line with the words of the query in bold - open the name with #entry_read (an entry), "
                       "#digest_read (the name starts with digest-L) or #page_read (a page). A page the query "
                       "names by its exact title or alias comes first, even when its text matches none of the "
                       "terms. Use it when you need an exact match (a nickname, a place, a quote); for recalling "
                       "by meaning use #entry_search. To require several words pass them in all_of: only notes "
                       "containing every one of them match. any_of is the other direction (\"any of these words\") "
                       "- a good first probe when you only vaguely remember the topic. Hits are ranked by "
                       "relevance to the query - how strongly the words occur, the note's length taken into "
                       "account, lines that carry all the words counting extra, a word in the note's own name "
                       "lifting it - and only a small bonus for inbound links (a digest is also linked by the "
                       "facts it summarises); ties go newest first.",
        .parameters =
            {
                .properties =
                    {
                        {"pattern", {
                                        .type = "string",
                                        .description = "Exact text to look for (one substring), e.g. a name. At least 2 characters. Pass null if you use all_of or any_of.",
                                        .nullable = true,
                                    }},
                        {"all_of", {
                                       .type = "array",
                                       .description = "Require several words at once: a note matches only when it contains every term (case-insensitive, Latin and Cyrillic). Each term must be at least 2 characters. Pass null to search for a single pattern.",
                                       .nullable = true,
                                       .items = OpenAITools::Tool::Parameters::Property::make({.type = "string"}),
                                   }},
                        {"any_of", {
                                       .type = "array",
                                       .description = "Search for several words at once: a note matches if it contains at least one of them. Each term must be at least 2 characters. Pass null to search for a single pattern.",
                                       .nullable = true,
                                       .items = OpenAITools::Tool::Parameters::Property::make({.type = "string"}),
                                   }},
                        {"max_results", {.type = "integer", .description = "Max hits to list, default {}, capped at {}. Pass null for default."_format(DEFAULT_MAX_RESULTS, MAX_RESULTS), .nullable = true}},
                    },
                .required = {"pattern", "all_of", "any_of", "max_results"},
            },
        .handler = [&diary](OpenAITools::Ctx ctx) -> AFuture<AString> {
            AString pattern;
            if (!entry_tools::isUnset(ctx.args["pattern"])) {
                pattern = ctx.args["pattern"].asStringOpt().valueOrException("pattern must be a string");
            }
            AVector<AString> allOf;
            if (auto terms = ctx.args["all_of"].asArrayOpt()) {
                for (const auto& term : *terms) {
                    allOf << term.asStringOpt().valueOrException("all_of must be an array of strings");
                }
            }
            AVector<AString> anyOf;
            if (auto terms = ctx.args["any_of"].asArrayOpt()) {
                for (const auto& term : *terms) {
                    anyOf << term.asStringOpt().valueOrException("any_of must be an array of strings");
                }
            }
            const int maxResults = entry_tools::parseLimit(ctx.args["max_results"], DEFAULT_MAX_RESULTS, MAX_RESULTS);

            if (pattern.empty() && allOf.empty() && anyOf.empty()) {
                co_return "Pass either a single pattern or all_of / any_of terms.";
            }
            if (!pattern.empty() && entry_tools::codepointLength(pattern) < MIN_PATTERN_CODEPOINTS) {
                co_return "Pattern is too short: pass at least {} characters so the search stays meaningful."_format(MIN_PATTERN_CODEPOINTS);
            }
            for (const auto& term : allOf) {
                if (entry_tools::codepointLength(term) < MIN_PATTERN_CODEPOINTS) {
                    co_return "all_of term \"{}\" is too short: pass at least {} characters so the search stays meaningful."_format(term, MIN_PATTERN_CODEPOINTS);
                }
            }
            for (const auto& term : anyOf) {
                if (entry_tools::codepointLength(term) < MIN_PATTERN_CODEPOINTS) {
                    co_return "any_of term \"{}\" is too short: pass at least {} characters so the search stays meaningful."_format(term, MIN_PATTERN_CODEPOINTS);
                }
            }

            const auto foldedPattern = pattern.empty() ? AString {} : entry_tools::foldCase(pattern);
            AVector<AString> foldedAllOf;
            for (const auto& term : allOf) {
                foldedAllOf << entry_tools::foldCase(term);
            }
            AVector<AString> foldedAnyOf;
            for (const auto& term : anyOf) {
                foldedAnyOf << entry_tools::foldCase(term);
            }
            // the query's terms, deduplicated: they drive the snippet (the line that contains the most of them)
            AVector<AString> foldedTerms;
            const auto pushTerm = [&](const AString& term) {
                if (!term.empty() && !foldedTerms.contains(term)) {
                    foldedTerms << term;
                }
            };
            pushTerm(foldedPattern);
            for (const auto& term : foldedAllOf) {
                pushTerm(term);
            }
            for (const auto& term : foldedAnyOf) {
                pushTerm(term);
            }
            // each term carries the spellings it may match in a note (a separator run of the term matches any
            // separator or nothing): presence, the snippets, tf and the bolding all work per spelling
            AVector<TermVariants> queryTerms;
            for (const auto& term : foldedTerms) {
                queryTerms << makeTermVariants(term);
            }

            // the search-engine ranking: the index counts, per folded link target, how many distinct notes link
            // with it; a note's inbound count is the sum over its own names (see entry_tools::inboundLinkCount)
            const auto& linkCounts = diary.noteLinkCounts();

            // rarity of a query term: how few of the matched notes contain it. The snippet window centres on the
            // first occurrence of the rarest term - the words the query is about, not the common ones.
            AMap<AString, int> termNoteCounts;

            // idf comes from the same scan: N = notes searched, df(t) = notes containing the term, whatever the
            // modes matched afterwards. The df is also the rarity the snippet anchors and covers by: on an all_of
            // query every matched note contains every term, so counting matched notes would tie all terms.
            int notesSearched = 0;
            AMap<AString, int> termDf;

            struct Candidate {
                NoteKind kind;

                /**
                 * @brief The name the open tool takes (the heading's link).
                 */
                AString name;

                int links = 0;

                /**
                 * @brief The lines the passage may be built from (the ones carrying at least one matched term),
                 *        in note order.
                 */
                AVector<LinePiece> lines;

                AVector<AString> matchedTerms;
                AVector<TermVariants> matchedVariants;
                AVector<int> tf;
                AVector<int> nameHit;
                int coLines = 0;
                int len = 0;
                double score = 0;
            };

            AVector<Candidate> candidates;
            const auto search = [&](NoteKind kind, AString name, AStringView nameText, int links, AStringView text) {
                // a digest or a page is searched as its title plus its body - what the open tool shows
                const auto foldedBody = entry_tools::foldCase(text);
                notesSearched += 1;

                // one pass over the query's terms: presence decides candidacy and fills df
                AVector<AString> matchedTerms;
                AVector<TermVariants> matchedVariants;
                for (const auto& term : queryTerms) {
                    if (term.term.empty()) {
                        continue;
                    }
                    if (containsVariant(foldedBody, term)) {
                        ++termDf[term.term];
                        matchedTerms << term.term;
                        matchedVariants.push_back(term);
                    }
                }
                const auto isMatched = [&](AStringView term) {
                    return std::find(matchedTerms.begin(), matchedTerms.end(), term) != matchedTerms.end();
                };
                const bool allOfOk = std::all_of(foldedAllOf.begin(), foldedAllOf.end(), isMatched);
                const bool patternOk = foldedPattern.empty() || isMatched(foldedPattern);
                const bool anyOfOk = foldedAnyOf.empty() ||
                                     std::any_of(foldedAnyOf.begin(), foldedAnyOf.end(), isMatched);
                if (!allOfOk || !patternOk || !anyOfOk) {
                    return;
                }

                // the note's own title: an entry with a dated name ("2026-07-08 05-30-38 Анастасия …") opens
                // with the bold title line; a digest or a page is searched as title + body, so its first line is
                // the title and the body may repeat it as a `# title` line. Those are the title lines the
                // passage prefers a content line over.
                const auto titlePart = titlePartOfName(name);
                const bool entryTitled = kind == NoteKind::ENTRY && !titlePart.empty();
                const auto foldedTitle = entry_tools::foldCase(
                    entryTitled ? titlePart
                                : stripTitleMarkup(AStringView(foldedBody).substr(0, foldedBody.find('\n'))));

                Candidate candidate;
                candidate.kind = kind;
                candidate.name = std::move(name);
                candidate.links = links;
                candidate.len = int(foldedBody.size());
                candidate.matchedTerms = std::move(matchedTerms);
                candidate.matchedVariants = std::move(matchedVariants);

                // tf, nameHit and the snippet's line pieces in one pass over the candidate's lines; coLines is
                // the number of lines that carry every matched term of the query
                const auto foldedNameText = entry_tools::foldCase(nameText);
                const auto textBytes = text.bytes();
                const auto foldedBytes = foldedBody.bytes();
                std::size_t lineStart = 0;
                for (;;) {
                    const auto nl = textBytes.find('\n', lineStart);
                    const auto lineLen = (nl == std::string_view::npos ? textBytes.size() : nl) - lineStart;
                    LinePiece piece;
                    piece.start = int(lineStart);
                    piece.len = int(lineLen);
                    bool every = true;
                    for (std::size_t ti = 0; ti < candidate.matchedVariants.size(); ++ti) {
                        if (findVariant(AStringView(foldedBytes.substr(lineStart, lineLen)),
                                        candidate.matchedVariants[ti]) != std::string_view::npos) {
                            piece.terms << int(ti);
                        } else {
                            every = false;
                        }
                    }
                    piece.distinct = int(piece.terms.size());
                    if (every) {
                        ++candidate.coLines;
                    }
                    if (piece.terms.size() > 0) {
                        piece.text = AString(textBytes.substr(lineStart, lineLen)).trim(" \t");
                        piece.titleLine = (entryTitled && piece.start == 0) ||
                                          (kind != NoteKind::ENTRY &&
                                           entry_tools::foldCase(stripTitleMarkup(piece.text)) == foldedTitle);
                        candidate.lines.push_back(std::move(piece));
                    }
                    if (nl == std::string_view::npos) {
                        break;
                    }
                    lineStart = nl + 1;
                }

                for (const auto& term : candidate.matchedVariants) {
                    candidate.tf << countVariantOccurrences(foldedBody, term);
                    candidate.nameHit << (containsVariant(foldedNameText, term) ? 1 : 0);
                }
                candidates.push_back(std::move(candidate));
            };

            for (const auto& entry : diary.list()) {
                search(NoteKind::ENTRY,
                       entry.fileStemOrId(),
                       entry.fileStemOrId(),
                       entry_tools::inboundLinkCount(linkCounts, { entry.fileStemOrId(), entry.id }),
                       entry.freeformBody);
            }
            for (const auto& digest : diary.digests().list()) {
                search(NoteKind::DIGEST,
                       digest.fileName,
                       digest.fileName,
                       entry_tools::inboundLinkCount(linkCounts, { digest.id, digest.fileName }),
                       digest.title + "\n" + digest.text);
            }
            for (const auto& page : diary.pages().list()) {
                AVector<AStringView> names;
                names << page.title;
                names << page.aliases;
                names << page.fileName;
                search(NoteKind::PAGE,
                       page.title,
                       page.title + " " + AStringVector(page.aliases).join(" "),
                       entry_tools::inboundLinkCount(linkCounts, names),
                       page.title + "\n" + page.note);
            }

            // Alex2772 (13 Dec 2026): relevance over authority, measured on the real vault - the holders of facts
            // are raw entries with 0-3 links, and every weight put on links pushed the big pages and digests that
            // merely mention the words above them. idf·sat (BM25's saturation and length normalisation), lines
            // that carry all the words at weight 1, the note's own name at weight 2, links at 0.1·ln(1 + links).
            constexpr double BM25_K = 1.2;
            constexpr double BM25_B = 0.75;
            const double avgLen = double(std::accumulate(candidates.begin(), candidates.end(), std::int64_t {},
                                                         [](std::int64_t sum, const Candidate& c) { return sum + c.len; })) /
                                  double(candidates.size());
            AMap<AString, double> idf;
            for (const auto& [term, df] : termDf) {
                if (df > 0) {
                    idf.emplace(term, std::log(double(notesSearched) / double(df)));
                }
            }
            for (auto& candidate : candidates) {
                double score = 0;
                double idfMass = 0;
                double nameBonus = 0;
                for (std::size_t i = 0; i < candidate.matchedTerms.size(); ++i) {
                    const auto it = idf.find(candidate.matchedTerms[i]);
                    const double idfT = it == idf.end() ? 0.0 : it->second;
                    const double tf = candidate.tf[i];
                    const double sat = tf * (BM25_K + 1) /
                                       (tf + BM25_K * (1 - BM25_B + BM25_B * candidate.len / avgLen));
                    score += idfT * sat;
                    idfMass += idfT;
                    if (candidate.nameHit[i]) {
                        nameBonus += idfT;
                    }
                }
                score += 1.0 * idfMass * candidate.coLines;
                score += 2.0 * nameBonus;
                score += 0.1 * std::log1p(double(candidate.links));
                candidate.score = score;
            }

            // navigational resolution, before any output decision: a query that is one word names a page - the
            // page whose title or alias equals that word (compact, case-insensitive comparison) is the first hit
            // even when its text matches nothing. A two-word query never fires (measured).
            const int termTotal = int(allOf.size()) + int(anyOf.size()) + (pattern.empty() ? 0 : 1);
            AString navTitle;
            AString navLine;
            bool navIsCandidate = false;
            if (termTotal == 1) {
                const auto singleTerm = allOf.empty() ? (anyOf.empty() ? pattern : anyOf.first()) : allOf.first();
                const bool literal = pattern.empty() ||
                                     pattern.find_first_of(".^$|()[]{}*+?\\") == AString::NPOS;
                if (literal) {
                    const auto compactQuery = page_tools::compactName(singleTerm);
                    for (const auto& page : diary.pages().list()) {
                        bool named = page_tools::compactName(page.title) == compactQuery;
                        for (const auto& alias : page.aliases) {
                            named = named || page_tools::compactName(alias) == compactQuery;
                        }
                        if (!named) {
                            continue;
                        }
                        navTitle = page.title;
                        navIsCandidate = std::any_of(candidates.begin(), candidates.end(), [&](const Candidate& c) {
                            return c.kind == NoteKind::PAGE && c.name == navTitle;
                        });
                        if (!navIsCandidate) {
                            // the page's text matched none of the terms: returned anyway, its first content line
                            // shown - several pages open with their own name, and a bare title hides the line
                            // that states what the page is about
                            const auto foldedPageTitle = entry_tools::foldCase(page.title);
                            const AString* contentLine = nullptr;
                            const auto noteLines = AString(page.note).split('\n');
                            for (const auto& line : noteLines) {
                                if (entry_tools::foldCase(stripTitleMarkup(line)) == foldedPageTitle) {
                                    continue;
                                }
                                contentLine = &line;
                                break;
                            }
                            // Alex2772 (13 Dec 2026): trim() yields a view into the split's vector, which is a
                            // temporary and dies on this very line - the line is copied into an owning AString at
                            // once, not kept as a view
                            // owned AString, not a view: trim() yields a view into the temporary
                            const AString firstLine =
                                AString(contentLine == nullptr ? AString(noteLines.first()) : *contentLine)
                                    .trim(" \t");
                            navLine = firstLine.empty() ? AString(page.title) : firstLine;
                        }
                        break;
                    }
                }
            }

            if (candidates.empty() && navTitle.empty()) {
                // the terms the way the header of a result spells them: the model sees they were separate
                // terms, not one phrase
                AString query;
                if (!pattern.empty()) {
                    query += " pattern=\"{}\""_format(pattern);
                }
                if (!allOf.empty()) {
                    query += " all_of=\"{}\""_format(AStringVector(allOf).join(", "));
                }
                if (!anyOf.empty()) {
                    query += " any_of=\"{}\" terms_total=\"{}\""_format(AStringVector(anyOf).join(", "), anyOf.size());
                }
                co_return "No notes contain{}. If you recall by meaning rather than by exact text, try #entry_search."_format(query);
            }

            std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
                if (a.score != b.score) {
                    return a.score > b.score;
                }
                if (a.links != b.links) {
                    return a.links > b.links;
                }
                // tie: newest first. Entry note names start with a timestamp (unix seconds), so the larger name
                // is the newer note; digests and pages carry no clock in their names, the same comparison just
                // keeps the order deterministic. No level rule for digests: the count alone decides.
                return a.name > b.name;
            });

            if (!navTitle.empty()) {
                if (navIsCandidate) {
                    // the named page is a candidate: it is the first hit, above whatever scored higher
                    auto it = std::find_if(candidates.begin(), candidates.end(), [&](const Candidate& c) {
                        return c.kind == NoteKind::PAGE && c.name == navTitle;
                    });
                    std::rotate(candidates.begin(), it, it + 1);
                } else {
                    Candidate nav;
                    nav.kind = NoteKind::PAGE;
                    nav.name = navTitle;
                    nav.lines.push_back(LinePiece { .text = std::move(navLine) });
                    candidates.insert(candidates.begin(), std::move(nav));
                }
            }

            AString out = "<diary_grep";
            if (!pattern.empty()) {
                out += " pattern=\"{}\""_format(pattern);
            }
            if (!allOf.empty()) {
                out += " all_of=\"{}\""_format(AStringVector(allOf).join(", "));
            }
            if (!anyOf.empty()) {
                out += " any_of=\"{}\" terms_total=\"{}\""_format(AStringVector(anyOf).join(", "), anyOf.size());
            }
            // the navigational page counts as matched the same way it counts in shown: the two numbers are the
            // same population
            const auto matchedCount = candidates.size();
            out += " notes_matched=\"{}\" shown=\"{}\">\n"_format(matchedCount, std::min<std::size_t>(candidates.size(), static_cast<std::size_t>(maxResults)));
            for (const auto& hit : candidates | ranges::view::take(maxResults)) {
                out += "## [[{}]]\n\n"_format(hit.name);
                const auto chosen = selectPassageLines(hit.lines, hit.matchedTerms, termDf);
                bool firstLine = true;
                for (int li : chosen) {
                    if (!firstLine) {
                        out += "\n";
                    }
                    firstLine = false;
                    // each printed line shows a fragment per matched term still not visible (df over the
                    // searched notes picks the order), at most three fragments per line
                    out += boldPassage(snippetFragments(hit.lines[std::size_t(li)].text,
                                                        hit.lines[std::size_t(li)].terms, hit.matchedTerms, termDf),
                                       hit.matchedVariants);
                }
                out += "\n\n";
            }

            // the footer: one line, the same name that stands in the brackets; the closing tag on its own line,
            // the way #entry_read ends its result
            out += "open the name in [[]] with #page_read (a page), #digest_read (the name starts with digest-L) "
                   "or #entry_read (the name starts with a date)\n";
            out += "</diary_grep>";
            co_return out;
        },
    };
}
