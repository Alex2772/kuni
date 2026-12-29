#pragma once

#include "IOpenAIChat.h"
#include "MaintenanceLog.h"

class Diary;

namespace diary_organizer {

struct Options {
    _<IOpenAIChat> openAI;
    maintenance_log::Session session;
    bool apply = false;
    bool scheduleStructures = false;
    AStringVector titles;
    AStringVector entries;
    AString focus;
};

struct Result {
    AString stoppedBy;
    bool completed = false;
    int requests = 0;
    int toolCalls = 0;
    std::int64_t tokens = 0;
    int accepted = 0;
    int rejected = 0;
    int citationsWritten = 0;
    AStringVector createdTitles;
    AStringVector updatedTitles;
};

AFuture<Result> run(Diary& diary, Options options);

}   // namespace diary_organizer
