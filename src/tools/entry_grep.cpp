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
// gets a hit list of pages, digests and entries ranked by inbound links - the more links, the higher a note
// stands - and opens a hit with the tool its kind names (the footer). Where the digests are poorly linked to, the
// fix is their sources counting as links, not a special rule in the ranking. A hit is a link and the passage that
// answers the query: the heading `## [[name]]` (the same name the open tool takes), then the note's line that
// holds the most of the query's terms - cut to a window around the rarest term, the words of the query in bold,
// links bolded whole. links= and the kind labels stay out of the model's sight; the ranking alone uses them.
//

#include "entry_grep.h"

#include <algorithm>
#include <limits>
#include <range/v3/view/take.hpp>

#include "entry_common.h"

namespace {
constexpr int DEFAULT_MAX_RESULTS = 20;
constexpr int MAX_RESULTS = 50;
constexpr std::size_t SNIPPET_WINDOW = 240;
constexpr std::size_t SNIPPET_AROUND = 120;
constexpr std::size_t SNIPPET_SENTENCE_SLACK = 40;
constexpr std::size_t MIN_PATTERN_CODEPOINTS = 2;

enum class NoteKind {
    ENTRY,
    DIGEST,
    PAGE,
};

struct Hit {
    NoteKind kind;

    /**
     * @brief The note name exactly what the open tool takes, so the model opens the link it sees: a page - its
     *        title, a digest - its full note name, an entry - its file name without .md. Also the tie-break key.
     */
    AString name;

    /**
     * @brief Inbound links: how many distinct notes link to this one (a digest is also linked by its sources).
     *        The primary ranking key, descending. Not shown to the model.
     */
    int links = 0;

    /**
     * @brief The line that holds the most of the query's terms (the snippet's source), original spelling, uncut.
     */
    AString line;

    /**
     * @brief The query's folded terms that occur in this note: what the passage bolds.
     */
    AVector<AString> terms;
};

AString cpSlice(AStringView text, std::size_t cpStart, std::size_t cpCount) {
    return AString(AUtf8View(text.bytes()).substr(cpStart, cpCount).bytes());
}

bool isSentencePunctuation(AStringView cp) { return cp == "." || cp == "!" || cp == "?"; }

/**
 * @brief Cuts a long line to a window of about {@link SNIPPET_WINDOW} codepoints around the first occurrence of
 *        the rarest term of the query, preferably at sentence bounds, `…` where something was cut away.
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
    // sentence bounds: start after a sentence end near the left edge, end at a sentence end near the right one
    for (std::size_t i = cpStart; i < std::min(rareCp, cpStart + SNIPPET_SENTENCE_SLACK); ++i) {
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
 * @brief Wraps every occurrence of every term in a plain (link-free) text: `**term**` in the spelling the text
 *        uses; at one position the longest term wins.
 */
AString boldPlain(AStringView text, const AVector<AString>& terms) {
    AString result;
    std::size_t start = 0;
    const auto bytes = text.bytes();
    for (;;) {
        const auto folded = entry_tools::foldCase(AStringView(bytes.substr(start)));
        std::size_t bestPos = AString::NPOS;
        std::size_t bestLen = 0;
        for (const auto& term : terms) {
            if (term.empty()) {
                continue;
            }
            const auto pos = folded.find(term);
            if (pos == AString::NPOS || pos > bestPos) {
                continue;
            }
            if (pos < bestPos || term.size() > bestLen) {
                bestPos = pos;
                bestLen = term.size();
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
 *        `**[[target]]**`; a term inside the visible alias of `[[target|alias]]` bolds the alias only
 *        `[[target|**alias**]]`.
 */
AString boldLink(AStringView inner, const AVector<AString>& terms) {
    const auto bar = inner.find('|');
    if (bar == std::string_view::npos) {
        const auto foldedTarget = entry_tools::foldCase(inner);
        for (const auto& term : terms) {
            if (!term.empty() && foldedTarget.contains(term)) {
                return "**[[" + AString(inner) + "]]**";
            }
        }
        return "[[" + AString(inner) + "]]";
    }
    const auto alias = inner.substr(bar + 1);
    const auto foldedAlias = entry_tools::foldCase(alias);
    for (const auto& term : terms) {
        if (!term.empty() && foldedAlias.contains(term)) {
            return "[[" + AString(inner.substr(0, bar)) + "|**" + AString(alias) + "**]]";
        }
    }
    return "[[" + AString(inner) + "]]";
}

/**
 * @brief Bolds the query's terms in the passage: plain text occurrence by occurrence, `[[…]]` segments by the
 *        link rules. The heading is never bolded - it never goes through here.
 */
AString boldPassage(AStringView passage, const AVector<AString>& terms) {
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

/**
 * @brief True when the note satisfies the query: the pattern (when given) must match, every all_of term must
 *        match, at least one any_of term must match.
 */
bool noteMatches(AStringView foldedBody, AStringView foldedPattern, const AVector<AString>& foldedAllOf,
                 const AVector<AString>& foldedAnyOf) {
    if (!foldedPattern.empty() && !foldedBody.contains(foldedPattern)) {
        return false;
    }
    for (const auto& term : foldedAllOf) {
        if (!foldedBody.contains(term)) {
            return false;
        }
    }
    for (const auto& term : foldedAnyOf) {
        if (foldedBody.contains(term)) {
            return true;
        }
    }
    return foldedAnyOf.empty();
}

// Alex2772 (13 Dec 2026): the shown line is the reason the note matched. The line of the earliest term position
// usually quotes the common term of a two-term query and hides the rare one the query was about - measured on the
// owner's two-word probe: 13 of 20 shown lines named the common word only. So the snippet is the first line that
// contains the most of the query's terms; on a tie the earliest such line.
/**
 * @brief The first line of `body` that contains the most of the query's folded terms; the earliest such line on a
 *        tie.
 */
AString bestMatchingLine(AStringView body, const AVector<AString>& foldedTerms) {
    int best = 0;
    AString bestLine;
    for (const auto& line : AString(body).split('\n')) {
        const auto folded = entry_tools::foldCase(line);
        int count = 0;
        for (const auto& term : foldedTerms) {
            if (!term.empty() && folded.contains(term)) {
                ++count;
                if (count == foldedTerms.size()) {
                    break;   // the whole query on one line: no line can do better
                }
            }
        }
        if (count > best) {
            best = count;
            bestLine = AString(line).trim(" \t");
        }
    }
    return bestLine;
}
}   // namespace

OpenAITools::Tool tools::entryGrep(Diary& diary) {
    return {
        .name = "entry_grep",
        .description = "Finds any of YOUR notes - diary entries (long-term memory), memory digests and pages - "
                       "containing an exact word, name or phrase, case-insensitive (Latin and Cyrillic). Each hit "
                       "is a link and the passage that answers the query: the heading `## [[name]]` and the note's "
                       "line with the words of the query in bold - open the name with #entry_read (an entry), "
                       "#digest_read (the name starts with digest-L) or #page_read (a page). Use it when you need "
                       "an exact match (a nickname, a place, a quote); for recalling by meaning use #entry_search. "
                       "To require several words pass them in all_of: only notes containing every one of them "
                       "match. any_of is the other direction (\"any of these words\") - a good first probe when "
                       "you only vaguely remember the topic. Hits are ranked like a search engine ranks pages: "
                       "the more notes link to a note (a digest is also linked by the facts it summarises), the "
                       "higher it stands; ties go newest first.",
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

            // the search-engine ranking: the index counts, per folded link target, how many distinct notes link
            // with it; a note's inbound count is the sum over its own names (see entry_tools::inboundLinkCount)
            const auto& linkCounts = diary.noteLinkCounts();

            // rarity of a query term: how few of the matched notes contain it. The snippet window centres on the
            // first occurrence of the rarest term - the words the query is about, not the common ones.
            AMap<AString, int> termNoteCounts;

            AVector<Hit> hits;
            const auto search = [&](NoteKind kind, AString name, int links, AStringView text) {
                // a digest or a page is searched as its title plus its body - what the open tool shows
                const auto foldedBody = entry_tools::foldCase(text);
                if (!noteMatches(foldedBody, foldedPattern, foldedAllOf, foldedAnyOf)) {
                    return;
                }
                AVector<AString> present;
                for (const auto& term : foldedTerms) {
                    if (!term.empty() && foldedBody.contains(term)) {
                        present << term;
                        ++termNoteCounts[term];
                    }
                }
                hits.push_back({
                  .kind = kind,
                  .name = std::move(name),
                  .links = links,
                  .line = bestMatchingLine(text, foldedTerms),
                  .terms = std::move(present),
                });
            };

            for (const auto& entry : diary.list()) {
                search(NoteKind::ENTRY,
                       entry.fileStemOrId(),
                       entry_tools::inboundLinkCount(linkCounts, { entry.fileStemOrId(), entry.id }),
                       entry.freeformBody);
            }
            for (const auto& digest : diary.digests().list()) {
                search(NoteKind::DIGEST,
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
                       entry_tools::inboundLinkCount(linkCounts, names),
                       page.title + "\n" + page.note);
            }

            if (hits.empty()) {
                AStringVector needles;
                if (!pattern.empty()) {
                    needles << pattern;
                }
                needles << allOf;
                needles << anyOf;
                co_return "No notes contain \"{}\". If you recall by meaning rather than by exact text, try #entry_search."_format(needles.join(", "));
            }

            std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
                if (a.links != b.links) {
                    return a.links > b.links;
                }
                // tie: newest first. Entry note names start with a timestamp (unix seconds), so the larger name
                // is the newer note; digests and pages carry no clock in their names, the same comparison just
                // keeps the order deterministic. No level rule for digests: the count alone decides.
                return a.name > b.name;
            });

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
            out += " notes_matched=\"{}\" shown=\"{}\">\n"_format(hits.size(), std::min<std::size_t>(hits.size(), static_cast<std::size_t>(maxResults)));
            for (const auto& hit : hits | ranges::view::take(maxResults)) {
                // the rarest term of the query among the ones this note carries: the window centres on it
                const AString* rarest = nullptr;
                int rarestCount = std::numeric_limits<int>::max();
                for (const auto& term : hit.terms) {
                    const auto it = termNoteCounts.find(term);
                    const int count = it == termNoteCounts.end() ? std::numeric_limits<int>::max() : it->second;
                    if (count < rarestCount) {
                        rarestCount = count;
                        rarest = &term;
                    }
                }
                out += "## [[{}]]\n\n"_format(hit.name);
                out += boldPassage(snippetWindow(hit.line, rarest == nullptr ? AString {} : *rarest), hit.terms);
                out += "\n\n";
            }

            // the footer: one line, the same name that stands in the brackets
            out += "open the name in [[]] with #page_read (a page), #digest_read (the name starts with digest-L) "
                   "or #entry_read (the name starts with a date)";
            out += "</diary_grep>";
            co_return out;
        },
    };
}
