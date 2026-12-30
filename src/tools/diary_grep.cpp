//
// diary_grep: case-insensitive substring search over every note of the vault - diary entries (long-term memory),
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
// newest first. The co-occurrence part is capped per note by misc.grep_colines_cap (0 counts every such line):
// relevance over the volume of mentions. A hit is a link and the passage that answers the query: the heading
// `## [[name]]` (the same name
// the open tool takes), then the note's line that holds the most of the query's terms - a window around every
// term still not visible, at most three fragments per line, the words of the query in bold where the match
// begins at a word boundary (an alphabetic term also as a prefix of a longer word, a term with a digit only as
// a whole word), links bolded whole, a line bold as a whole left as is. links= and the kind labels stay out of model's
// sight; the ranking alone uses them. The passage machinery itself (term spellings, windows, bolding) is
// search_passage, shared with #diary_search, whose cards are hits of the same shape.
//
// Alex2772 (19 Dec 2026):
// titles_by_day=true returns a dated index instead of the cards: every matching diary entry as one line with
// its full openable name, grouped by day, oldest first, at most TIMELINE_MAX_ENTRIES of them. Measured on the
// real vault: a "full chronology with dates" question over 288 entries of 28 days was answered from at most 50
// hit cards and covered 13-15 of the 28 days; the index is produced by code alone, no model call, so a
// chronology question has a mechanical way to see every day at once. Pages and digests have no single day and
// stay out of it; misc.grep_truncation_hint can point the model at the mode when the card list is truncated.
//

#include "diary_grep.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <numeric>
#include <range/v3/view/take.hpp>

#include "PageLifecycle.h"
#include "config.h"
#include "entry_common.h"
#include "diary_date_range.h"
#include "diary_search_excerpt.h"
#include "page_common.h"
#include "search_passage.h"
#include "util/context_dedup.h"

namespace {
constexpr int DEFAULT_MAX_RESULTS = 5;
constexpr int MAX_RESULTS = 50;

// the dated index lists at most this many entries; a longer one gets a "… K more entries not listed" line
constexpr std::size_t TIMELINE_MAX_ENTRIES = 300;

enum class NoteKind {
    ENTRY,
    DIGEST,
    PAGE,
};

/**
 * @brief The UTC day "YYYY-MM-DD" of a unix timestamp - the clock the diary itself runs on (entry ids and note
 *        name stamps are unix seconds, UTC).
 */
AString timelineDay(std::int64_t unixSeconds) {
    const std::chrono::sys_days day { std::chrono::floor<std::chrono::days>(std::chrono::seconds { unixSeconds }) };
    const std::chrono::year_month_day date { day };
    return "{:02}-{:02}-{:02}"_format(int(date.year()), unsigned(date.month()), unsigned(date.day()));
}

/**
 * @brief Chronological order of the dated index: by day, within a day by name - note names start with the
 *        timestamp, so lexicographic order is chronological.
 */
bool timelineOlderFirst(const entry_tools::TimelineEntry& a, const entry_tools::TimelineEntry& b) {
    if (a.day != b.day) {
        return a.day < b.day;
    }
    return a.name < b.name;
}
}   // namespace

OpenAITools::Tool tools::diaryGrep(Diary& diary) {
    return {
        .name = "diary_grep",
        .description = "Finds any of YOUR notes - diary entries (long-term memory), memory digests and pages - "
                       "containing an exact word, name or phrase, case-insensitive (Latin and Cyrillic). Each hit "
                       "is a link and the passage that answers the query: the heading `## [[name]]` and the note's "
                       "line with the words of the query in bold - open the name with #diary_read. A page the query "
                       "names by its exact title or alias comes first, even when its text matches none of the "
                       "terms. Use it when you need an exact match (a nickname, a place, a quote); for recalling "
                       "by meaning use #diary_search. To require several words pass them in all_of: only notes "
                       "containing every one of them match. any_of is the other direction (\"any of these words\") "
                       "- a good first probe when you only vaguely remember the topic. Hits are ranked by "
                       "relevance to the query - how strongly the words occur, the note's length taken into "
                       "account, lines that carry all the words counting extra, a word in the note's own name "
                       "lifting it - and only a small bonus for inbound links (a digest is also linked by the "
                       "facts it summarises); ties go newest first. Pass titles_by_day=true for a dated index "
                       "instead of cards: every matching diary entry as one line with its date and time, grouped "
                       "by day, oldest first (up to 300 entries) - for a chronology, a history, or a 'when "
                       "did…' question. Use include_content=false to list names only and newest_first=true to list the newest "
                       "matching diary entries first (without pages or digests). Use from_date/to_date to limit matches to entries "
                       "recorded within an inclusive UTC date range. Asking for a note that is already in the context returns a one-line "
                       "reference instead of the content.",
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
                        {"max_results", {.type = "integer", .description = "Max hits to list. Start with 3-5, increase if needed. Default {}, capped at {}. Pass null for default."_format(DEFAULT_MAX_RESULTS, MAX_RESULTS), .nullable = true}},
                        {"titles_by_day", {.type = "boolean", .description = "True returns a dated index instead of hit cards: every matching diary entry as one line with its date and time, grouped by day, oldest first (up to {} entries). Pages and digests have no single day and are left out; max_results is ignored in this mode. Pass null or false for the usual cards."_format(TIMELINE_MAX_ENTRIES), .nullable = true}},
                        {"include_content", {.type = "boolean", .description = "Include excerpts; false lists only the matching note names. Null defaults to true.", .nullable = true}},
                        {"newest_first", {.type = "boolean", .description = "List dated matching diary entries newest first. Null defaults to false. Ignored in titles_by_day mode.", .nullable = true}},
                        {"from_date", {.type = "string", .description = "Earliest recording date, inclusive, YYYY-MM-DD UTC. Null for no lower bound.", .nullable = true}},
                        {"to_date", {.type = "string", .description = "Latest recording date, inclusive, YYYY-MM-DD UTC. Null for no upper bound.", .nullable = true}},
                    },
                .required = {"pattern", "all_of", "any_of", "max_results", "titles_by_day", "include_content", "newest_first", "from_date", "to_date"},
            },
        .dedupWhenRepeated = true,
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
            const bool titlesByDay = ctx.args["titles_by_day"].asBoolOpt().valueOr(false);
            const bool includeContent = ctx.args["include_content"].asBoolOpt().valueOr(true);
            const bool newestFirst = !titlesByDay && ctx.args["newest_first"].asBoolOpt().valueOr(false);
            const auto dates = entry_tools::parseDiaryDateRange(ctx.args);

            if (pattern.empty() && allOf.empty() && anyOf.empty()) {
                co_return "Pass either a single pattern or all_of / any_of terms.";
            }
            if (!pattern.empty() && entry_tools::codepointLength(pattern) < search_passage::MIN_TERM_CODEPOINTS) {
                co_return "Pattern is too short: pass at least {} characters so the search stays meaningful."_format(
                    search_passage::MIN_TERM_CODEPOINTS);
            }
            for (const auto& term : allOf) {
                if (entry_tools::codepointLength(term) < search_passage::MIN_TERM_CODEPOINTS) {
                    co_return "all_of term \"{}\" is too short: pass at least {} characters so the search stays meaningful."_format(term, search_passage::MIN_TERM_CODEPOINTS);
                }
            }
            for (const auto& term : anyOf) {
                if (entry_tools::codepointLength(term) < search_passage::MIN_TERM_CODEPOINTS) {
                    co_return "any_of term \"{}\" is too short: pass at least {} characters so the search stays meaningful."_format(term, search_passage::MIN_TERM_CODEPOINTS);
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
            // separator or nothing): presence, the snippets, tf and the bolding all work per spelling.
            // misc.search_inflection adds the inflection stems, the beginning of a longer word only
            AVector<search_passage::TermVariants> queryVariants;
            for (const auto& term : foldedTerms) {
                queryVariants << search_passage::makeTermVariants(term, config().searchInflection);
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
                AVector<search_passage::LinePiece> lines;

                AVector<AString> matchedTerms;
                AVector<search_passage::TermVariants> matchedVariants;
                AVector<int> tf;
                AVector<int> nameHit;
                int coLines = 0;
                int len = 0;
                double score = 0;

                /**
                 * @brief The note's own unix date - page_lifecycle::entryDateUnix: the name's timestamp prefix,
                 *        else the id as unix seconds. Nullopt for digests and pages, which carry no day, and
                 *        for an entry neither its name nor its id dates.
                 */
                AOptional<std::int64_t> dateUnix;

                /**
                 * @brief Canonical names the note answers to (its own name, the id, an alias, the file name) -
                 *        the keys of context_dedup::openedNotes. Filled only when misc.tools_dedup is on.
                 */
                AVector<AString> dedupKeys;
            };

            AVector<Candidate> candidates;
            const auto search = [&](NoteKind kind, AString name, AStringView nameText, int links, AStringView text,
                                    AOptional<std::int64_t> dateUnix = {}, AVector<AString> altNames = {}) {
                if (!dates.contains(dateUnix)) {
                    return;
                }
                // a digest or a page is searched as its title plus its body - what the open tool shows
                const auto foldedBody = entry_tools::foldCase(text);
                notesSearched += 1;

                // one pass over the query's terms: presence decides candidacy and fills df
                AVector<AString> matchedTerms;
                AVector<search_passage::TermVariants> matchedVariants;
                for (const auto& term : queryVariants) {
                    if (term.term.empty()) {
                        continue;
                    }
                    if (search_passage::containsVariant(foldedBody, term)) {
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
                const auto titlePart = entry_tools::titlePartOfName(name);
                const bool entryTitled = kind == NoteKind::ENTRY && !titlePart.empty();
                const auto foldedTitle = entry_tools::foldCase(
                    entryTitled ? titlePart : entry_tools::stripTitleMarkup(AStringView(foldedBody).substr(0, foldedBody.find('\n'))));

                Candidate candidate;
                candidate.kind = kind;
                candidate.name = std::move(name);
                candidate.links = links;
                candidate.len = int(foldedBody.size());
                candidate.matchedTerms = std::move(matchedTerms);
                candidate.matchedVariants = std::move(matchedVariants);

                // the snippet's line pieces in one pass over the candidate's lines; coLines is the number of
                // lines that carry every matched term of the query - a line carries all of them exactly when it
                // carries as many terms as the query matched
                const auto foldedNameText = entry_tools::foldCase(nameText);
                candidate.lines = search_passage::termLines(text, candidate.matchedVariants);
                for (auto& piece : candidate.lines) {
                    if (piece.terms.size() == candidate.matchedVariants.size()) {
                        ++candidate.coLines;
                    }
                    piece.titleLine =
                        (entryTitled && piece.start == 0) ||
                        (kind != NoteKind::ENTRY && entry_tools::foldCase(entry_tools::stripTitleMarkup(piece.text)) == foldedTitle);
                }

                for (const auto& term : candidate.matchedVariants) {
                    candidate.tf << search_passage::countVariantOccurrences(foldedBody, term);
                    candidate.nameHit << (search_passage::containsVariant(foldedNameText, term) ? 1 : 0);
                }
                candidate.dateUnix = std::move(dateUnix);
                if (config().toolsDedup) {
                    // the reader calls name notes by id, alias or file name as well: every spelling the opened
                    // note may be registered under gets a key
                    const auto pushKey = [&](AStringView spelling) {
                        if (spelling.empty()) {
                            return;
                        }
                        const auto key = context_dedup::noteNameKey(spelling);
                        if (!candidate.dedupKeys.contains(key)) {
                            candidate.dedupKeys << key;
                        }
                    };
                    pushKey(name);
                    for (const auto& alt : altNames) {
                        pushKey(alt);
                    }
                }
                candidates.push_back(std::move(candidate));
            };

            for (const auto& entry : diary.list()) {
                search(NoteKind::ENTRY,
                       entry.fileStemOrId(),
                       entry.fileStemOrId(),
                       entry_tools::inboundLinkCount(linkCounts, { entry.fileStemOrId(), entry.id }),
                       diary.entryTextForSearch(entry),
                       page_lifecycle::entryDateUnix(entry),
                       { entry.id });
            }
            for (const auto& digest : diary.digests().list()) {
                search(NoteKind::DIGEST,
                       digest.fileName,
                       digest.fileName,
                       entry_tools::inboundLinkCount(linkCounts, { digest.id, digest.fileName }),
                       diary.digestTitleForModel(digest) + "\n" + diary.digestTextForModel(digest),
                       {},
                       { digest.id });
            }
            for (const auto& page : diary.pages().list()) {
                AVector<AStringView> names;
                names << page.title;
                names << page.aliases;
                names << page.fileName;
                AVector<AString> altNames;
                altNames << page.aliases;
                altNames << page.fileName;
                search(NoteKind::PAGE,
                       page.title,
                       page.title + " " + AStringVector(page.aliases).join(" "),
                       entry_tools::inboundLinkCount(linkCounts, names),
                       page.title + "\n" + diary.pages().noteForModel(page),
                       {},
                       std::move(altNames));
            }

            // Alex2772 (13 Dec 2026): relevance over authority, measured on the real vault - the holders of facts
            // are raw entries with 0-3 links, and every weight put on links pushed the big pages and digests that
            // merely mention the words above them. idf·sat (BM25's saturation and length normalisation), lines
            // that carry all the words at weight 1, the note's own name at weight 2, links at 0.1·ln(1 + links).
            constexpr double BM25_K = 1.2;
            constexpr double BM25_B = 0.75;
            // Alex2772 (18 Dec 2026): relevance over the volume of mentions. With the cap at 0 every line
            // carrying all the query's words counts, so a digest that mentions a name on fifty lines always
            // outranks the entry that states a fact once; a positive cap saturates the co-occurrence bonus
            // the way BM25 saturates the term frequency. A negative value is treated as zero (no cap).
            const int coLinesCap = std::max(config().grepColinesCap, 0);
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
                const double coLines = coLinesCap > 0 ? std::min(candidate.coLines, coLinesCap) : candidate.coLines;
                score += 1.0 * idfMass * coLines;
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
            if (termTotal == 1 && !dates.active()) {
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
                            const auto noteLines = diary.pages().noteForModel(page).split('\n');
                            for (const auto& line : noteLines) {
                                if (entry_tools::foldCase(entry_tools::stripTitleMarkup(line)) == foldedPageTitle) {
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
                co_return "No notes contain{}. If you recall by meaning rather than by exact text, try #diary_search."_format(query);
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
                    nav.lines.push_back(search_passage::LinePiece { .text = std::move(navLine) });
                    candidates.insert(candidates.begin(), std::move(nav));
                }
            }

            if (newestFirst) {
                candidates.erase(std::remove_if(candidates.begin(), candidates.end(), [](const Candidate& candidate) {
                    return candidate.kind != NoteKind::ENTRY || !candidate.dateUnix;
                }), candidates.end());
                std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
                    return *a.dateUnix > *b.dateUnix;
                });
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

            // the dated index: only diary entries, oldest first, grouped by day - a mechanical chronology the
            // cards cannot give. max_results is ignored here; the cap is TIMELINE_MAX_ENTRIES.
            if (titlesByDay) {
                AVector<entry_tools::TimelineEntry> timeline;
                for (const auto& candidate : candidates) {
                    if (candidate.kind != NoteKind::ENTRY || !candidate.dateUnix) {
                        continue;
                    }
                    timeline << entry_tools::TimelineEntry { .day = timelineDay(*candidate.dateUnix),
                                                             .name = candidate.name };
                }
                std::sort(timeline.begin(), timeline.end(), timelineOlderFirst);
                // notes_matched and shown count the same population (the entries the index lists)
                const auto shown = std::min(timeline.size(), TIMELINE_MAX_ENTRIES);
                out += " notes_matched=\"{}\" shown=\"{}\" titles_by_day=\"true\">\n"_format(timeline.size(), shown);
                out += entry_tools::renderTitlesByDay(timeline, TIMELINE_MAX_ENTRIES);
                out += "</diary_grep>";
                co_return out;
            }

            // misc.tools_dedup rule 3: a hit whose note an earlier read already put into the context is a
            // heading plus one reference line - no passage, no attribute lines.
            // Alex2772 (19 Dec 2026): the dated index above is deliberately left as it is - a chronology is
            // one line per note anyway, there is nothing to save.
            const auto openedNotes =
                config().toolsDedup ? context_dedup::openedNotes(ctx.temporaryContext) : AMap<AString, AString> {};
            const auto skimmed = config().toolsDedup && includeContent ? entry_tools::skimmedExcerpts(ctx.temporaryContext) : entry_tools::SkimmedExcerpts {};
            const auto isOpened = [&](const Candidate& hit) {
                return context_dedup::anyNameOpened(openedNotes, hit.dedupKeys) ||
                       (config().toolsDedup && hit.kind == NoteKind::PAGE &&
                        context_dedup::pageShown(ctx.temporaryContext, hit.name));
            };

            // the navigational page counts as matched the same way it counts in shown: the two numbers are the
            // same population
            const auto matchedCount = candidates.size();
            const auto shownCount = std::min<std::size_t>(candidates.size(), static_cast<std::size_t>(maxResults));
            out += " notes_matched=\"{}\" shown=\"{}\">\n"_format(matchedCount, shownCount);
            for (const auto& hit : candidates | ranges::view::take(maxResults)) {
                if (isOpened(hit)) {
                    out += "## [[{}]]\n(already in the context above)\n\n"_format(hit.name);
                    continue;
                }
                auto passage = includeContent ? search_passage::hitPassage(hit.lines, hit.matchedTerms, hit.matchedVariants, termDf) : AString {};
                if (includeContent && hit.kind == NoteKind::ENTRY) {
                    if (const auto* entry = diary.entryByNoteName(hit.name)) {
                        passage = diary.entryClarification(*entry) + passage;
                    }
                }
                if (entry_tools::alreadySkimmed(skimmed, hit.name, passage)) {
                    out += "## [[{}]]\n(matching excerpt already in the context above)\n\n"_format(hit.name);
                    continue;
                }
                out += "## [[{}]]\n\n"_format(hit.name);
                if (includeContent) {
                    out += passage + "\n\n";
                }
            }

            // the footer: one line, the same name that stands in the brackets; the closing tag on its own line,
            // the way #diary_read ends its result
            out += "open the name in [[]] with #diary_read\n";
            // misc.grep_truncation_hint: point at the dated index when the cards cover part of the matches.
            // Inert by default: with the flag off (or nothing truncated) the output ends with the footer only.
            if (config().grepTruncationHint && shownCount < matchedCount) {
                out += "{} of {} matching notes shown. titles_by_day=true lists every matching entry as a dated "
                       "index, one line each.\n"_format(shownCount, matchedCount);
            }
            out += "</diary_grep>";
            co_return out;
        },
    };
}
