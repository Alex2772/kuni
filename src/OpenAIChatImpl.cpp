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
#include "AUI/IO/AEOFException.h"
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
#include "util/tui_streaming.h"
#include "util/OpenAIEventDecoder.h"
#include "util/ProviderAnthropic.h"
#include "util/RetryPolicy.h"

static constexpr auto LOG_TAG = "OpenAIChat";

using namespace std::chrono_literals;

namespace {
bool usesAnthropicMessages(const Endpoint& endpoint) {
    if (endpoint.apiFormat == "anthropic_messages")
        return true;
    if (endpoint.apiFormat == "openai_chat")
        return false;
    throw AException("Unknown endpoint api_format '{}'"_format(endpoint.apiFormat));
}

AString chatRoute(const Endpoint& endpoint) {
    return usesAnthropicMessages(endpoint) ? AString("messages") : AString("chat/completions");
}

AVector<AString> requestHeaders(const Endpoint& endpoint, AStringView sessionId = {}, bool jsonBody = true) {
    AVector<AString> headers;
    if (jsonBody)
        headers << "Content-Type: application/json";
    if (!sessionId.empty())
        headers << "x-session-id: {}"_format(sessionId);
    if (usesAnthropicMessages(endpoint)) {
        headers << "anthropic-version: {}"_format(endpoint.anthropicVersion);
        if (!endpoint.bearerKey.empty())
            headers << "x-api-key: {}"_format(endpoint.bearerKey);
    } else if (!endpoint.bearerKey.empty()) {
        headers << "Authorization: Bearer {}"_format(endpoint.bearerKey);
    }
    return headers;
}

bool isTransportFailure(const AException& exception) {
    if (dynamic_cast<const ACurl::Exception*>(&exception))
        return true;
    if (exception.causedBy()) {
        try {
            std::rethrow_exception(exception.causedBy());
        } catch (const AException& nested) {
            return isTransportFailure(nested);
        } catch (...) {
        }
    }
    return false;
}

AFuture<AJson> requestJson(Endpoint endpoint, AString route, std::string query, AString sessionId = {}) {
    const auto headers = requestHeaders(endpoint, sessionId);
    util::RetryPolicy retry(config());
    for (size_t attempt = 0; attempt < retry.attempts; ++attempt) {
        ACurl::Response http {};
        std::exception_ptr transportFailure;
        try {
            http =
                co_await ACurl::Builder(endpoint.baseUrl + route)
                    .withMethod(ACurl::Method::HTTP_POST)
                    .withTimeout(config().requestTimeoutSecs)
                    .withHeaders(headers)
                    .withBody(query)
                    .runAsync();
        } catch (const AException& exception) {
            if (!isTransportFailure(exception))
                throw;
            transportFailure = std::current_exception();
        }
        const auto status = static_cast<int>(http.code);
        AJson json;
        bool modelLoadFailure = false;
        if (!transportFailure && status >= 200 && status < 300) {
            json = AJson::fromBuffer(http.body);
            modelLoadFailure =
                json.contains("error") && AJson::toString(json["error"]).contains("model failed to load");
        }
        if ((transportFailure || util::RetryPolicy::retryStatus(status) || modelLoadFailure) && attempt + 1 < retry.attempts) {
            ALogger::warn(LOG_TAG) << route << ": temporary failure, retry in " << retry.delay.count() << "s";
            co_await AThread::asyncSleep(retry.delay);
            retry.advance();
            continue;
        }
        if (transportFailure)
            std::rethrow_exception(transportFailure);
        if (status < 200 || status >= 300) {
            throw AException("LLM HTTP {}: {}"_format(status, AByteBufferView(http.body).toStdStringView().substr(0, 8192)));
        }
        if (json.contains("error"))
            throw AException("LLM error: {}"_format(AJson::toString(json["error"])));
        co_return json;
    }
    throw AException("LLM request attempts exhausted");
}
}   // namespace

AString IOpenAIChat::embedImage(AImageView image) {
    ALOG_TRACE(LOG_TAG) << "embedImage";
    AByteBuffer jpg;
    auto resized = image.resizedLinearDownscale({672, 672});
    JpgImageLoader::save(jpg, resized);
    // JpgImageLoader::save(AFileOutputStream("test.jpg"), resized);
    return "<{}>data:image/jpg;base64,{}</{}>"_format(EMBEDDING_TAG, jpg.toBase64String(), EMBEDDING_TAG);
}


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
        { "model", params.config.model },
    };
    // Session identity is carried by x-session-id; strict providers reject custom JSON fields.
    if (params.tools.isArray() && !params.tools.asArray().empty()) {
        json["tools"] = params.tools;
    }

    if (config().llmTemperature) {
        json["temperature"] = *config().llmTemperature;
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
    return json;
}

AFuture<AJson> OpenAIChatImpl::makeHttpRequest(Endpoint endpoint, std::string query, std::string_view sessionId) {
    ALOG_TRACE(LOG_TAG) << "Query: " << query;
    auto json = AJson::fromString(query);
    json.asObject().removeIf([](const auto& field) { return field.first == "session_id"; });
    const auto anthropic = usesAnthropicMessages(endpoint);
    const auto route = chatRoute(endpoint);
    if (anthropic)
        json = util::provider::anthropic::makeMessagesRequest(json);
    auto response = co_await requestJson(std::move(endpoint), route, AJson::toString(json), AString(sessionId));
    co_return anthropic ? util::provider::anthropic::toOpenAIResponse(response) : response;
}


_<IOpenAIChat::StreamingResponse> OpenAIChatImpl::chatStreaming(Params params, IOpenAIChat::Session messages) {
    messages.insert(messages.begin(), {Message::Role::SYSTEM_PROMPT, params.systemPrompt});
    AString query = [&] {
        auto json = makeQueryString(params, messages);
        json["stream"] = true;
        if (usesAnthropicMessages(params.config.endpoint))
            json = util::provider::anthropic::makeMessagesRequest(json);
        return AJson::toString(json);
    }();
    static const auto logsDir = APath("logs");
    const auto now = std::chrono::system_clock::now();
    if (config().fileLogsEnabled) {
        logsDir.makeDirs();
        AFileOutputStream("last_query.json") << query.toStdString();
        AFileOutputStream(logsDir / "{}.0query.json"_format(now)) << query.toStdString();
    }

    ALOG_TRACE(LOG_TAG) << "QueryStreaming: " << query;
    auto result = _new<IOpenAIChat::StreamingResponse>();

    // Subscribe to response changes and print incrementally to the TUI.
    auto printer = std::make_shared<TuiStreamingPrinter>(TuiStreamingPrinter::Options {
        .mode = *util::terminal::parseMode(config().tuiMode.bytes()),
        .showReasoning = config().tuiShowReasoning,
    });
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
        AUI_DEFER {
            AThread::processMessages();
            printer->finish();
        };
        auto processJson = [=](AJson json) {
            if (json.contains("error")) {
                throw AException("LLM stream error: {}"_format(AJson::toString(json["error"])));
            }
            auto chunk = aui::from_json<util::openai_streaming::StreamingChunk>(json);
            for (const auto& choice : chunk.choices) {
                if (choice.index < 0 || choice.index >= 1024) {
                    throw AException("LLM choice index is outside the supported range");
                }
            }
            const auto hasUsage = json["usage"].isObject();
            caller->enqueue([=, chunk = std::move(chunk)] {
                auto out = result->response.writeScope();
                if (!chunk.id.empty())
                    out->id = chunk.id;
                if (json.contains("created"))
                    out->created = chunk.created;
                if (!chunk.model.empty())
                    out->model = chunk.model;
                if (!chunk.system_fingerprint.empty())
                    out->system_fingerprint = chunk.system_fingerprint;
                if (hasUsage)
                    out->usage = chunk.usage;
                chunk.collectTo(out->choices);
            });
        };

        AUI_ASSERT(!sessionId.empty());
        const auto anthropic = usesAnthropicMessages(params.config.endpoint);
        const auto headers = requestHeaders(params.config.endpoint, sessionId);
        const auto route = chatRoute(params.config.endpoint);
        util::RetryPolicy retry(config());
        for (size_t attempt = 0; attempt < retry.attempts; ++attempt) {
            bool emitted = false;
            std::exception_ptr parseFailure;
            std::exception_ptr transportFailure;
            std::string errorBody;
            util::provider::anthropic::EventConverter anthropicEvents;
            util::OpenAIEventDecoder decoder([&](AJson json) {
                if (anthropic) {
                    auto chunk = anthropicEvents.consume(json);
                    if (!chunk)
                        return;
                    processJson(std::move(*chunk));
                } else {
                    processJson(std::move(json));
                }
                emitted = true;
            });
            ACurl::Response httpResponse {};
            try {
                httpResponse =
                    co_await ACurl::Builder(params.config.endpoint.baseUrl + route)
                        .withMethod(ACurl::Method::HTTP_POST)
                        .withTimeout(config().requestTimeoutSecs)
                        .withHeaders(headers)
                        .withBody(query.toStdString())
                        .withWriteCallback([&](ACurl& curl, AByteBufferView buffer) -> size_t {
                            const auto status = static_cast<int>(curl.getResponseCode());
                            if (status < 200 || status >= 300) {
                                errorBody.append(buffer.data(), std::min(buffer.size(), size_t(8192) - errorBody.size()));
                                return buffer.size();
                            }
                            if (parseFailure)
                                throw AEOFException();
                            try {
                                decoder.feed(buffer.toStdStringView());
                            } catch (...) {
                                parseFailure = std::current_exception();
                                // AUI interprets a zero callback result as pause; this exception aborts the transfer.
                                throw AEOFException();
                            }
                            return buffer.size();
                        })
                        .runAsync();
            } catch (const AException& exception) {
                if (!isTransportFailure(exception))
                    throw;
                transportFailure = std::current_exception();
            }
            if (parseFailure)
                std::rethrow_exception(parseFailure);
            const auto status = static_cast<int>(httpResponse.code);
            if ((transportFailure || util::RetryPolicy::retryStatus(status)) && !emitted && attempt + 1 < retry.attempts) {
                ALogger::warn(LOG_TAG)
                    << "chatStreaming: temporary failure (HTTP " << status << "), retry in " << retry.delay.count() << "s";
                co_await AThread::asyncSleep(retry.delay);
                retry.advance();
                continue;
            }
            if (transportFailure)
                std::rethrow_exception(transportFailure);
            if (status < 200 || status >= 300) {
                throw AException("LLM HTTP {}: {}"_format(status, errorBody));
            }
            decoder.finish();
            if (anthropic)
                anthropicEvents.finish();
            if (!emitted)
                throw AException("LLM stream returned no events");
            break;
        }

        // ensure we delivered all events before finishing the coroutine.
#if AUI_DEBUG
        AUI_ASSERT(AThread::current() == caller);
#endif
        AThread::processMessages();
        if (auto promptTokensDetails = result->response->prompt_tokens_details.asObjectOpt()) {
            if (auto cacheWriteTokens = (*promptTokensDetails)["cache_write_tokens"].asLongIntOpt()) {
                if (*cacheWriteTokens == 0) {
                    ALogger::warn(LOG_TAG) << "Response states that no tokens were written to cache! Provider: \"" << result->response->provider << "\"";
                }
            }
        }
        if (config().fileLogsEnabled) {
            logsDir.makeDirs();
            AFileOutputStream(logsDir / "{}.1response.json"_format(now)) << AJson::toString(aui::to_json(*result->response));
        }
    }(std::move(query), result, std::move(params), std::move(printer), now, messages.sessionId);
    return result;
}

AFuture<std::valarray<double>> OpenAIChatImpl::embedding(Params params, AString input) {
    ALOG_TRACE(LOG_TAG) << "embedding";
    if (usesAnthropicMessages(params.config.endpoint))
        throw AException("Anthropic Messages has no embeddings route; configure an openai_chat embedding endpoint");
    input = IOpenAIChat::stripImageEmbeddings(input);
    if (input.empty()) {
        input = " ";
    }
    auto response = co_await requestJson(
        params.config.endpoint,
        "embeddings",
        AJson::toString(AJson::Object {
          { "model", params.config.model },
          { "input", input },
        }));

    const auto& array = response["data"][0]["embedding"].asArray();

    std::valarray result(0.0, array.size());
    for (const auto& [i, v]: array | ranges::view::enumerate) {
        result[i] = v.asNumber();
    }
    co_return result;
}

AFuture<IOpenAIChat::AudioTranscription> OpenAIChatImpl::transcribeAudio(AByteBufferView audio, AStringView format) {
    ALOG_TRACE(LOG_TAG) << "transcribeAudio: " << audio.size() << " bytes, format=" << format;
    const auto& cfg = config().llmAudioToText;
    if (usesAnthropicMessages(cfg.endpoint))
        throw AException("Anthropic Messages has no audio/transcriptions route; configure an openai_chat hearing endpoint");

    AFormMultipart form;
    form["model"] = { .value = AString(cfg.model) };
    form["file"] = { .value = _new<AByteBufferInputStream>(audio), .filename = "audio.{}"_format(format), .mimeType = "audio/{}"_format(format) };
    form["response_format"] = { .value = AString("verbose_json") };

    auto headers = requestHeaders(cfg.endpoint, {}, false);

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
