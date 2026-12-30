// Semantic diary search. The result limit includes pages, digests and entry cards.

#include "diary_search.h"

#include <algorithm>

#include <range/v3/range/conversion.hpp>
#include <range/v3/view/take.hpp>

#include "AUI/Common/AMap.h"
#include "AUI/Common/ASet.h"
#include "config.h"
#include "PageLifecycle.h"
#include "digest_common.h"
#include "entry_common.h"
#include "diary_date_range.h"
#include "diary_search_excerpt.h"
#include "page_common.h"
#include "search_passage.h"
#include "util/context_dedup.h"

namespace {
constexpr int DEFAULT_MAX_RESULTS = 5;
constexpr int MAX_RESULTS = 30;
constexpr std::size_t MAX_PAGES_SHOWN = 2;
constexpr std::size_t MAX_DIGESTS_SHOWN = 1;

constexpr std::size_t CARD_PASSAGE_LINES = 3;
constexpr std::size_t CARD_PASSAGE_CODEPOINTS = 400;
constexpr std::size_t SEARCH_POOL_SIZE = 60;

constexpr auto LOG_TAG = "diary_search";

/**
 * @brief A digest that adds something to the cards, with its classified sources for the card line.
 */
struct ShownDigest {
    const Digests::Digest* digest;
    AVector<Digests::Source> sources;
};

/**
 * @brief The digest lines of the search: the digests closest to the query, skipping those that add nothing.
 * @details
 * A digest is skipped when every source is already among the returned entry cards (the model holds
 * its content anyway) or when it is below the same relatedness bar the entries themselves were held
 * to. An empty string means there is nothing to show. The query embedding comes from the caller: it
 * is the very vector the entry cards were ranked by, so the query is embedded once per search.
 */
AFuture<AVector<AString>> relatedDigests(
    Diary& diary,
    const std::valarray<double>& queryEmbedding,
    const AVector<Diary::EntryExAndRelatedness>& found,
    bool includeContent,
    std::size_t limit) {
    if (limit == 0) {
        co_return AVector<AString> {};
    }
    const auto close = co_await diary.digests().related(diary, queryEmbedding, limit);
    // the sources are classified against the same listing `related` has just ranked (the cache serves it)
    const auto allDigests = diary.digests().list();

    ASet<AString> cardIds;
    for (const auto& hit : found) {
        cardIds << hit.entry->id;
    }
    AVector<ShownDigest> shown;
    for (const auto& hit : close) {
        // a digest is ranked by the embedding alone, so the bar is the one of the mandatory injection, not
        // diary_min_relatedness: that one belongs to the keyword-boosted scale of the entry cards, and on the
        // pure scale the digest about the very person asked for scores 0.70-0.78
        if (hit.relatedness < config().diaryInjectionMinRelatedness) {
            continue;
        }
        // one classification path (Digests::classifySources): entity links (which name pages) are not sources and
        // do not block; the digest is covered when every source names an entry already among the returned cards.
        // A digest source or a missing source resolves to no card, so a pyramid node above level 1 is never
        // covered by the cards below it
        auto sources = Digests::classifySources(diary, allDigests, hit.digest);
        const bool covered = [&] {
            bool any = false;
            for (const auto& source : sources) {
                if (source.kind != Digests::Source::Kind::ENTRY || !cardIds.contains(source.id)) {
                    return false;
                }
                any = true;
            }
            return any;
        }();
        if (covered) {
            continue;
        }
        shown << ShownDigest { .digest = &hit.digest, .sources = std::move(sources) };
    }
    AVector<AString> out;
    int index = 1;
    for (const auto& shownDigest : shown) {
        out << digest_tools::renderDigestLine(diary, index++, *shownDigest.digest, shownDigest.sources, includeContent) +
                   " (open with #diary_read)\n";
    }
    co_return out;
}

/**
 * @brief The passage of one card: the place of the entry that matches the query's words, in the shape of an
 *        #diary_grep hit - the line or window carrying the most of the words, the words in bold at their
 *        boundaries, at most `maxLines` lines within `maxCodepoints` codepoints. An entry none of the words
 *        occurs in (a purely semantic hit) falls back to the beginning of the entry.
 */
AString cardPassage(
    const Diary& diary,
    const Diary::EntryEx& entry,
    const AVector<search_passage::TermVariants>& terms,
    const AMap<AString, int>& termDf,
    std::size_t maxLines,
    std::size_t maxCodepoints) {
    const auto clarification = diary.entryClarification(entry);
    const auto reserved = entry_tools::codepointLength(clarification);
    if (reserved >= maxCodepoints) {
        return entry_tools::excerpt("Later clarification available. Open this entry with #diary_read.", maxCodepoints);
    }
    maxCodepoints -= reserved;
    const auto body = diary.entryTextForSearch(entry);
    const auto foldedBody = entry_tools::foldCase(body);
    AVector<search_passage::TermVariants> matchedVariants;
    for (const auto& term : terms) {
        if (search_passage::containsVariant(foldedBody, term)) {
            matchedVariants << term;
        }
    }
    if (matchedVariants.empty()) {
        return clarification + entry_tools::excerpt(entry_tools::singleLine(body), maxCodepoints);
    }
    AVector<AString> matchedTerms;
    for (const auto& term : matchedVariants) {
        matchedTerms << term.term;
    }
    auto lines = search_passage::termLines(body, matchedVariants);
    // the entry's own title line (the first line repeating the dated note name's title) never makes the
    // passage while a content line carries a term - the same preference #diary_grep applies
    const bool titled = !entry_tools::titlePartOfName(entry.fileStemOrId()).empty();
    for (auto& line : lines) {
        line.titleLine = titled && line.start == 0;
    }
    return clarification + search_passage::hitPassage(lines, matchedTerms, matchedVariants, termDf, maxLines, maxCodepoints);
}

/**
 * @brief The page named by the query as a compact card (misc.search_page_head_chars): the heading with the
 *        page's title, its aliases, then the passage of the page's lines around the query's words - the same
 *        machinery the main cards use, cut at `maxCodepoints` - and the open hint. A page whose text carries
 *        none of the query's words falls back to the beginning of its note.
 */
AString pageCard(
    const Pages::Page& page,
    const AVector<search_passage::TermVariants>& terms,
    const AMap<AString, int>& pageTermDf,
    std::size_t maxCodepoints,
    bool includeContent) {
    AString out = "## [[{}]] ({})\n"_format(page.title, includeContent ? "page excerpt" : "page");
    if (!page.aliases.empty()) {
        out += "aliases: {}\n"_format(page.aliases.join(", "));
    }
    if (!includeContent) {
        return out + "(open with #diary_read)\n";
    }
    const auto foldedNote = entry_tools::foldCase(page.note);
    AVector<search_passage::TermVariants> matched;
    for (const auto& term : terms) {
        if (search_passage::containsVariant(foldedNote, term)) {
            matched << term;
        }
    }
    if (matched.empty()) {
        out += entry_tools::excerpt(entry_tools::singleLine(page.note), maxCodepoints) + "\n";
    } else {
        AVector<AString> matchedTerms;
        for (const auto& term : matched) {
            matchedTerms << term.term;
        }
        const auto lines = search_passage::termLines(page.note, matched);
        out += search_passage::hitPassage(lines, matchedTerms, matched, pageTermDf, CARD_PASSAGE_LINES, maxCodepoints);
        out += "\n";
    }
    out += "(open with #diary_read)\n";
    return out;
}

/**
 * @brief One search-engine hit of a card: the heading `## [[name]]` (the name #diary_read accepts), the
 *        attribute line - id, relatedness, a `page="…"` attribute per page of `pages` the entry is attached
 *        to, the read stats, one line so a reader that parses `id=` keeps working - and the passage below it.
 */
AString renderCard(const Diary::EntryExAndRelatedness& hit, const AVector<Pages::Page>& pages, AStringView passage) {
    const auto& entry = *hit.entry;
    AString pageAttributes;
    for (const auto& page : pages) {
        if (page_tools::entryAttachedToPage(entry, page)) {
            pageAttributes += "page=\"{}\" "_format(page.title);
        }
    }
    return "## [[{}]]\n\nid={} relatedness={:.2f} {}{}\n{}\n\n"_format(
        entry.fileStemOrId(), entry.id, hit.relatedness, std::move(pageAttributes), entry_tools::readStats(entry), passage);
}
}   // namespace

OpenAITools::Tool tools::diarySearch(Diary& diary) {
    return {
        .name = "diary_search",
        .description = "Search your diary by meaning. Returns compact results from entries, named pages and related "
                       "digests, all within max_results. Entries carry a dated note name and a matching excerpt; "
                       "open any result with #diary_read. Use include_content=false for a list of note names "
                       "without excerpts. Use newest_first=true for recent matching entries first (no page or "
                       "digest summaries), especially when you need the current state of something. The default "
                       "ranking also includes a recent relevant entry when possible. Use from_date and to_date for historical "
                       "questions: only entries recorded in the given UTC date range are considered. For an exact word, name or "
                       "quote use #diary_grep. Read newer dated facts when older notes describe a different state.",
        .parameters = {
            .properties = {
                {"query", {.type = "string", .description = "What to recall, with relevant keywords."}},
                {"max_results", {.type = "integer", .description = "Total results. Start with 3-5, increase if needed. Default {}, capped at {}. Pass null for default."_format(DEFAULT_MAX_RESULTS, MAX_RESULTS), .nullable = true}},
                {"include_content", {.type = "boolean", .description = "Include brief matching excerpts. False returns note names and metadata only. Null defaults to true.", .nullable = true}},
                {"newest_first", {.type = "boolean", .description = "True for the latest/current state. Use false for identities or historical facts; null defaults to relevance.", .nullable = true}},
                {"from_date", {.type = "string", .description = "Earliest recording date, inclusive, YYYY-MM-DD UTC. Null for no lower bound.", .nullable = true}},
                {"to_date", {.type = "string", .description = "Latest recording date, inclusive, YYYY-MM-DD UTC. Null for no upper bound.", .nullable = true}},
            },
            .required = {"query", "max_results", "include_content", "newest_first", "from_date", "to_date"},
        },
        .dedupWhenRepeated = true,
        .handler = [&diary](OpenAITools::Ctx ctx) -> AFuture<AString> {
            auto query = ctx.args["query"].asStringOpt().valueOrException("query string is required");
            const int maxResults = entry_tools::parseLimit(ctx.args["max_results"], DEFAULT_MAX_RESULTS, MAX_RESULTS);
            const bool includeContent = ctx.args["include_content"].asBoolOpt().valueOr(true);
            const bool newestFirst = ctx.args["newest_first"].asBoolOpt().valueOr(false);
            const auto dates = entry_tools::parseDiaryDateRange(ctx.args);
            const auto pageLimit = newestFirst || dates.active() || maxResults == 1 ? 0u :
                std::min<std::size_t>(MAX_PAGES_SHOWN, std::max(1, maxResults / 4));
            auto pages = page_tools::pagesNamedBy(diary, query, pageLimit);
            const auto queryEmbedding = co_await diary.openAI()->embedding({ .config = config().embedding }, query);
            AVector<Diary::EntryExAndRelatedness> recent;
            if (pageLimit > 0) {
                const auto allPages = diary.pages().list();
                const auto ranked = page_tools::rankAllPages(diary, allPages, queryEmbedding);
                const auto topicalPage = ranked ? page_tools::freshestRelatedPage(diary, *ranked) : nullptr;
                if (topicalPage) {
                    const auto& topical = *topicalPage;
                    pages.erase(std::remove_if(pages.begin(), pages.end(), [&](const Pages::Page& page) {
                        return page.title == topical.title;
                    }), pages.end());
                    pages.insert(pages.begin(), topical);
                    pages.resize(std::min(pageLimit, pages.size()));
                    recent = co_await page_tools::recentLinkedEntries(diary, topical, queryEmbedding);
                }
            }
            auto pool = co_await diary.query(query, queryEmbedding, {
                .maxEntryCount = SEARCH_POOL_SIZE,
                .filter = [&](const Diary::EntryEx& entry) {
                    return dates.contains(page_lifecycle::entryDateUnix(entry));
                },
            });
            if (pool.empty() && pages.empty() && !newestFirst && !dates.active()) {
                pages = page_tools::pagesNamedBy(diary, query, 1);
            }

            const auto newer = [](const auto& a, const auto& b) {
                return page_lifecycle::entryDateUnix(*a.entry).valueOr(0) >
                       page_lifecycle::entryDateUnix(*b.entry).valueOr(0);
            };
            if (newestFirst) {
                std::stable_sort(pool.begin(), pool.end(), newer);
            }
            const auto available = std::size_t(maxResults) - pages.size();
            auto visible = pool | ranges::view::take(available) | ranges::to<AVector<Diary::EntryExAndRelatedness>>;
            const auto digestLimit = newestFirst || dates.active() ? 0u : std::min<std::size_t>(MAX_DIGESTS_SHOWN,
                pool.empty() ? available : available / 3);
            const auto digests = co_await relatedDigests(diary, queryEmbedding, visible, includeContent, digestLimit);
            const auto entryLimit = available - digests.size();
            visible.resize(std::min(visible.size(), entryLimit));
            // Preserve the best semantic hit, and reserve the last slot for the newest close match.
            if (!newestFirst && !dates.active() && entryLimit > 1 && pool.size() > entryLimit) {
                const auto closeEnd = std::find_if(pool.begin(), pool.end(), [&](const auto& hit) {
                    return hit.relatedness < pool.front().relatedness * 0.9;
                });
                const auto latest = std::min_element(pool.begin(), closeEnd, newer);
                if (latest >= pool.begin() + entryLimit) {
                    visible.back() = *latest;
                }
            }

            // Recent evidence from the recalled topic occupies one slot within the same result budget.
            if (!newestFirst && entryLimit > 1 && !recent.empty()) {
                const auto& hit = recent.back();
                if (std::none_of(visible.begin(), visible.end(), [&](const auto& existing) {
                        return existing.entry->id == hit.entry->id;
                    })) {
                    if (visible.size() < entryLimit) {
                        visible << hit;
                    } else {
                        visible.back() = hit;
                    }
                }
            }

            for (auto& page : pages) {
                page.note = diary.pages().noteForModel(page);
            }
            const auto terms = search_passage::queryTerms(query, config().searchInflection);
            AMap<AString, int> termDf;
            AMap<AString, int> pageTermDf;
            if (includeContent) {
                for (const auto& hit : pool) {
                    const auto foldedBody = entry_tools::foldCase(diary.entryTextForSearch(*hit.entry));
                    for (const auto& term : terms) {
                        if (search_passage::containsVariant(foldedBody, term)) {
                            ++termDf[term.term];
                        }
                    }
                }
                for (const auto& page : pages) {
                    const auto foldedNote = entry_tools::foldCase(page.note);
                    for (const auto& term : terms) {
                        if (search_passage::containsVariant(foldedNote, term)) {
                            ++pageTermDf[term.term];
                        }
                    }
                }
            }
            const auto pageHeadChars = config().searchPageHeadChars >= 1 ? std::size_t(config().searchPageHeadChars) : 300;
            AString out;
            for (const auto& page : pages) {
                const bool alreadyShown = config().toolsDedup && context_dedup::pageShown(ctx.temporaryContext, page.title);
                out += pageCard(page, terms, pageTermDf, pageHeadChars, includeContent && !alreadyShown);
            }
            if (!digests.empty()) {
                out += "<memory_digests shown=\"{}\">\n"_format(digests.size());
                for (const auto& digest : digests) {
                    out += digest;
                }
                out += "</memory_digests>\n";
            }
            if (visible.empty()) {
                if (!out.empty()) {
                    co_return out;
                }
                co_return "No diary entries were found for \"{}\". If you look for an exact word or name, try #diary_grep."_format(query);
            }

            const auto cardLines = config().searchCardLines >= 1 ? std::size_t(config().searchCardLines) : CARD_PASSAGE_LINES;
            const auto cardChars = config().searchCardChars >= 1 ? std::size_t(config().searchCardChars) : CARD_PASSAGE_CODEPOINTS;
            const auto openedNotes = config().toolsDedup ? context_dedup::openedNotes(ctx.temporaryContext) : AMap<AString, AString> {};
            const auto skimmed = config().toolsDedup && includeContent ? entry_tools::skimmedExcerpts(ctx.temporaryContext) : entry_tools::SkimmedExcerpts {};
            out += "<diary_search shown=\"{}\">\n"_format(visible.size());
            for (const auto& hit : visible) {
                if (context_dedup::anyNameOpened(openedNotes, { context_dedup::noteNameKey(hit.entry->fileStemOrId()), context_dedup::noteNameKey(hit.entry->id) })) {
                    out += "## [[{}]]\n(already in the context above)\n\n"_format(hit.entry->fileStemOrId());
                } else {
                    const auto passage = includeContent
                                           ? cardPassage(diary, *hit.entry, terms, termDf, cardLines, cardChars)
                                           : AString {};
                    if (entry_tools::alreadySkimmed(skimmed, hit.entry->fileStemOrId(), passage)) {
                        out += "## [[{}]]\n(matching excerpt already in the context above)\n\n"_format(hit.entry->fileStemOrId());
                    } else {
                        out += renderCard(hit, pages, passage);
                    }
                }
            }
            out += "</diary_search>";
            co_return out;
        },
    };
}
