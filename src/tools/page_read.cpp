//
// page_read: opens one page ("card" of a person, chat or topic) in full: the note verbatim, its outgoing [[links]]
// (resolved to an existing page or marked as a stub) and the diary entries attached to the page as compact cards.
//

#include "page_read.h"

#include <algorithm>

#include "entry_common.h"
#include "page_common.h"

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
                       "to the page, newest first. Pass the title as given by #page_find.",
        .parameters =
            {
                .properties =
                    {
                        {"title", {.type = "string", .description = "Title of the page, as given by #page_find (an alias or a file name also works)."}},
                    },
                .required = {"title"},
            },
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
            co_return page_tools::renderPageFull(diary, *page);
        },
    };
}
