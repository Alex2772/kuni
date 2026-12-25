#pragma once
#include "OpenAITools.h"
#include "chat_target.h"
#include "telegram/ITelegramClient.h"

namespace tools {
OpenAITools::Tool reactWithEmoji(_<ITelegramClient> telegram, ChatTarget target);
}
