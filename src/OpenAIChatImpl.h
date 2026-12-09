#pragma once
#include "IOpenAIChat.h"

/**
 * @brief Concrete implementation of IOpenAIChat that communicates with
 *        an explicitly selected OpenAI Chat or Anthropic Messages API endpoint.
 */
struct OpenAIChatImpl: IOpenAIChat {
    _<StreamingResponse> chatStreaming(Params params, IOpenAIChat::Session messages) override;

    AFuture<std::valarray<double>> embedding(Params params, AString input) override;

    AFuture<AudioTranscription> transcribeAudio(AByteBufferView audio, AStringView format) override;

    static AFuture<AJson> makeHttpRequest(Endpoint endpoint, std::string query, std::string_view sessionId);

private:
    static AJson makeQueryString(Params params, const IOpenAIChat::Session& messages);
};
