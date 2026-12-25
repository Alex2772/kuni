//
// The chat-open page injection ("whom she is talking to") as a core mechanism, decoupled from the channel.
// See page_injection.
//

#include "page_injection.h"

#include <AUI/Traits/callables.h>

#include <algorithm>

#include "tools/page_common.h"
#include "util/context_dedup.h"

namespace page_injection {

AString
injectPages(const Pages& pages, const AVector<PageReference>& pageReferences, std::size_t maxChars, const IOpenAIChat::Session& context) {
    const auto all = pages.list();
    AString out;
    AString spoofWarnings;

    AVector<AString> injectedTitles;
    auto alreadyInjected = [&](const Pages::Page& page) {
        return std::find(injectedTitles.begin(), injectedTitles.end(), page.title) != injectedTitles.end();
    };

    constexpr std::size_t MIN_NOTE_FOR_NEXT_PAGE = 40;
    std::size_t remaining = maxChars;
    auto pushPage = [&](const Pages::Page& page) {
        if (!injectedTitles.empty() && remaining < MIN_NOTE_FOR_NEXT_PAGE) {
            return;
        }
        injectedTitles << page.title;
        const auto renderedNote = pages.noteForModel(page);
        const auto note = entry_tools::excerpt(renderedNote, remaining);
        AString block = "<page title=\"{}\""_format(page.title);
        if (page.id()) {
            block += " id=\"{}\""_format(*page.id());
        }
        if (!page.aliases.empty()) {
            block += " aliases=\"{}\""_format(page.aliases.join(", "));
        }
        const auto full = block + ">\n{}\n</page>"_format(renderedNote);
        block += ">\n{}\nUse #diary_read to open this page in full.\n</page>\n"_format(note);
        if (std::any_of(context.begin(), context.end(), [&](const auto& message) {
                return (message.role == IOpenAIChat::Message::Role::USER && message.content.contains(block)) ||
                       (message.role == IOpenAIChat::Message::Role::TOOL && message.content.contains(full));
            })) {
            return;
        }
        remaining -= entry_tools::codepointLength(note);
        out += block;
    };

    // the first page carrying the id; each page is injected once
    auto pushById = [&](std::int64_t id) {
        for (const auto& page : all) {
            if (page.id() == id && !alreadyInjected(page)) {
                pushPage(page);
                break;
            }
        }
    };

    // the id-less pages matching the name by folded spelling, all of them: a numeric key always takes
    // precedence over a name
    auto pushByName = [&](AStringView name) {
        for (const auto& page : all) {
            if (page.id() || alreadyInjected(page)) {
                continue;
            }
            if (page_tools::matchesByName(page, name)) {
                pushPage(page);
            }
        }
    };

    // the subject of the conversation: the first reference, when it carries the numeric id. The spoofing
    // guard compares the name references against it.
    AOptional<std::int64_t> subjectId;
    if (!pageReferences.empty()) {
        std::visit(
            aui::lambda_overloaded {
              [&](const PageById& id) { subjectId = id.id; },
              [](const PageByName&) {},
            },
            pageReferences.front());
    }

    // the budget gates the loading only; the spoofing guard below runs regardless of it, as before
    if (maxChars > 0) {
        for (const auto& reference : pageReferences) {
            std::visit(
                aui::lambda_overloaded {
                  [&](const PageById& id) { pushById(id.id); },
                  [&](const PageByName& name) { pushByName(name.name); },
                },
                reference);
        }
    }

    // Alex2772 (10 Dec 2026): the spoofing guard lives in code, not in prompts. Names are aliases and can be
    // spoofed: when a name reference matches a page that belongs to a different numeric id than the subject's,
    // it is a different account, and the model must be told so explicitly. (moved here from
    // llmui::formatOpenChatPages, 20 Dec 2026)
    if (subjectId) {
        for (const auto& reference : pageReferences) {
            if (auto* name = std::get_if<PageByName>(&reference)) {
                for (const auto& page : all) {
                    if (!page.id() || *page.id() == *subjectId) {
                        continue;
                    }
                    if (!page_tools::matchesByName(page, name->name)) {
                        continue;
                    }
                    spoofWarnings +=
                        "<spoof_warning>The title of this chat (\"{}\") matches your page \"{}\", but that page "
                        "belongs to "
                        "id {} while this chat's id is {}: it is a different account, not the one the page is about. "
                        "Names "
                        "are aliases; only ids are identity.</spoof_warning>\n"_format(name->name, page.title, *page.id(), *subjectId);
                }
            }
        }
    }

    return out + spoofWarnings;
}

}   // namespace page_injection
