#pragma once

#include "AUI/IO/APath.h"

#include <AUI/Common/AString.h>

struct Prompts {
    static AString load(const APath& path, AStringView defaultPrompt);
    AString system;
    AString characterBase;
    AString characterAppearance;
    AString photoToText;
    AString stickerToText;
    AString antiRepeatPrompt;
    AString diarySave;
    AString entityExtract;
    AString pageDraft;
    AString pageAboutCheck;
    AString pageLists;
    AString pyramidBuild;
    AString pyramidBuildHigher;
    AString recordAudioSpeech;
    AString messagesEpilogue;
    AString imageEngineerSystem;
    AString imageEngineerInstructions;
    AString imageAssessSystem;
};

const Prompts& prompts();
