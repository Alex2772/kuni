#pragma once

#include <optional>
#include <unordered_map>

#include "AUI/Json/AJson.h"

namespace util::provider::anthropic {

/** Convert the app's OpenAI-chat-shaped request to Anthropic Messages JSON. */
AJson makeMessagesRequest(const AJson& openAiRequest);

/** Convert a non-streaming Anthropic Messages response to chat.completion JSON. */
AJson toOpenAIResponse(const AJson& anthropicResponse);

/** Convert named Anthropic SSE payloads to OpenAI-compatible streaming chunks. */
class EventConverter {
public:
    std::optional<AJson> consume(const AJson& event);
    void finish() const;

private:
    AString mId;
    AString mModel;
    int64_t mInputTokens = 0;
    int64_t mOutputTokens = 0;
    int64_t mCacheReadTokens = 0;
    int64_t mCacheCreationTokens = 0;
    int64_t mNextToolIndex = 0;
    std::unordered_map<int64_t, int64_t> mToolIndexByBlock;
    std::unordered_map<int64_t, AString> mToolJsonByBlock;
    std::unordered_map<int64_t, bool> mToolHasInitialInput;
    std::unordered_map<int64_t, bool> mOpenBlocks;
    AJson::Array mContent;
    bool mStarted = false;
    bool mStopped = false;
    bool mFinishedChoice = false;
};

} // namespace util::provider::anthropic
