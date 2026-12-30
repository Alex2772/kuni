#pragma once
#include "OpenAITools.h"
#include "chat_target.h"
#include "telegram/ITelegramClient.h"

namespace tools {
OpenAITools::Tool groupAdminBanUser(_<ITelegramClient> telegram, ChatTarget target);
}
