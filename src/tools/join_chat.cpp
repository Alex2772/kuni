//
// Created by kuni on 14 Jul 2026.
//

#include "join_chat.h"

#include "util/json_utils.h"

static constexpr auto LOG_TAG = "tools::joinChat";

OpenAITools::Tool tools::joinChat(_<ITelegramClient> telegram, ChatTarget target) {
    return {
        .name = "join_chat",
        .description = "Joins the current group chat or channel if you are not already a member. "
                       "Join if the chat looks interesting or relevant to you.",
        .parameters = {},
        .handler = [telegram, target = std::move(target)](OpenAITools::Ctx ctx) -> AFuture<AString> {
            const auto chat = target();
            switch (chat->type_->get_id()) {
                case td::td_api::chatTypeBasicGroup::ID:
                case td::td_api::chatTypeSupergroup::ID:
                    break;
                default:
                    co_return "Error: join_chat can only be used in group chats/channels.";
            }

            ALogger::info(LOG_TAG) << "Joining chat " << chat->id_ << " (\"" << chat->title_ << "\")";

            co_await telegram->sendQueryWithResult(ITelegramClient::toPtr(td::td_api::joinChat(chat->id_)));
            co_return "You joined \"{}\". Open the chat again to see the full set of available actions."_format(chat->title_);
        },
    };
}
