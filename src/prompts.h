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
    AString workingMemory;
    AString pageWrites;
    AString pageFeedback;
    AString memoryUpdates;
    AString telegramUpdateSource;
    AString entityExtract;
    AString pageEvidence;
    AString diaryOrganizer;
    AString diaryOverview;
    AString diaryPageStructure;
    AString reasoningRecallVerify;
    AString reasoningRecallReminder;
    AString toolActionRetry;
    AString pageLists;

#ifdef AUI_TESTS_MODULE
    /**
     * @brief The one-time seed of `diary_save` (prompts are data: a runtime file, once created, replaces it).
     *       Test-only: the `<pages>` rules are pinned against the seed, not against a runtime file that may
     *       have diverged on purpose.
     */
    static AStringView diarySaveSeed();
#endif
    AString pyramidBuild;
    AString pyramidBuildHigher;
    AString recordAudioSpeech;
    AString messagesEpilogue;
    AString imageEngineerSystem;
    AString imageEngineerInstructions;
    AString imageAssessSystem;
};

const Prompts& prompts();
