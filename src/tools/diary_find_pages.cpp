//
// diary_find_pages: looks up a page ("card") of a person, chat or topic by title, alias or numeric id. Pages are her
// working notes, written in the dump response; see Pages.h.
//

#include "diary_find_pages.h"

#include <algorithm>

#include "entry_common.h"
#include "page_common.h"

namespace {
constexpr int MAX_RESULTS = 20;
}   // namespace

OpenAITools::Tool tools::diaryFindPages(Diary& diary) {
    return {
        .name = "diary_find_pages",
        .description = "Finds YOUR pages - the short working notes you keep about specific people, chats and "
                       "topics (name, numeric id, aliases). Matches titles and aliases by words as well as by "
                       "substring, case-insensitively: \"лиса-хитрюга\" finds the page \"Лиса Хитрюга\". "
                       "A run-together spelling works too: \"лисахитрюга\" finds the same page. "
                       "A numeric query also matches ids. "
                       "Several matches come with the page that the most notes link to first - the main page about "
                       "the thing. When exactly one page matches, it is returned in full right away. Use "
                       "#diary_read to open a page.",
        .parameters =
            {
                .properties =
                    {
                        {"query", {.type = "string", .description = "The name or a part of it, or the numeric key of a page, e.g. \"Лиса\" or \"123456789\"."}},
                    },
                .required = {"query"},
            },
        .handler = [&diary](OpenAITools::Ctx ctx) -> AFuture<AString> {
            // materialize the query: asStringOpt returns a temporary optional, so trimming it directly would dangle
            const auto query = AString(
                AStringView(ctx.args["query"].asStringOpt().valueOrException("query string is required")).trim());
            if (query.empty()) {
                co_return "Pass a part of a page title or alias, or the numeric key of a page.";
            }
            const auto all = diary.pages().list();
            if (all.empty()) {
                co_return "You have no pages yet. They appear when you write a Page: piece in your diary dump.";
            }

            const bool numericQuery = std::all_of(query.begin(), query.end(), [](char c) {
                return c >= '0' && c <= '9';
            });
            AVector<const Pages::Page*> matches;
            for (const auto& page : all) {
                bool match = page_tools::matchesByQuery(page, query);
                if (!match && numericQuery && page.id()) {
                    match = AString::number(*page.id()).contains(query);
                }
                if (match) {
                    matches << &page;
                }
            }

            if (matches.empty()) {
                co_return "No page found for \"{}\". Pages appear when you write a Page: piece in your diary "
                          "dump; for diary entries use #diary_search / #diary_grep."_format(query);
            }
            if (matches.size() > 1) {
                // search-engine ordering: the page that the most notes link to is the main page about the thing
                // the query named; a tie keeps the order of the pages folder
                const auto counts = page_tools::inboundLinkCounts(diary);
                const auto countOf = [&](const Pages::Page* page) {
                    auto it = counts.find(page->title);
                    return it == counts.end() ? 0 : it->second;
                };
                std::stable_sort(matches.begin(), matches.end(),
                                 [&](const Pages::Page* a, const Pages::Page* b) { return countOf(a) > countOf(b); });
            }
            if (matches.size() == 1) {
                // exactly one match: return the page in full, saving a round trip
                co_return page_tools::renderPageFull(diary, *matches.first());
            }

            AString out = "<pages found=\"{}\" shown=\"{}\">\n"_format(
                matches.size(), std::min<std::size_t>(matches.size(), MAX_RESULTS));
            int index = 1;
            for (const auto* page : matches | ranges::view::take(MAX_RESULTS)) {
                auto rendered = *page;
                rendered.note = diary.pages().noteForModel(*page);
                out += page_tools::renderPageCard(index++, rendered);
            }
            out += "</pages>";
            if (matches.size() > MAX_RESULTS) {
                out += "\n{} more pages: narrow the query."_format(matches.size() - MAX_RESULTS);
            }
            co_return out;
        },
    };
}
