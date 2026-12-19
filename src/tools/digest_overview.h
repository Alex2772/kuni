#pragma once

#include <Diary.h>
#include <IOpenAIChat.h>
#include <OpenAITools.h>

namespace tools {
OpenAITools::Tool digestOverview(Diary& diary);
}
