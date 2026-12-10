//
// entry_search: semantic (embedding + lexical) search over diary entries. Unlike #ask, it hands the
// raw matching entries to the model as compact skimming cards, not as a sub-agent's summary.
//
// The digests closest to the query are listed as well: the pyramid's brief view of the matching
// area of memory, before the raw cards.
//

#include "entry_search.h"

#include <algorithm>

#include "AUI/Common/AMap.h"
#include "AUI/Common/ASet.h"
#include "config.h"
#include "digest_common.h"
#include "entry_common.h"
#include "page_common.h"

namespace {
constexpr int DEFAULT_MAX_RESULTS = 10;
constexpr int MAX_RESULTS = 30;
constexpr std::size_t MAX_PAGES_SHOWN = 2;
constexpr std::size_t MAX_DIGESTS_SHOWN = 3;
constexpr std::size_t EXCERPT_CODEPOINTS = 200;
constexpr auto LOG_TAG = "entry_search";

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
AFuture<AString> relatedDigests(Diary& diary, const std::valarray<double>& queryEmbedding,
                                const AVector<Diary::EntryExAndRelatedness>& found) {
    const auto close = co_await diary.digests().related(diary, queryEmbedding, MAX_DIGESTS_SHOWN);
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
    if (shown.empty()) {
        co_return AString {};
    }

    AString out = "<memory_digests shown=\"{}\">\n"_format(shown.size());
    int index = 1;
    for (const auto& shownDigest : shown) {
        out += digest_tools::renderDigestLine(index++, *shownDigest.digest, shownDigest.sources) +
               " (open with #digest_read)\n";
    }
    out += "</memory_digests>";
    co_return out;
}
}   // namespace

OpenAITools::Tool tools::entrySearch(Diary& diary) {
    return {
        .name = "entry_search",
        .description = "Searches YOUR diary (long-term memory) by meaning and returns compact cards: id, "
                       "relatedness, read stats and a short excerpt. Use it when you want to recall whether "
                       "you know something about a person, event or topic. Follow up with #entry_read on a "
                       "promising id to open the full entry. For an exact word, name or quote use #entry_grep "
                       "instead. When the query names a person or a chat you have a page about, the page comes "
                       "first. The memory_digests block lists offline summaries (digests) of whole areas of your "
                       "memory that match the query: they are the briefest way in - open one with #digest_read, "
                       "then dig into its sources with #entry_read.",
        .parameters =
            {
                .properties =
                    {
                        {"query", {.type = "string", .description = "What to recall, phrased with as many relevant keywords as possible, e.g. \"Anna gym schedule\"."}},
                        {"max_results", {.type = "integer", .description = "Max cards to return, default {}, capped at {}. Pass null for default."_format(DEFAULT_MAX_RESULTS, MAX_RESULTS), .nullable = true}},
                    },
                .required = {"query", "max_results"},
            },
        .handler = [&diary](OpenAITools::Ctx ctx) -> AFuture<AString> {
            auto query = ctx.args["query"].asStringOpt().valueOrException("query string is required");
            const int maxResults = entry_tools::parseLimit(ctx.args["max_results"], DEFAULT_MAX_RESULTS, MAX_RESULTS);

            // a page is the distilled knowledge about whoever the query names: it comes before the raw cards,
            // so one search is enough even if the model never learns about #page_find
            AString out;
            for (const auto& page : page_tools::pagesNamedBy(diary.pages().list(), query, MAX_PAGES_SHOWN)) {
                out += page_tools::renderPageFull(diary, page) + "\n";
            }

            // the query is embedded once and the same vector drives both the entry ranking and the digest section:
            // embedding the same string again for the digests would double the latency for no gain
            const auto queryEmbedding = co_await diary.openAI()->embedding({ .config = config().embedding }, query);

            // search only skims; it must not bump usageCount/lastUsed. The counter is bumped by
            // #entry_read when the character actually opens the entry.
            auto found = co_await diary.query(query, queryEmbedding,
                                              {.maxEntryCount = static_cast<std::size_t>(maxResults)});

            out += co_await relatedDigests(diary, queryEmbedding, found);

            if (found.empty()) {
                if (!out.empty()) {
                    co_return out;
                }
                co_return "No diary entries were found for \"{}\". If you look for an exact word or name, try #entry_grep."_format(query);
            }

            out += "<diary_search shown=\"{}\">\n"_format(found.size());
            int index = 1;
            for (const auto& hit : found) {
                const auto& entry = *hit.entry;
                out += "[{}] id={} relatedness={:.2f} {} | {}\n"_format(
                    index++,
                    entry.id,
                    hit.relatedness,
                    entry_tools::readStats(entry),
                    entry_tools::excerpt(entry_tools::singleLine(entry.freeformBody), EXCERPT_CODEPOINTS));
            }
            out += "</diary_search>";
            co_return out;
        },
    };
}
