//
// entry_search: semantic (embedding + lexical) search over diary entries. Unlike #ask, it hands the
// raw matching entries to the model as skimming cards shaped like #entry_grep's hits - a `## [[name]]`
// heading, the attribute line (id, relatedness, the page attributes, the read stats) and the passage of
// the entry that matches the query's words - not as a sub-agent's summary.
//
// The query decides what is shown, in this order: the page named by the query (the note and its links
// only — the newest-first attached list is #page_read's answer to "what is new about this person"),
// the digests closest to the query, the cards best first (a card carries page="…" naming the shown
// pages it is attached to), and then, per matched page, its remaining attached entries from the pool,
// best first. Nothing in this output is newest-first: newest-first surfaces whatever was written
// last, not what answers the query.
//

#include "entry_search.h"

#include <algorithm>

#include <range/v3/range/conversion.hpp>
#include <range/v3/view/take.hpp>

#include "AUI/Common/AMap.h"
#include "AUI/Common/ASet.h"
#include "config.h"
#include "digest_common.h"
#include "entry_common.h"
#include "page_common.h"
#include "search_passage.h"
#include "util/context_dedup.h"

namespace {
constexpr int DEFAULT_MAX_RESULTS = 10;
constexpr int MAX_RESULTS = 30;
constexpr std::size_t MAX_PAGES_SHOWN = 2;
constexpr std::size_t MAX_DIGESTS_SHOWN = 3;

// Alex2772 (14 Dec 2026): the passage budgets of a card, so the listing does not balloon: a card of the main
// list may show three lines of about 400 codepoints, a page's attached-entries tail one line of about 200.
// The cut happens before the bolding, so `**` never dangles. The main-card budgets are the defaults behind
// misc.search_card_lines / misc.search_card_chars; the tail keeps its fixed one line / 200 codepoints.
constexpr std::size_t CARD_PASSAGE_LINES = 3;
constexpr std::size_t CARD_PASSAGE_CODEPOINTS = 400;
constexpr std::size_t TAIL_PASSAGE_LINES = 1;
constexpr std::size_t TAIL_PASSAGE_CODEPOINTS = 200;

// Alex2772 (12 Dec 2026): the diary is asked for a pool larger than the visible list — the per-page
// sections below draw the attached entries the main list did not show from it. Diary::query is a full
// scan either way; returning 60 instead of 10 costs nothing.
constexpr std::size_t SEARCH_POOL_SIZE = 60;

// Per matched page, at most this many attached pool entries beyond the main list, best first.
constexpr std::size_t MAX_PER_PAGE_REST = 10;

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

/**
 * @brief The passage of one card: the place of the entry that matches the query's words, in the shape of an
 *        #entry_grep hit - the line or window carrying the most of the words, the words in bold at their
 *        boundaries, at most `maxLines` lines within `maxCodepoints` codepoints. An entry none of the words
 *        occurs in (a purely semantic hit) falls back to the beginning of the entry.
 */
AString cardPassage(
    const Diary::EntryEx& entry,
    const AVector<search_passage::TermVariants>& terms,
    const AMap<AString, int>& termDf,
    std::size_t maxLines,
    std::size_t maxCodepoints) {
    const auto foldedBody = entry_tools::foldCase(entry.freeformBody);
    AVector<search_passage::TermVariants> matchedVariants;
    for (const auto& term : terms) {
        if (search_passage::containsVariant(foldedBody, term)) {
            matchedVariants << term;
        }
    }
    if (matchedVariants.empty()) {
        return entry_tools::excerpt(entry_tools::singleLine(entry.freeformBody), maxCodepoints);
    }
    AVector<AString> matchedTerms;
    for (const auto& term : matchedVariants) {
        matchedTerms << term.term;
    }
    auto lines = search_passage::termLines(entry.freeformBody, matchedVariants);
    // the entry's own title line (the first line repeating the dated note name's title) never makes the
    // passage while a content line carries a term - the same preference #entry_grep applies
    const bool titled = !entry_tools::titlePartOfName(entry.fileStemOrId()).empty();
    for (auto& line : lines) {
        line.titleLine = titled && line.start == 0;
    }
    return search_passage::hitPassage(lines, matchedTerms, matchedVariants, termDf, maxLines, maxCodepoints);
}

/**
 * @brief The page named by the query as a compact card (misc.search_page_head_chars): the heading with the
 *        page's title, its aliases, then the passage of the page's lines around the query's words - the same
 *        machinery the main cards use, cut at `maxCodepoints` - and the open hint. A page whose text carries
 *        none of the query's words falls back to the beginning of its note.
 */
AString
pageCard(const Pages::Page& page, const AVector<search_passage::TermVariants>& terms, const AMap<AString, int>& pageTermDf, std::size_t maxCodepoints) {
    AString out = "## [[{}]]\n"_format(page.title);
    if (!page.aliases.empty()) {
        out += "aliases: {}\n"_format(page.aliases.join(", "));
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
    out += "(open with #page_read)";
    return out;
}

/**
 * @brief One search-engine hit of a card: the heading `## [[name]]` (the name #entry_read accepts), the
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

OpenAITools::Tool tools::entrySearch(Diary& diary) {
    return {
        .name = "entry_search",
        .description = "Searches YOUR diary (long-term memory) by meaning and returns search-engine hits: a "
                       "`## [[name]]` heading - the name #entry_read accepts - id, relatedness, read stats and "
                       "the passage of the entry that matches the query's words (the beginning of the entry "
                       "when none of the words occurs in it). Use it when you want to recall whether you know "
                       "something about a person, event or topic. Follow up with #entry_read on a promising id "
                       "to open the full entry. For an exact word, name or quote use #entry_grep instead. When "
                       "the query names a person or a chat you have a page about, the page's note comes first "
                       "(its links included) - the page that the most notes link to wins, so the main page of a "
                       "person outranks a page that merely shares a spelling - and a card that belongs to such "
                       "a page carries "
                       "page=\"...\" naming it; after the card list every matched page adds its remaining "
                       "entries, best-matching first - the newest-first list of a page's entries is #page_read. "
                       "The memory_digests block lists digest summaries of whole areas of your "
                       "memory that match the query: they are the briefest way in - open one with #digest_read, "
                       "then dig into its sources with #entry_read. Asking for a note that is already in the "
                       "context returns a one-line reference instead of the content.",
        .parameters =
            {
                .properties =
                    {
                        {"query", {.type = "string", .description = "What to recall, phrased with as many relevant keywords as possible, e.g. \"Anna gym schedule\"."}},
                        {"max_results", {.type = "integer", .description = "Max cards to return, default {}, capped at {}. Pass null for default."_format(DEFAULT_MAX_RESULTS, MAX_RESULTS), .nullable = true}},
                    },
                .required = {"query", "max_results"},
            },
        .dedupWhenRepeated = true,
        .handler = [&diary](OpenAITools::Ctx ctx) -> AFuture<AString> {
            auto query = ctx.args["query"].asStringOpt().valueOrException("query string is required");
            const int maxResults = entry_tools::parseLimit(ctx.args["max_results"], DEFAULT_MAX_RESULTS, MAX_RESULTS);

            // a page is the distilled knowledge about whoever the query names: it comes before the raw cards,
            // so one search is enough even if the model never learns about #page_find. The most linked-to page
            // comes first, so the main page of a person outranks a page that merely shares a spelling. The page
            // comes without its attached-entries block: newest first, that block spends up to 30 lines on
            // whatever was written last before the first card that actually answers the query — it is
            // #page_read's answer to "what is new about this person", not this tool's.
            const auto pages = page_tools::pagesNamedBy(diary, query, MAX_PAGES_SHOWN);

            // the query is embedded once and the same vector drives both the entry ranking and the digest section:
            // embedding the same string again for the digests would double the latency for no gain
            const auto queryEmbedding = co_await diary.openAI()->embedding({ .config = config().embedding }, query);

            // search only skims; it must not bump usageCount/lastUsed. The counter is bumped by
            // #entry_read when the character actually opens the entry.
            const auto pool = co_await diary.query(
              query, queryEmbedding, {.maxEntryCount = std::max<std::size_t>(maxResults, SEARCH_POOL_SIZE)});

            // the cards the model actually sees (the digest section judges its coverage by them)
            const auto visible =
              pool | ranges::view::take(maxResults) | ranges::to<AVector<Diary::EntryExAndRelatedness>>;

            // the query's words drive the card passages: df over the searched entries picks the windows and
            // covers the uncovered lines, the way #entry_grep orders them over the notes it searched;
            // misc.search_inflection adds the inflection stems, the beginning of a longer word only
            const auto terms = search_passage::queryTerms(query, config().searchInflection);
            AMap<AString, int> termDf;
            for (const auto& hit : pool) {
                const auto foldedBody = entry_tools::foldCase(hit.entry->freeformBody);
                for (const auto& term : terms) {
                    if (search_passage::containsVariant(foldedBody, term)) {
                        ++termDf[term.term];
                    }
                }
            }

            // the page named by the query comes before the digests and the cards. Default 0: the page's whole
            // note, as before (renderPageHead). misc.search_page_head_chars: the page as a compact card - the
            // heading, its aliases and the passage of the page's lines around the query's words, cut at the
            // budget, then the open hint. The head cards are rendered here, after the query's terms are known;
            // they still come first in the output. Their df is over the pages' notes, so the entry cards' df
            // over the entry pool stays untouched.
            const auto pageHeadChars = config().searchPageHeadChars >= 1 ? std::size_t(config().searchPageHeadChars) : 0;
            AMap<AString, int> pageTermDf;
            for (const auto& page : pages) {
                const auto foldedNote = entry_tools::foldCase(page.note);
                for (const auto& term : terms) {
                    if (search_passage::containsVariant(foldedNote, term)) {
                        ++pageTermDf[term.term];
                    }
                }
            }
            AString out;
            for (const auto& page : pages) {
                out +=
                    pageHeadChars > 0
                        ? pageCard(page, terms, pageTermDf, pageHeadChars)
                        : page_tools::renderPageHead(diary, page) + "\n";
            }

            out += co_await relatedDigests(diary, queryEmbedding, visible);

            if (pool.empty()) {
                if (!out.empty()) {
                    co_return out;
                }
                co_return "No diary entries were found for \"{}\". If you look for an exact word or name, try #entry_grep."_format(query);
            }

            // the budgets of a main-list card come from misc.search_card_lines / misc.search_card_chars, read
            // at call time the way the other knobs are; a value below 1 means the default. The tail cards of
            // the per-page sections below keep their fixed one line / 200 codepoints.
            const std::size_t cardLines = config().searchCardLines >= 1 ? std::size_t(config().searchCardLines) : CARD_PASSAGE_LINES;
            const std::size_t cardChars = config().searchCardChars >= 1 ? std::size_t(config().searchCardChars) : CARD_PASSAGE_CODEPOINTS;

            // misc.tools_dedup rule 3: a card of a note an earlier read already put into the context is the
            // heading plus one reference line - no attribute line, no passage.
            const auto openedNotes =
                config().toolsDedup ? context_dedup::openedNotes(ctx.temporaryContext) : AMap<AString, AString> {};
            const auto isOpened = [&openedNotes](const Diary::EntryEx& entry) {
                return context_dedup::anyNameOpened(openedNotes,
                                                    { context_dedup::noteNameKey(entry.fileStemOrId()),
                                                      context_dedup::noteNameKey(entry.id) });
            };

            out += "<diary_search shown=\"{}\">\n"_format(visible.size());
            ASet<AString> shownIds;
            for (const auto& hit : visible) {
                if (isOpened(*hit.entry)) {
                    out += "## [[{}]]\n(already in the context above)\n\n"_format(hit.entry->fileStemOrId());
                } else {
                    out += renderCard(hit, pages, cardPassage(*hit.entry, terms, termDf, cardLines, cardChars));
                }
                shownIds << hit.entry->id;
            }
            out += "</diary_search>";

            // per matched page: the attached entries the main list did not show, best first (the pool keeps
            // its relatedness order). A page with nothing more to show prints nothing.
            // misc.search_page_tail_cards caps them: a negative value means the default of
            // MAX_PER_PAGE_REST, 0 lists no tail cards for that page.
            const std::size_t perPageRest =
                config().searchPageTailCards >= 0 ? std::size_t(config().searchPageTailCards) : MAX_PER_PAGE_REST;
            for (const auto& page : pages) {
                AVector<const Diary::EntryExAndRelatedness*> rest;
                for (std::size_t i = visible.size(); i < pool.size() && rest.size() < perPageRest; ++i) {
                    const auto& hit = pool[i];
                    if (shownIds.contains(hit.entry->id)) {
                        continue;   // already on the screen, in the main list or an earlier page's section
                    }
                    if (page_tools::entryAttachedToPage(*hit.entry, page)) {
                        rest << &hit;
                    }
                }
                if (rest.empty()) {
                    continue;
                }
                for (const auto* hit : rest) {
                    shownIds << hit->entry->id;
                }
                const auto attachedTotal = std::count_if(diary.list().begin(), diary.list().end(),
                                                         [&](const Diary::EntryEx& entry) {
                                                             return page_tools::entryAttachedToPage(entry, page);
                                                         });
                out += "\n<page_entries page=\"{}\" attached=\"{}\" shown=\"{}\">\n"_format(
                  page.title, attachedTotal, rest.size());
                out += "the newest ones with #page_read; the rest by relatedness:\n";
                for (const auto* hit : rest) {
                    if (isOpened(*hit->entry)) {
                        out += "## [[{}]]\n(already in the context above)\n\n"_format(hit->entry->fileStemOrId());
                        continue;
                    }
                    out += renderCard(*hit,
                                      {},
                                      cardPassage(*hit->entry,
                                                  terms,
                                                  termDf,
                                                  TAIL_PASSAGE_LINES,
                                                  TAIL_PASSAGE_CODEPOINTS));
                }
                out += "</page_entries>";
            }
            co_return out;
        },
    };
}
