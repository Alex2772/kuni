#pragma once

#include "Diary.h"
#include "OpenAITools.h"

namespace tools {
OpenAITools::Tool diaryRead(Diary& diary);
}
