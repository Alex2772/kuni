#pragma once

#include "Diary.h"
#include "OpenAITools.h"

namespace tools {
enum class DiaryReadUsage { TRACK, READ_ONLY };

OpenAITools::Tool diaryRead(Diary& diary, DiaryReadUsage usage = DiaryReadUsage::TRACK);
}
