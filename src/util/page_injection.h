#pragma once

#include <AUI/Common/AOptional.h>
#include <AUI/Common/AString.h>
#include <AUI/Common/AVector.h>
#include <Pages.h>
#include "IOpenAIChat.h"

#include <cstdint>
#include <variant>

/**
 * @brief The chat-open page injection ("whom she is talking to") as a core mechanism, decoupled from the
 *       channel.
 * @details
 * When a conversation opens, the channel resolves what it is about - the subject, the other people involved,
 * the conversation's name - and carries these references in the notification; the notification cycle (the
 * Worker) loads the pages by the references and composes them into the user message. The loader knows nothing
 * of Telegram: whatever she works with, the same mechanism serves it.
 *
 * Alex2772 (20 Dec 2026): moved out of the Telegram layer (llmui::formatOpenChatPages, which decided what to
 * load from td::td_api types and glued the <page> blocks into the open-chat text itself). The selection rules
 * are unchanged: an id reference loads the first page carrying it, each page once; a name reference loads the
 * id-less pages matching it by folded spelling - a numeric key always takes precedence over a name; and when a
 * name reference matches a page that belongs to a different id than the subject's (the first reference, when it
 * carries an id), a spoofing warning says so - the guard lives in code, not in prompts.
 */
namespace page_injection {

/**
 * @brief A page reference by its numeric key ({@link Pages::Page::id}).
 */
struct PageById {
    std::int64_t id;

    bool operator==(const PageById&) const = default;
};

/**
 * @brief A page reference by a name (matched by folded spelling, for pages without a numeric key).
 */
struct PageByName {
    AString name;

    bool operator==(const PageByName&) const = default;
};

using PageReference = std::variant<PageById, PageByName>;

/** A text message in the current channel's conversation, with its source identity. */
struct RecallMessage {
    std::int64_t senderId;
    AString text;
    bool fromCharacter = false;
    bool unread = false;
};

/**
 * @brief What the channel reports about the conversation it opens: the header line and the page references.
 */
struct OpenChatInjection {
    AOptional<AString> header;
    AVector<PageReference> pageReferences;
    AVector<RecallMessage> recallHistory;
};

/**
 * @brief Loads the pages by the references and formats them the way the chat-open injection always did:
 *       `<page title="…" id="…" aliases="…">` + the note truncated to the remaining budget + a #diary_read
 *       pointer + `</page>`.
 * @details
 * An id reference loads the first page carrying it that is not loaded yet; a name reference loads every
 * id-less page matching it by folded spelling. The first page goes in regardless of the remaining budget, the
 * next ones only while at least 40 codepoints of it remain. The spoofing warning (a name reference matching a
 * page that belongs to another id than the subject's) does not consume the budget and is emitted after all the
 * pages regardless of it, exactly as the Telegram path did.
 *
 * @param pages the vault's pages.
 * @param pageReferences ordered references: the first is the conversation's own subject, then the other people
 *        involved, then the conversation's name (see OpenChatInjection).
 * @param maxChars the budget (misc.page_injection_max_chars); 0 loads no pages.
 * @return the pages and the spoofing warnings, as they are appended to the message; empty when there is
 *         nothing to inject.
 */
[[nodiscard]] AString injectPages(
    const Pages& pages, const AVector<PageReference>& pageReferences, std::size_t maxChars, const IOpenAIChat::Session& context = {});

}   // namespace page_injection
