//
// The passage machinery of a search-engine hit, extracted from entry_grep.cpp when the entry_search cards
// became hits of the same shape (see search_passage.h). The functions the header declares live in the named
// namespace; the rest is shared between them here.
//

#include "search_passage.h"

#include <algorithm>
#include <cstdint>

namespace search_passage {
namespace {
constexpr std::size_t SNIPPET_WINDOW = 240;
constexpr std::size_t SNIPPET_AROUND = 120;
constexpr std::size_t SNIPPET_SENTENCE_SLACK = 40;
constexpr int SNIPPET_FRAGMENTS_MAX = 3;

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
AString snippetFragments(
    AStringView line, const AVector<int>& lineTerms, const AVector<AString>& matchedTerms, const AMap<AString, int>& termDf) {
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

char32_t nextCodepoint(AStringView bytes, std::size_t bytePos) noexcept;

/**
 * @brief True when the occurrence of a stem is a valid one: a stem matches only as the beginning of a longer
 *        word - it must be followed by a letter codepoint (#entry_tools::isWordCodepoint), so the stem as a
 *        truncated whole word (nothing follows, a space, punctuation) is not an occurrence. The folded byte
 *        offsets are the source's, so the check on the folded text holds for the source.
 */
bool validStemOccurrence(AStringView folded, std::size_t bytePos, std::size_t byteLen) noexcept {
    return entry_tools::isWordCodepoint(nextCodepoint(folded, bytePos + byteLen));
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
    // the stems, the beginning of a longer word only: a stem as a truncated whole word is not an occurrence
    for (const auto& stem : term.stems) {
        for (auto pos = folded.find(stem); pos != AString::NPOS; pos = folded.find(stem, pos + stem.size())) {
            if (validStemOccurrence(folded, pos, stem.size())) {
                return pos;
            }
        }
    }
    return AString::NPOS;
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
        for (auto pos = folded.find(spelling); pos != AString::NPOS; pos = folded.find(spelling, pos + spelling.size())) {
            if (boldableOccurrence(text.bytes(), pos, spelling.size(), term)) {
                return true;
            }
        }
    }
    for (const auto& stem : term.stems) {
        for (auto pos = folded.find(stem); pos != AString::NPOS; pos = folded.find(stem, pos + stem.size())) {
            if (!validStemOccurrence(folded, pos, stem.size())) {
                continue;
            }
            if (boldableOccurrence(text.bytes(), pos, stem.size(), term)) {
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
                for (auto pos = folded.find(spelling); pos != AString::NPOS; pos = folded.find(spelling, pos + spelling.size())) {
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
            // a stem occurrence is bolded the way an alphabetic term's beginning-of-a-longer-word occurrence
            // is: the word boundary before and the letter after - the exact spelling, standing at the same
            // position, is the longer match and wins the emphasis
            for (const auto& stem : term.stems) {
                if (stem.empty()) {
                    continue;
                }
                for (auto pos = folded.find(stem); pos != AString::NPOS; pos = folded.find(stem, pos + stem.size())) {
                    if (!validStemOccurrence(folded, pos, stem.size())) {
                        continue;
                    }
                    if (!boldableOccurrence(bytes, start + pos, stem.size(), term)) {
                        continue;   // begins inside a longer word: visible as is, not bolded
                    }
                    if (pos < termPos || (pos == termPos && stem.size() > termLen)) {
                        termPos = pos;
                        termLen = stem.size();
                    }
                    break;   // this stem's earliest valid boldable occurrence is its candidate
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
 * @brief The lines of the passage, in print order: the first line that carries every matched term of the query;
 *        otherwise the smallest set of lines that covers them - the line with the most distinct terms first, then,
 *        for each term still uncovered (the rarest first, by df over the searched notes), the first line that
 *        carries it - at most `maxLines` lines.
 */
AVector<int> selectPassageLines(
    const AVector<LinePiece>& lines, const AVector<AString>& matchedTerms, const AMap<AString, int>& termDf, std::size_t maxLines) {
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
        if (covered.contains(ti) || chosen.size() == maxLines) {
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

/**
 * @brief The inflection stems of a folded term behind `misc.search_inflection`: the term without its last one
 *        and two codepoints, each trim kept while at least {@link MIN_STEM_CODEPOINTS} remain. Empty unless
 *        the key is on and the term is letters only (no digits, separators or punctuation, in any script) of
 *        at least {@link MIN_STEM_TERM_CODEPOINTS} codepoints. A stem matches only as the beginning of a
 *        longer word, so «картотека» finds «картотеку» without loosening the exact spelling.
 */
AVector<AString> makeStems(const AString& foldedTerm, bool inflection) {
    AVector<AString> stems;
    if (!inflection) {
        return stems;
    }
    const auto total = entry_tools::codepointLength(foldedTerm);
    if (total < MIN_STEM_TERM_CODEPOINTS) {
        return stems;
    }
    bool alphabetic = true;
    for (AChar c : AUtf8View(foldedTerm.bytes())) {
        alphabetic = alphabetic && entry_tools::isLetterCodepoint(c.codepoint());
    }
    if (!alphabetic) {
        return stems;
    }
    for (std::size_t cut = 1; cut <= 2; ++cut) {
        if (total - cut >= MIN_STEM_CODEPOINTS) {
            stems << cpSlice(foldedTerm, 0, total - cut);
        }
    }
    return stems;
}

}   // namespace

TermVariants makeTermVariants(const AString& foldedTerm, bool inflection) {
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
    return TermVariants {
        .term = foldedTerm,
        .spellings = std::move(spellings),
        .stems = makeStems(foldedTerm, inflection),
        .alphabetic = alphabetic,
    };
}

bool containsVariant(AStringView folded, const TermVariants& term) {
    return findVariant(folded, term) != AString::NPOS;
}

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
    // the positions are deduplicated: an exact spelling and its stem matching at the same position count as
    // one occurrence
    for (const auto& stem : term.stems) {
        for (auto pos = folded.find(stem); pos != AString::NPOS; pos = folded.find(stem, pos + stem.size())) {
            if (validStemOccurrence(folded, pos, stem.size())) {
                positions << pos;
            }
        }
    }
    return int(positions.size());
}

AVector<TermVariants> queryTerms(AStringView query, bool inflection) {
    AVector<TermVariants> terms;
    const auto pushWord = [&](AString word) {
        if (entry_tools::codepointLength(word) < MIN_TERM_CODEPOINTS) {
            return;
        }
        if (std::any_of(terms.begin(), terms.end(), [&](const TermVariants& term) { return term.term == word; })) {
            return;
        }
        terms << makeTermVariants(std::move(word), inflection);
    };
    // the folded query is held: a view into the temporary would die before the loop reads it
    const auto folded = entry_tools::foldCase(query);
    AString word;
    for (AChar c : AUtf8View(folded.bytes())) {
        if (entry_tools::isWordCodepoint(c.codepoint())) {
            word += c;
        } else if (!word.empty()) {
            pushWord(std::move(word));
            word.clear();
        }
    }
    pushWord(std::move(word));
    return terms;
}

AVector<LinePiece> termLines(AStringView text, const AVector<TermVariants>& terms) {
    AVector<LinePiece> lines;
    if (terms.empty()) {
        return lines;
    }
    const auto foldedBody = entry_tools::foldCase(text);
    const auto textBytes = text.bytes();
    const auto foldedBytes = foldedBody.bytes();
    std::size_t lineStart = 0;
    for (;;) {
        const auto nl = textBytes.find('\n', lineStart);
        const auto lineLen = (nl == std::string_view::npos ? textBytes.size() : nl) - lineStart;
        LinePiece piece;
        piece.start = int(lineStart);
        piece.len = int(lineLen);
        for (std::size_t ti = 0; ti < terms.size(); ++ti) {
            if (findVariant(AStringView(foldedBytes.substr(lineStart, lineLen)), terms[ti]) != std::string_view::npos) {
                piece.terms << int(ti);
            }
        }
        if (piece.terms.size() > 0) {
            piece.text = AString(textBytes.substr(lineStart, lineLen)).trim(" \t");
            piece.distinct = int(piece.terms.size());
            lines.push_back(std::move(piece));
        }
        if (nl == std::string_view::npos) {
            break;
        }
        lineStart = nl + 1;
    }
    return lines;
}

AString hitPassage(
    const AVector<LinePiece>& lines,
    const AVector<AString>& matchedTerms,
    const AVector<TermVariants>& matchedVariants,
    const AMap<AString, int>& termDf,
    std::size_t maxLines,
    std::size_t maxCodepoints) {
    const auto chosen = selectPassageLines(lines, matchedTerms, termDf, maxLines);
    AString plain;
    bool firstLine = true;
    for (int li : chosen) {
        if (!firstLine) {
            plain += "\n";
        }
        firstLine = false;
        // each printed line shows a fragment per matched term still not visible (df over the searched notes
        // picks the order), at most three fragments per line
        plain += snippetFragments(lines[std::size_t(li)].text, lines[std::size_t(li)].terms, matchedTerms, termDf);
    }
    if (maxCodepoints > 0 && entry_tools::codepointLength(plain) > maxCodepoints) {
        // the budget cuts the plain passage before the bolding, so `**` never dangles; the cut can only
        // shorten the last line, the lines above stay whole
        plain = entry_tools::excerpt(plain, maxCodepoints);
    }
    AString out;
    bool firstBolded = true;
    for (const auto& line : plain.split('\n')) {
        if (!firstBolded) {
            out += "\n";
        }
        firstBolded = false;
        out += boldPassage(line, matchedVariants);
    }
    return out;
}

}   // namespace search_passage
