#pragma once
#include "IOpenAIChat.h"
#include "AUI/Thread/AFuture.h"
#include <Pages.h>
#include <telegram/ITelegramClient.h>

namespace llmui {
[[nodiscard]]
AFuture<AString> extractSenderName(ITelegramClient& telegram, td::td_api::MessageSender& sender);

[[nodiscard]]
AFuture<> formatChatSingle(
    ITelegramClient& telegram, AString& result, td::td_api::chat& chat);

[[nodiscard]]
AString extractMessageTypeAndText(td::td_api::message& msg, bool includeMediaMarker = true);

[[nodiscard]]
AFuture<>
formatChatList(ITelegramClient& telegram, AString& result, std::span<_<td::td_api::chat>> chats);

/**
 * @brief The line reported to the model when a chat is opened. Carries the numeric ids the model must key
 * memories on: chat_id always, the peer's user_id in private chats, and the character's own user_id.
 */
[[nodiscard]]
AString formatOpenChatLine(const td::td_api::chat& chat, int64_t chatId, int64_t myId);

/**
 * @brief The pages injected into the open-chat tool result, plus the spoofing warning.
 * @details
 * Injected (each page carries its title, id, aliases, the note truncated to the remaining budget and a
 * #page_read pointer):
 * - the page whose id is the id of the account the chat is with (the peer's user_id in a private chat, the chat id
 *   otherwise);
 * - in groups and supergroups, also the pages of up to 3 distinct senders of the messages being shown;
 * - when no page has that id, a page whose alias equals the chat title or @username (by name — for pages without
 *   an id).
 *
 * The whole block is bounded by maxChars (0 disables the injection). The spoofing warning is independent of the
 * budget: when the chat's title matches an alias of a page that belongs to a different numeric id, the warning is
 * appended regardless.
 *
 * @return the block to append to the open-chat tool result; empty when there is nothing to inject.
 * @note
 * messages is taken as a non-const span because the TDLib objects are downcast (the codebase passes them around
 * by non-const references, see llmui::formatChatHistoryMessage).
 */
[[nodiscard]]
AString formatOpenChatPages(
    const Pages& pages,
    int64_t chatId,
    const td::td_api::chat& chat,
    std::span<td::td_api::object_ptr<td::td_api::message>> messages,
    std::size_t maxChars);

[[nodiscard]]
AFuture<AString> formatChatHistoryMessage(
    ITelegramClient& telegram,
    td::td_api::message& msg,
    const td::td_api::chat& chat,
    IOpenAIChat& openAI,
    std::span<const IOpenAIChat::Message> temporaryContext,
    AStringView xmlTag = "message");

[[nodiscard]]
AFuture<APath> fetchMedia(ITelegramClient& telegram, td::td_api::object_ptr<td::td_api::file>& file);

[[nodiscard]]
AString formatLinkPreview(const td::td_api::linkPreview& preview);
}   // namespace llmui