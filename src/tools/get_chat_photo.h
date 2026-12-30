#pragma once
#include "OpenAITools.h"
#include "chat_target.h"
#include "IOpenAIChat.h"
#include "telegram/ITelegramClient.h"

namespace tools {
OpenAITools::Tool getChatPhoto(_<ITelegramClient> telegram, _<IOpenAIChat> openAI, ChatTarget target);
}
