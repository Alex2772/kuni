//
// Created by alex2772 on 6/18/26.
//

#include "group_admin_remove_message.h"

#include "util/json_utils.h"

OpenAITools::Tool tools::groupAdminRemoveMessage(_<ITelegramClient> telegram, ChatTarget target) {
    return {
        .name = "group_admin_remove_message",
        .description = "Deletes specified messages for everyone in the current chat using administrator permissions.\n"
                       "You should use this to remove spam/inappropriate message(s) in group chats.",
        .parameters = {
            .properties = {
                {"message_id", {
                    .type = "integer",
                    .description = "One message ID or an array of IDs from message_id attributes in <message> tags.",
                    .orArray = true,
                    .items = OpenAITools::Tool::Parameters::Property::make({ .type = "integer" }),
                }},
            },
            .required = {"message_id"},
        },
        .handler = [telegram = std::move(telegram), target = std::move(target)](OpenAITools::Ctx ctx) -> AFuture<AString> {
            const auto chat = target();
            if (ctx.args.contains("chat_id")) {
                if (ctx.args["chat_id"].asLongInt() != chat->id_) {
                    co_return "Error: you can't remove messages from other chats. Open them first. You are currently in chat \"{}\""_format(chat->title_);
                }
            }
            if (!ctx.args.contains("message_id")) {
                throw AException("message_id is a mandatory argument");
            }

            td::td_api::array<td::td_api::int53> messages;
            if (ctx.args["message_id"].isArray()) {
                for (const auto& i : ctx.args["message_id"].asArray()) {
                    messages.push_back(util::jsonAsLongInt(i).valueOrException("expected integer"));
                }
            } else {
                messages.push_back(util::jsonAsLongInt(ctx.args["message_id"]).valueOrException("message_id"));
            }

            const auto result = "Messages {} were deleted successfully."_format(std::span(messages));

            for (auto& i : messages) {
                // remap client-side messageId (which was reported to llm to server-side messageId)
                i = (co_await telegram->getMessage(chat->id_, i))->id_;
            }

            auto ok = co_await telegram->sendQueryWithResult(ITelegramClient::toPtr(td::td_api::deleteMessages(chat->id_, std::move(messages), true)));
            co_return result;
        },
    };
}
