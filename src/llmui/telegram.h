#pragma once
#include "IOpenAIChat.h"
#include "AUI/Thread/AFuture.h"
#include <Pages.h>
#include <telegram/ITelegramClient.h>
#include <util/page_injection.h>
#include <util/memory_update.h>

namespace llmui {
[[nodiscard]]
AFuture<bool> verifyMemoryUpdate(
    ITelegramClient& telegram, const IOpenAIChat::Session& context, const memory_update::Update& correction);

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
 * @brief The page references the Telegram channel resolves when a chat opens, in the order the pages are
 *       injected: the id of the account the chat is with (the peer's user_id in a private chat, the chat id
 *       otherwise), then in groups and supergroups the ids of up to 3 distinct senders of the messages being
 *       shown (a sender without an id, the peer itself and repeats are skipped), then the chat title as the
 *       by-name fallback for pages without an id.
 * @details
 * Alex2772 (20 Dec 2026): the channel only supplies the references; the pages are loaded and composed by the
 * core injector (page_injection::injectPages) in the notification cycle. The spoofing guard is part of the
 * loading: a title matching a page that belongs to a different id is warned about there.
 * @note
 * messages is taken as a non-const span because the TDLib objects are downcast (the codebase passes them around
 * by non-const references, see llmui::formatChatHistoryMessage).
 */
[[nodiscard]]
AVector<page_injection::PageReference> openChatPageReferences(
    int64_t chatId, const td::td_api::chat& chat, std::span<td::td_api::object_ptr<td::td_api::message>> messages);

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
