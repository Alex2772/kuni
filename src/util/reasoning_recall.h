#pragma once

#include "AUI/Common/ADeque.h"
#include "IOpenAIChat.h"

/** Per-turn page search over the reasoning emitted by the current request. */
class ReasoningRecall {
public:
    struct Page {
        AString fileName;
        AString title;
        AStringVector aliases;
        AString text;
        AString excerpt;
        std::valarray<double> vector;
    };

    struct Match {
        AString fileName;
        AString excerpt;
        AString quote;
        bool matchedEvidence = false;
    };

    struct Result {
        AOptional<Match> match;
        std::size_t windows = 0;
        std::size_t searched = 0;
        std::size_t candidates = 0;
        bool embeddingFailed = false;
        bool searchTimedOut = false;
    };

    ReasoningRecall(_<IOpenAIChat> openAI, AVector<Page> pages);
    static AStringView textOf(const IOpenAIChat::Message& message);

    /** Receives the accumulated reasoning. A trailing word is committed only at a boundary or stream end. */
    void observe(AStringView reasoning, bool complete = false);
    AFuture<Result> finish(AStringView reasoning);

private:
    struct Work;
    _<Work> mWork;
    AFuture<> mSearch = nullptr;

    static AFuture<> search(_<Work> work);
    static AFuture<Result> choose(_<Work> work, AFuture<> search);
    static AFuture<AOptional<Match>> verifyCandidates(_<Work> work, AVector<std::size_t> candidates, bool opening);
};
