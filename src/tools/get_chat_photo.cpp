//
// Created by alex2772 on 5/9/26.
//

#include "get_chat_photo.h"

#include "llmui/image.h"
#include "llmui/telegram.h"

OpenAITools::Tool tools::getChatPhoto(_<ITelegramClient> telegram, _<IOpenAIChat> openAI, ChatTarget target) {
    return {
        .name = "get_chat_photo",
        .description = "Retrieves the current chat's photo. Use this to learn about a person or group chat "
                       "from their profile photo.",
        .handler = [telegram = std::move(telegram),
                    openAI = std::move(openAI),
                    target = std::move(target)](OpenAITools::Ctx ctx) -> AFuture<AString> {
            const auto chat = target();
            // just a freestanding function. sometimes LLM decides to check person's photo without an
            // instruction!
            if (chat->photo_ == nullptr) {
                co_return "<chat_photo chat_name=\"{}\">Chat \"{}\" has no photo.</chat_photo>"_format(chat->title_, chat->title_);
            }
            auto image = co_await llmui::image(
                ctx.temporaryContext, *openAI, co_await llmui::fetchMedia(*telegram, chat->photo_->big_));
            co_return "<chat_photo chat_name=\"{}\">{}</chat_photo>\nThis is avatar photo of \"{}\". When referring to it, let the person know that you are referring to their avatar."_format(chat->title_, image, chat->title_);
        },
    };
}
