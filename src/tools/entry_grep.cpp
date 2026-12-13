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
// fix is their sources counting as links, not a special rule in the ranking. The snippet (the shown line) is the
// line with the most of the query's terms, so a two-word query shows the line that carries the rare word.
//

#include "entry_grep.h"

#include <algorithm>
#include <range/v3/view/take.hpp>

#include "entry_common.h"

namespace {
constexpr int DEFAULT_MAX_RESULTS = 20;
constexpr int MAX_RESULTS = 50;
constexpr std::size_t LINE_CODEPOINTS = 160;
constexpr std::size_t MIN_PATTERN_CODEPOINTS = 2;

enum class NoteKind {
    ENTRY,
    DIGEST,
    PAGE,
};

struct Hit {
    NoteKind kind;

    /**
     * @brief What the open tool takes: an entry id, a digest id or a page title. Also the tie-break key.
     */
    AString id;

    /**
     * @brief Pyramid level of a digest; 0 for the other kinds.
     */
    int level = 0;

    /**
     * @brief Inbound links: how many distinct notes link to this one (a digest is also linked by its sources).
     *        The primary ranking key, descending.
     */
    int links = 0;

    AString firstLine;
};

AString renderHit(int index, const Hit& hit) {
    switch (hit.kind) {
    case NoteKind::ENTRY:
        return "[{}] entry id={} links={} | {}\n"_format(index, hit.id, hit.links, hit.firstLine);
    case NoteKind::DIGEST:
        return "[{}] digest id={} level={} links={} | {}\n"_format(index, hit.id, hit.level, hit.links, hit.firstLine);
    case NoteKind::PAGE:
        return "[{}] page title={} links={} | {}\n"_format(index, hit.id, hit.links, hit.firstLine);
    }
    return {};
}

/**
 * @brief The earliest position of a term that matches, or npos when a required term is missing.
 * @details
 * The constraints of the modes combine: the pattern (when given) must match, every all_of term must match, at
 * least one any_of term must match.
 */
std::size_t matchPosition(AStringView foldedBody, AStringView foldedPattern, const AVector<AString>& foldedAllOf,
                          const AVector<AString>& foldedAnyOf) {
    std::size_t firstPos = AString::NPOS;
    if (!foldedPattern.empty()) {
        firstPos = foldedBody.find(foldedPattern);
        if (firstPos == AString::NPOS) {
            return AString::NPOS;
        }
    }
    for (const auto& term : foldedAllOf) {
        const auto pos = foldedBody.find(term);
        if (pos == AString::NPOS) {
            return AString::NPOS;
        }
    }
    bool anyMatched = false;
    for (const auto& term : foldedAnyOf) {
        if (foldedBody.contains(term)) {
            anyMatched = true;
            break;
        }
    }
    if (!foldedAnyOf.empty() && !anyMatched) {
        return AString::NPOS;
    }
    return 0;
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
                       "containing an exact word, name or phrase, case-insensitive (Latin and Cyrillic). Returns "
                       "the number of matching notes and, for each hit, its kind, id, how many notes link to it "
                       "and the first matching line; open an entry with #entry_read, a digest with #digest_read, "
                       "a page with #page_read. Use it when you need an exact match (a nickname, a place, a "
                       "quote); for recalling by meaning use #entry_search. To require several words pass them "
                       "in all_of: only notes containing every one of them match. any_of is the other direction "
                       "(\"any of these words\") - a good first probe when you only vaguely remember the topic. "
                       "Hits are ranked like a search engine ranks pages: the more notes link to a note (a "
                       "digest is also linked by the facts it summarises), the higher it stands; ties go newest "
                       "first.",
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

            AVector<Hit> hits;
            const auto search = [&](NoteKind kind, AString id, int level, int links, AStringView text) {
                // a digest or a page is searched as its title plus its body - what the open tool shows
                const auto foldedBody = entry_tools::foldCase(text);
                if (matchPosition(foldedBody, foldedPattern, foldedAllOf, foldedAnyOf) == AString::NPOS) {
                    return;
                }
                hits.push_back({
                  .kind = kind,
                  .id = std::move(id),
                  .level = level,
                  .links = links,
                  .firstLine = entry_tools::excerpt(bestMatchingLine(text, foldedTerms), LINE_CODEPOINTS),
                });
            };

            for (const auto& entry : diary.list()) {
                search(NoteKind::ENTRY,
                       entry.id,
                       0,
                       entry_tools::inboundLinkCount(linkCounts, { entry.fileStemOrId(), entry.id }),
                       entry.freeformBody);
            }
            for (const auto& digest : diary.digests().list()) {
                search(NoteKind::DIGEST,
                       digest.id,
                       digest.level,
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
                       0,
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
                // tie: newest first. Entry ids grow with time (unix seconds today), so the larger id is the
                // newer note; digests and pages carry no clock in their ids, the same comparison just keeps
                // the order deterministic. No level rule for digests: the count alone decides.
                return a.id > b.id;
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
            int index = 1;
            for (const auto& hit : hits | ranges::view::take(maxResults)) {
                out += renderHit(index++, hit);
            }

            // the footer: the tool that opens each kind among the matched notes
            const bool hasPages = std::any_of(hits.begin(), hits.end(), [](const Hit& hit) {
                return hit.kind == NoteKind::PAGE;
            });
            const bool hasDigests = std::any_of(hits.begin(), hits.end(), [](const Hit& hit) {
                return hit.kind == NoteKind::DIGEST;
            });
            const bool hasEntries = std::any_of(hits.begin(), hits.end(), [](const Hit& hit) {
                return hit.kind == NoteKind::ENTRY;
            });
            AStringVector footer;
            if (hasPages) {
                footer << "pages with #page_read";
            }
            if (hasDigests) {
                footer << "digests with #digest_read";
            }
            if (hasEntries) {
                footer << "entries with #entry_read";
            }
            out += "open {}"_format(footer.join(", "));
            out += "</diary_grep>";
            co_return out;
        },
    };
}
