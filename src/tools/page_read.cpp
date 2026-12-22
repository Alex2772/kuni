//
// page_read: opens one page ("card" of a person, chat or topic) in full: the note verbatim, its outgoing [[links]]
// (resolved to an existing page or marked as a stub) and the diary entries attached to the page as compact cards.
//

#include "page_read.h"

#include <algorithm>

#include "config.h"
#include "entry_common.h"
#include "page_common.h"
#include "util/context_dedup.h"

namespace {
constexpr int HINT_COUNT = 5;

AString stripMdSuffix(AStringView title) {
    AString result = AString(title.trim());
    if (result.endsWith(".md")) {
        result = AString(AStringView(result).substr(0, result.length() - 3));
    }
    return result;
}
}   // namespace

OpenAITools::Tool tools::pageRead(Diary& diary) {
    return {
        .name = "page_read",
        .description = "Opens one of YOUR pages (your note about a person, chat or topic) in full: the note "
                       "verbatim, its [[links]] to other pages (stubs are marked), and the diary entries attached "
                       "to the page, newest first. Pass the title as given by #page_find. Asking for a note that "
                       "is already in the context returns a one-line reference instead of the content.",
        .parameters =
            {
                .properties =
                    {
                        {"title", {.type = "string", .description = "Title of the page, as given by #page_find (an alias or a file name also works)."}},
                    },
                .required = {"title"},
            },
        .dedupWhenRepeated = true,
        .handler = [&diary](OpenAITools::Ctx ctx) -> AFuture<AString> {
            auto title = stripMdSuffix(ctx.args["title"].asStringOpt().valueOrException("title string is required"));

            auto page = page_tools::findPage(diary.pages(), title);
            if (!page) {
                AVector<AString> titles;
                for (const auto& p : diary.pages().list()) {
                    titles << p.title;
                    if (int(titles.size()) >= HINT_COUNT) {
                        break;
                    }
                }
                if (titles.empty()) {
                    co_return "Page \"{}\" not found: you have no pages yet. They appear when you write a Page: "
                              "piece in your diary dump."_format(title);
                }
                co_return "Page \"{}\" not found. Your pages: {}."_format(title, AStringVector(titles).join(", "));
            }
            if (config().toolsDedup) {
                // misc.tools_dedup rule 2: the page is already fully in the context (opened by its title, an
                // alias or the file name).
                AVector<AString> names { title, page->title, page->fileName };
                // Alex2772 (23 Dec 2026): no insertAll on purpose: for a non-const lvalue its forwarding overload
                // is the better match and it moves the elements out (AVector::insertAll(OtherContainer&&) inserts
                // through make_move_iterator), and the page is rendered in full below - its aliases must stay in
                // place. An element-wise shift copies.
                for (const auto& alias : page->aliases) {
                    names << alias;
                }
                if (auto openedWith = context_dedup::noteOpenedInContext(ctx.temporaryContext, names)) {
                    co_return "[[{}]] is already in the context above (opened with #{}); not repeated."_format(
                        title, *openedWith);
                }
            }
            co_return page_tools::renderPageFull(diary, *page);
        },
    };
}
