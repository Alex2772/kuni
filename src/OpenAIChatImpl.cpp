//
// Created by alex2772 on 2/27/26.
//

#include "OpenAIChatImpl.h"

#include <chrono>
#include <optional>
#include <random>
#include <range/v3/algorithm/generate.hpp>
#include <range/v3/range/conversion.hpp>
#include <range/v3/view.hpp>

#include "AUI/Curl/ACurl.h"
#include "AUI/Curl/AFormMultipart.h"
#include "AUI/IO/AFileOutputStream.h"
#include "AUI/Image/jpg/JpgImageLoader.h"
#include "AUI/Json/Conversion.h"
#include "AUI/Logging/ALogger.h"
#include "AUI/Reflect/AEnumerate.h"
#include "AUI/Util/kAUI.h"
#include "config.h"
#include "AUI/IO/AByteBufferInputStream.h"
#include "AUI/Util/ATokenizer.h"
#include "util/openai_streaming.h"
#include "util/timeouts.h"
#include "util/tui_streaming.h"

static constexpr auto LOG_TAG = "OpenAIChat";

using namespace std::chrono_literals;


AJson OpenAIChatImpl::makeQueryString(Params params, const IOpenAIChat::Session& messages) {
    ALOG_TRACE(LOG_TAG) << "makeQueryString";
    AUI_ASSERT(!messages.sessionId.empty());
    AJson json {
        {
          "messages",
          aui::to_json(messages),
        },
        { "max_tokens", params.maxOutputTokens },   // hopefully helps with stuck prediction (infinite reasoning)
        { "stream", false },
        { "use_context", false },
        { "include_sources", true },
        { "model", params.config.model },
        { "tools", params.tools },
        { "session_id", messages.sessionId },
    };

    if (params.temperature) {
        json["temperature"] = *params.temperature;
    }
    if (config().llmTopP) {
        json["top_p"] = *config().llmTopP;
    }
    if (config().llmTopK) {
        json["top_k"] = *config().llmTopK;
    }
    if (config().llmMinP) {
        json["min_p"] = *config().llmMinP;
    }
    if (config().llmPresencePenalty) {
        json["presence_penalty"] = *config().llmPresencePenalty;
    }
    if (config().llmRepetitionPenalty) {
        json["repeat_penalty"] = *config().llmRepetitionPenalty;
    }
    if (params.seed) {
        json["seed"] = *params.seed;
    }
    if (params.reasoningEffort) {
        json["reasoning_effort"] = params.reasoningEffort->replacedAll("off", "none");
    }
    if (params.responseFormat) {
        json["response_format"] = std::move(*params.responseFormat);
    }
    return json;
}

AFuture<AJson> OpenAIChatImpl::makeHttpRequest(Endpoint endpoint, std::string query, std::string_view sessionId) {
    ALOG_TRACE(LOG_TAG) << "Query: " << query;
    AVector<AString> headers = {"Content-Type: application/json", "x-session-id: {}"_format(sessionId) };
    if (!endpoint.bearerKey.empty()) {
        headers << "Authorization: Bearer {}"_format(endpoint.bearerKey);
    }

    tryAgain:
    auto response = AJson::fromBuffer((co_await ACurl::Builder(endpoint.baseUrl + "chat/completions")
                                           .withMethod(ACurl::Method::HTTP_POST)
                                           .withTimeout(config().requestTimeoutSecs)
                                           .withHeaders(headers)
                                           .withBody(query)
                                           .runAsync()
                                           .withTimeout(timeouts::LLM_INFERENCE))
                                          .body);

    if (response.contains("error")) {
        auto message = AJson::toString(response["error"]);
        if (message.contains("model failed to load, this may be due to resource limitations or an internal error")) {
            // if vram is VERY low, ollama even fails to unload the previous model.
            // in ollama_setup.sh, we set OLLAMA_KEEP_ALIVE=1m, so we will just wait the ollama to unload the model,
            // then try again.
            ALogger::warn(LOG_TAG) << "Ollama model failed to load, wait and retry...";
            co_await AThread::asyncSleep(1min / 2);
            goto tryAgain;
        }
        throw AException("Ollama error: " + message);
    }
    co_return response;
}


_<IOpenAIChat::StreamingResponse> OpenAIChatImpl::chatStreaming(Params params, IOpenAIChat::Session messages) {
    messages.insert(messages.begin(), {Message::Role::SYSTEM_PROMPT, params.systemPrompt});

    if (messages.isTooLarge()) {
        throw AException("context is too large");
    }

    AString query = [&] {
        auto json = makeQueryString(params, messages);
        json["stream"] = true;
        json["stream_options"] = AJson::Object {{ "include_usage", true }};
        return AJson::toString(json);
    }();
    AFileOutputStream("last_query.json") << query.toStdString();
    static const auto logsDir = APath("logs");
    logsDir.makeDirs();
    const auto now = std::chrono::system_clock::now();
    AFileOutputStream(logsDir / "{}.0query.json"_format(now)) << query.toStdString();

    ALOG_TRACE(LOG_TAG) << "QueryStreaming: " << query;
    auto result = _new<IOpenAIChat::StreamingResponse>();
    {
        auto out = result->response.writeScope();
        out->prompt_tokens_details = nullptr;
        out->cost_details = nullptr;
    }

    // Subscribe to response changes and print incrementally to the TUI.
    auto printer = std::make_shared<TuiStreamingPrinter>();
    AObject::connect(result->response.changed, AObject::GENERIC_OBSERVER,
                     [printer, weak = result.weak()] {
                         if (auto s = weak.lock()) {
                             printer->update(*s->response);
                         }
                     });

    result->completed =
        [](AString query, _<StreamingResponse> result, Params params, _<TuiStreamingPrinter> printer, std::chrono::system_clock::time_point now, AString sessionId)
        -> AFuture<> {
        const auto caller = AThread::current();
        auto processJson = [=](AJson json) {
            caller->enqueue([=, json = std::move(json)] {
                auto chunk = aui::from_json<util::openai_streaming::StreamingChunk>(json);
                auto out = result->response.writeScope();
                out->id = chunk.id;
                out->created = chunk.created;
                out->model = chunk.model;
                out->system_fingerprint = chunk.system_fingerprint;
                if (json.contains("usage") && json["usage"].isObject()) {
                    out->usage = std::move(chunk.usage);
                }
                chunk.collectTo(out->choices);
            });
        };

        AByteBuffer jsonTempBuffer;
        auto parseBuffer = [&, processJson] {
            while (!jsonTempBuffer.empty()) {
                ATokenizer tokenizer(std::make_unique<AByteBufferInputStream>(jsonTempBuffer));
                AString command = tokenizer.readStringWhile([](char c) {
                    return c != '{' && c != '\n';
                });
                if (command.startsWith("data: [DONE]")) {
                    break;
                }
                AUI_DEFER {
                    const auto end = AStringView(jsonTempBuffer.data(), jsonTempBuffer.size()).find("\n\n");
                    const auto at = end == std::string::npos ? jsonTempBuffer.end() : jsonTempBuffer.begin() + end + 2;
                    jsonTempBuffer.erase(jsonTempBuffer.begin(), at);
                };

                if (!command.startsWith("data:")) {
                    continue;
                }

                auto json = AJson::fromBuffer(jsonTempBuffer.slice(command.bytes().length()));
                processJson(std::move(json));

            }
        };

        AUI_ASSERT(!sessionId.empty());
        AVector<AString> headers = {"Content-Type: application/json", "x-session-id: {}"_format(sessionId) };
        if (!params.config.endpoint.bearerKey.empty()) {
            headers << "Authorization: Bearer {}"_format(params.config.endpoint.bearerKey);
        }
        auto httpResponse = co_await ACurl::Builder(params.config.endpoint.baseUrl + "chat/completions")
                                               .withMethod(ACurl::Method::HTTP_POST)
                                               .withTimeout(config().requestTimeoutSecs)
                                               .withHeaders(std::move(headers))
                                               .withBody(query.toStdString())
                                               .withWriteCallback([&parseBuffer, &jsonTempBuffer](AByteBufferView buffer) -> size_t {
                                                   ALOG_TRACE(LOG_TAG) << "QueryStreaming piece " << buffer.toStdStringView();
                                                   jsonTempBuffer << buffer;
                                                   try {
                                                       parseBuffer();
                                                   } catch (const AJsonException& e) {
                                                       // "unexpected" eof, parse later
                                                   }
                                                   return buffer.size();
                                               })
                                               .runAsync();
        if (httpResponse.code != ACurl::ResponseCode::HTTP_200_OK) {
            ALogger::warn(LOG_TAG) << "chatStreaming: status=" << httpResponse.code;
        }
        // finalize
        parseBuffer();

        // ensure we delivered all events before finishing the coroutine.
#if AUI_DEBUG
        AUI_ASSERT(AThread::current() == caller);
#endif
        AThread::processMessages();
        printer->finish();
        if (auto promptTokensDetails = result->response->prompt_tokens_details.asObjectOpt()) {
            if (auto cacheWriteTokens = (*promptTokensDetails)["cache_write_tokens"].asLongIntOpt()) {
                if (*cacheWriteTokens == 0) {
                    ALogger::warn(LOG_TAG) << "Response states that no tokens were written to cache! Provider: \"" << result->response->provider << "\"";
                }
            }
        }
        AFileOutputStream(logsDir / "{}.1response.json"_format(now)) << AJson::toString(aui::to_json(*result->response));
    }(std::move(query), result, std::move(params), std::move(printer), now, messages.sessionId);
    return result;
}

namespace {
AFuture<AJson> requestEmbeddings(EndpointAndModel model, AJson input, bool retryOnLoadFailure) {
    AVector<AString> headers = {"Content-Type: application/json"};
    if (!model.endpoint.bearerKey.empty()) {
        headers << "Authorization: Bearer {}"_format(model.endpoint.bearerKey);
    }
    tryAgain:
    auto response = AJson::fromBuffer((co_await ACurl::Builder(model.endpoint.baseUrl + "embeddings")
                                           .withMethod(ACurl::Method::HTTP_POST)
                                           .withTimeout(config().requestTimeoutSecs)
                                           .withHeaders(headers)
                                           .withBody(AJson::toString(AJson::Object{
                                               {"model", model.model},
                                               {"input", input},
                                           }))
                                           .runAsync())
                                          .body);
    if (response.contains("error")) {
        auto message = AJson::toString(response["error"]);
        if (retryOnLoadFailure &&
            message.contains("model failed to load, this may be due to resource limitations or an internal error")) {
            // if vram is VERY low, ollama even fails to unload the previous model.
            // in ollama_setup.sh, we set OLLAMA_KEEP_ALIVE=1m, so we will just wait the ollama to unload the model,
            // then try again.
            ALogger::warn(LOG_TAG) << "Ollama model failed to load, wait and retry...";
            co_await AThread::asyncSleep(1min / 2);
            goto tryAgain;
        }
        throw AException("Ollama error: {}"_format(message));
    }
    co_return response;
}

std::valarray<double> readEmbedding(const AJson& value) {
    const auto& array = value.asArray();
    std::valarray result(0.0, array.size());
    for (const auto& [i, v]: array | ranges::view::enumerate) {
        result[i] = v.asNumber();
    }
    return result;
}
}  // namespace

AFuture<std::valarray<double>> OpenAIChatImpl::embedding(Params params, AString input) {
    ALOG_TRACE(LOG_TAG) << "embedding";
    if (input.empty()) {
        input = " ";
    }
    auto response = co_await requestEmbeddings(std::move(params.config), AJson(std::move(input)), true);
    co_return readEmbedding(response["data"][0]["embedding"]);
}

AFuture<AVector<std::valarray<double>>> OpenAIChatImpl::embeddings(Params params, AVector<AString> inputs) {
    if (inputs.empty()) {
        co_return AVector<std::valarray<double>> {};
    }
    AJson::Array texts;
    for (auto& input : inputs) {
        texts << AJson(input.empty() ? AString(" ") : std::move(input));
    }
    auto response = co_await requestEmbeddings(std::move(params.config), AJson(std::move(texts)), false);
    AVector<std::valarray<double>> vectors(inputs.size());
    const auto& data = response["data"].asArray();
    if (data.size() != vectors.size()) {
        throw AException("Embedding response has an unexpected number of vectors");
    }
    for (const auto& item : data) {
        const auto index = aui::from_json<std::int64_t>(item["index"]);
        if (index < 0 || std::size_t(index) >= vectors.size() || vectors[index].size() != 0) {
            throw AException("Invalid embedding index");
        }
        vectors[index] = readEmbedding(item["embedding"]);
        if (vectors[index].size() == 0) {
            throw AException("Empty embedding in batch");
        }
    }
    co_return vectors;
}

AFuture<IOpenAIChat::AudioTranscription> OpenAIChatImpl::transcribeAudio(AByteBufferView audio, AStringView format) {
    ALOG_TRACE(LOG_TAG) << "transcribeAudio: " << audio.size() << " bytes, format=" << format;
    const auto& cfg = config().llmAudioToText;

    AFormMultipart form;
    form["model"] = { .value = AString(cfg.model) };
    form["file"] = { .value = _new<AByteBufferInputStream>(audio), .filename = "audio.{}"_format(format), .mimeType = "audio/{}"_format(format) };
    form["response_format"] = { .value = AString("verbose_json") };

    AVector<AString> headers;
    if (!cfg.endpoint.bearerKey.empty()) {
        headers << "Authorization: Bearer {}"_format(cfg.endpoint.bearerKey);
    }

    auto response = co_await ACurl::Builder(cfg.endpoint.baseUrl + "audio/transcriptions")
                        .withMethod(ACurl::Method::HTTP_POST)
                        .withHeaders(std::move(headers))
                        .withMultipart(form)
                        .withTimeout(config().requestTimeoutSecs)
                        .runAsync();

    if (response.code != ACurl::ResponseCode::HTTP_200_OK) {
        throw AException("transcribeAudio: HTTP {}: {}"_format(int(response.code), AString::fromUtf8(response.body)));
    }

    co_return aui::from_json<AudioTranscription>(AJson::fromBuffer(response.body));
}
