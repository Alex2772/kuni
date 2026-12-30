#pragma once

#include <AUI/Common/AException.h>
#include "telegram/ITelegramClient.h"

#include <functional>
#include <utility>

namespace tools {

/**
 * Resolves the chat at dispatch so the same tool registration can survive opening another chat.
 */
class ChatTarget {
public:
    using Resolver = std::function<_<td::td_api::chat>()>;

    explicit ChatTarget(Resolver resolve) : mResolve(std::move(resolve)) {}
    ChatTarget(_<td::td_api::chat> chat) : ChatTarget([chat = std::move(chat)] { return chat; }) {}

    [[nodiscard]] _<td::td_api::chat> operator()() const {
        auto chat = mResolve();
        if (chat == nullptr) {
            throw AException("No Telegram chat is open.");
        }
        return chat;
    }

private:
    Resolver mResolve;
};

}   // namespace tools
