#include "ProviderAnthropic.h"

#include <cmath>
#include <string_view>

namespace util::provider::anthropic {
namespace {

AString requiredString(const AJson& value, AStringView field) {
    if (!value.isString() || value.asString().empty())
        throw AException("Anthropic Messages request requires a non-empty {}"_format(field));
    return value.asString();
}

int64_t boundedIndex(const AJson& value, AStringView description) {
    const auto index = value.asLongIntOpt().valueOr(-1);
    if (index < 0 || index >= 1024)
        throw AException("Anthropic {} index is outside the supported range"_format(description));
    return index;
}

AJson::Object makeTextBlock(AString text) {
    return { { "type", "text" }, { "text", std::move(text) } };
}

AJson imageBlock(AString url) {
    const std::string_view view(url);
    if (!view.starts_with("data:")) {
        if (!view.starts_with("https://") && !view.starts_with("http://"))
            throw AException("Anthropic image source must use an HTTP(S) URL or a base64 data URI");
        return AJson::Object {
            { "type", "image" },
            { "source", AJson::Object { { "type", "url" }, { "url", std::move(url) } } },
        };
    }

    const auto comma = view.find(',');
    if (comma == std::string_view::npos)
        throw AException("Anthropic image data URI is malformed");
    if (comma + 1 == view.size())
        throw AException("Anthropic image data URI cannot have empty data");
    auto mediaType = AString(view.substr(5, comma - 5));
    if (!mediaType.endsWith(";base64"))
        throw AException("Anthropic image data URI must use base64 encoding");
    mediaType = mediaType.substr(0, mediaType.size() - AStringView(";base64").size());
    if (mediaType == "image/jpg")
        mediaType = "image/jpeg";
    if (mediaType != "image/jpeg" && mediaType != "image/png" && mediaType != "image/gif" && mediaType != "image/webp")
        throw AException("Anthropic does not support image media type {}"_format(mediaType));

    return AJson::Object {
        { "type", "image" },
        { "source", AJson::Object {
              { "type", "base64" },
              { "media_type", std::move(mediaType) },
              { "data", AString(view.substr(comma + 1)) },
          } },
    };
}

void appendContentBlocks(AJson::Array& target, const AJson& content) {
    if (content.isEmpty() || content.isNull())
        return;
    if (content.isString()) {
        if (!content.asString().empty())
            target << AJson(makeTextBlock(content.asString()));
        return;
    }
    if (!content.isArray())
        throw AException("Anthropic message content must be text or an array of text/image blocks");
    for (const auto& block : content.asArray()) {
        const auto type = block["type"].asStringOpt().valueOr("");
        if (type == "text") {
            target << AJson(makeTextBlock(block["text"].asStringOpt().valueOr("")));
            continue;
        }
        if (type == "image_url") {
            target << imageBlock(requiredString(block["image_url"]["url"], "image_url.url"));
            continue;
        }
        throw AException("Anthropic adapter cannot convert OpenAI content block type '{}'"_format(type));
    }
}

void appendConversation(AJson::Array& messages, AString role, AJson block) {
    if (!messages.empty() && messages.back()["role"].asStringOpt().valueOr("") == role) {
        messages.back()["content"].asArray() << std::move(block);
        return;
    }
    messages << AJson::Object {
        { "role", std::move(role) },
        { "content", AJson::Array { std::move(block) } },
    };
}

AString finishReason(AStringView reason) {
    if (reason == "end_turn" || reason == "stop_sequence")
        return "stop";
    if (reason == "max_tokens")
        return "length";
    if (reason == "tool_use")
        return "tool_calls";
    if (reason.empty())
        return {};
    throw AException("Anthropic stop reason '{}' is not supported"_format(reason));
}

AJson usageJson(int64_t inputTokens, int64_t outputTokens, int64_t cacheReadTokens = 0, int64_t cacheCreationTokens = 0) {
    const auto promptTokens = inputTokens + cacheReadTokens + cacheCreationTokens;
    return AJson::Object {
        { "prompt_tokens", promptTokens },
        { "completion_tokens", outputTokens },
        { "total_tokens", promptTokens + outputTokens },
        { "prompt_cache_hit_tokens", cacheReadTokens },
        { "prompt_cache_miss_tokens", inputTokens + cacheCreationTokens },
    };
}

AJson makeChunkChoice(AJson delta, AJson finish = {}) {
    AJson::Object choice {
        { "index", 0 },
        { "delta", std::move(delta) },
    };
    if (!finish.isEmpty())
        choice["finish_reason"] = std::move(finish);
    return choice;
}

AJson makeChunk(AJson::Object fields = {}) {
    AJson chunk = std::move(fields);
    chunk["object"] = "chat.completion.chunk";
    if (!chunk["id"].isString())
        chunk["id"] = "";
    if (!chunk["model"].isString())
        chunk["model"] = "";
    chunk["choices"] = AJson::Array{};
    return chunk;
}

} // namespace

AJson makeMessagesRequest(const AJson& openAiRequest) {
    if (!openAiRequest.isObject())
        throw AException("OpenAI-chat request for Anthropic must be an object");
    if (!openAiRequest["messages"].isArray())
        throw AException("OpenAI-chat request for Anthropic must contain a messages array");

    AJson result = AJson::Object {
        { "model", requiredString(openAiRequest["model"], "model") },
        { "max_tokens", openAiRequest["max_tokens"] },
        { "messages", AJson::Array{} },
    };
    if (!result["max_tokens"].isLongInt() || result["max_tokens"].asLongInt() <= 0)
        throw AException("Anthropic Messages requires a positive max_tokens value");

    if (openAiRequest["stream"].isBool())
        result["stream"] = openAiRequest["stream"];
    for (const auto* field : { "temperature", "top_p" }) {
        if (!openAiRequest[field].isEmpty() && !openAiRequest[field].isNull())
            result[field] = openAiRequest[field];
    }
    if (openAiRequest["top_k"].isNumber()) {
        const auto topK = openAiRequest["top_k"].asNumber();
        if (!std::isfinite(topK) || topK < 0 || std::floor(topK) != topK || topK > 2147483647.0)
            throw AException("Anthropic top_k must be a non-negative integer");
        result["top_k"] = static_cast<int>(topK);
    }
    for (const auto* field : { "seed", "min_p", "presence_penalty", "repeat_penalty" }) {
        if (!openAiRequest[field].isEmpty() && !openAiRequest[field].isNull())
            throw AException("Anthropic Messages does not support OpenAI request parameter '{}'"_format(field));
    }

    AString systemText;
    for (const auto& message : openAiRequest["messages"].asArray()) {
        const auto role = message["role"].asStringOpt().valueOr("");
        if (role == "system") {
            if (!message["content"].isString())
                throw AException("Anthropic system messages support text only");
            if (!systemText.empty())
                systemText += "\n";
            systemText += message["content"].asString();
            continue;
        }

        auto& messages = result["messages"].asArray();
        if (role == "tool") {
            const auto toolUseId = requiredString(message["tool_call_id"], "tool_call_id");
            AJson::Array toolResultContent;
            appendContentBlocks(toolResultContent, message["content"]);
            AJson::Object toolResult {
                { "type", "tool_result" },
                { "tool_use_id", toolUseId },
            };
            if (toolResultContent.size() == 1 && toolResultContent.first()["type"].asStringOpt().valueOr("") == "text")
                toolResult["content"] = toolResultContent.first()["text"];
            else
                toolResult["content"] = std::move(toolResultContent);
            appendConversation(messages, "user", std::move(toolResult));
            continue;
        }
        if (role != "user" && role != "assistant")
            throw AException("Anthropic adapter does not support message role '{}'"_format(role));

        if (role == "assistant" && message["extra_content"].isObject() && message["extra_content"]["anthropic_content"].isArray()) {
            // Native content is the lossless source of truth for returned assistant turns,
            // including thinking signatures and the order of text/tool-use blocks.
            for (const auto& block : message["extra_content"]["anthropic_content"].asArray())
                appendConversation(messages, role, block);
            continue;
        }
        AJson::Array blocks;
        appendContentBlocks(blocks, message["content"]);
        if (role == "assistant" && message["tool_calls"].isArray()) {
            for (const auto& toolCall : message["tool_calls"].asArray()) {
                if (toolCall["type"].asStringOpt().valueOr("function") != "function")
                    throw AException("Anthropic adapter supports function tools only");
                auto argumentsText = toolCall["function"]["arguments"].asStringOpt().valueOr("");
                auto input = argumentsText.empty() ? AJson(AJson::Object{}) : AJson::fromString(argumentsText);
                if (!input.isObject())
                    throw AException("Anthropic tool arguments must decode to a JSON object");
                blocks << AJson::Object {
                    { "type", "tool_use" },
                    { "id", requiredString(toolCall["id"], "tool call id") },
                    { "name", requiredString(toolCall["function"]["name"], "tool function name") },
                    { "input", std::move(input) },
                };
            }
        } else if (role == "user" && message["tool_calls"].isArray() && !message["tool_calls"].asArray().empty()) {
            throw AException("Anthropic tool calls must be attached to an assistant message");
        }

        // Anthropic requires a content block array. Adjacent same-role messages are combined,
        // including multiple tool_result blocks after one assistant tool-use response.
        if (blocks.empty())
            blocks << AJson(makeTextBlock(""));
        for (auto& block : blocks)
            appendConversation(messages, role, std::move(block));
    }

    if (!systemText.empty())
        result["system"] = std::move(systemText);

    if (openAiRequest["tools"].isArray() && !openAiRequest["tools"].asArray().empty()) {
        AJson::Array tools;
        for (const auto& tool : openAiRequest["tools"].asArray()) {
            if (tool["type"].asStringOpt().valueOr("function") != "function")
                throw AException("Anthropic adapter supports function tools only");
            const auto& function = tool["function"];
            auto schema = function["parameters"];
            if (!schema.isObject())
                schema = AJson::Object { { "type", "object" }, { "properties", AJson::Object{} } };
            tools << AJson::Object {
                { "name", requiredString(function["name"], "tool function name") },
                { "description", function["description"].asStringOpt().valueOr("") },
                { "input_schema", std::move(schema) },
            };
        }
        result["tools"] = std::move(tools);
    }

    if (openAiRequest["stop"].isString())
        result["stop_sequences"] = AJson::Array { openAiRequest["stop"] };
    else if (openAiRequest["stop"].isArray())
        result["stop_sequences"] = openAiRequest["stop"];

    if (!openAiRequest["tool_choice"].isEmpty() && !openAiRequest["tool_choice"].isNull()) {
        const auto& choice = openAiRequest["tool_choice"];
        if (choice.isString()) {
            const auto type = choice.asString();
            if (type != "auto" && type != "required" && type != "none")
                throw AException("Unsupported Anthropic tool_choice");
            result["tool_choice"] = AJson::Object { { "type", type == "required" ? AString("any") : type } };
        } else if (choice["type"].asStringOpt().valueOr("") == "function") {
            result["tool_choice"] = AJson::Object {
                { "type", "tool" }, { "name", requiredString(choice["function"]["name"], "tool_choice function name") },
            };
        } else {
            throw AException("Unsupported Anthropic tool_choice");
        }
    }
    if (openAiRequest["parallel_tool_calls"].isBool()) {
        if (!result["tool_choice"].isObject())
            result["tool_choice"] = AJson::Object { { "type", "auto" } };
        result["tool_choice"]["disable_parallel_tool_use"] = !openAiRequest["parallel_tool_calls"].asBool();
    }
    for (const auto& [field, value] : openAiRequest.asObject()) {
        if (field == "messages" || field == "model" || field == "max_tokens" || field == "stream" || field == "tools" ||
            field == "temperature" || field == "top_p" || field == "top_k" || field == "stop" || field == "tool_choice" ||
            field == "parallel_tool_calls")
            continue;
        if (!value.isEmpty() && !value.isNull())
            throw AException("Anthropic adapter does not support OpenAI request parameter '{}'"_format(field));
    }

    return result;
}

AJson toOpenAIResponse(const AJson& anthropicResponse) {
    if (!anthropicResponse.isObject())
        throw AException("Anthropic Messages response must be an object");
    AJson::Object message {
        { "role", "assistant" },
        { "content", "" },
    };
    AJson::Array toolCalls;
    if (!anthropicResponse["content"].isArray())
        throw AException("Anthropic Messages response has no content array");
    for (const auto& block : anthropicResponse["content"].asArray()) {
        const auto type = block["type"].asStringOpt().valueOr("");
        if (type == "text") {
            message["content"] = AString(message["content"].asStringOpt().valueOr("") + block["text"].asStringOpt().valueOr(""));
        } else if (type == "thinking") {
            message["reasoning"] = AString(message["reasoning"].asStringOpt().valueOr("") + block["thinking"].asStringOpt().valueOr(""));
        } else if (type == "tool_use") {
            toolCalls << AJson::Object {
                { "index", static_cast<int64_t>(toolCalls.size()) },
                { "id", block["id"] },
                { "type", "function" },
                { "function", AJson::Object {
                      { "name", block["name"] },
                      { "arguments", AJson::toString(block["input"]) },
                  } },
            };
        } else if (type != "redacted_thinking") {
            throw AException("Anthropic response content type '{}' is not supported"_format(type));
        }
    }
    if (!toolCalls.empty())
        message["tool_calls"] = std::move(toolCalls);
    message["extra_content"] = AJson::Object { { "anthropic_content", anthropicResponse["content"] } };

    const auto finish = finishReason(anthropicResponse["stop_reason"].asStringOpt().valueOr(""));
    AJson result = AJson::Object {
        { "id", anthropicResponse["id"].asStringOpt().valueOr("") },
        { "object", "chat.completion" },
        { "created", 0 }, // The Messages API has no creation timestamp.
        { "model", anthropicResponse["model"].asStringOpt().valueOr("") },
        { "choices", AJson::Array { AJson::Object {
              { "index", 0 },
              { "message", std::move(message) },
              { "finish_reason", finish },
          } } },
    };
    const auto& usage = anthropicResponse["usage"];
    const auto inputTokens = usage["input_tokens"].asLongIntOpt().valueOr(0);
    const auto outputTokens = usage["output_tokens"].asLongIntOpt().valueOr(0);
    const auto cacheReadTokens = usage["cache_read_input_tokens"].asLongIntOpt().valueOr(0);
    const auto cacheCreationTokens = usage["cache_creation_input_tokens"].asLongIntOpt().valueOr(0);
    result["usage"] = usageJson(inputTokens, outputTokens, cacheReadTokens, cacheCreationTokens);
    return result;
}

std::optional<AJson> EventConverter::consume(const AJson& event) {
    if (!event.isObject())
        throw AException("Anthropic SSE event must contain a JSON object");
    const auto type = event["type"].asStringOpt().valueOr("");
    if (type == "error")
        throw AException("Anthropic stream error: {}"_format(AJson::toString(event["error"])));
    if (type == "ping")
        return std::nullopt;

    if (type == "message_start") {
        if (mStarted)
            throw AException("Anthropic stream contains more than one message_start");
        mStarted = true;
        const auto& message = event["message"];
        mId = message["id"].asStringOpt().valueOr("");
        mModel = message["model"].asStringOpt().valueOr("");
        const auto& usage = message["usage"];
        mInputTokens = usage["input_tokens"].asLongIntOpt().valueOr(0);
        mOutputTokens = usage["output_tokens"].asLongIntOpt().valueOr(0);
        mCacheReadTokens = usage["cache_read_input_tokens"].asLongIntOpt().valueOr(0);
        mCacheCreationTokens = usage["cache_creation_input_tokens"].asLongIntOpt().valueOr(0);
        auto chunk = makeChunk({
            { "id", mId },
            { "model", mModel },
            { "usage", usageJson(mInputTokens, mOutputTokens, mCacheReadTokens, mCacheCreationTokens) },
        });
        return chunk;
    }
    if (!mStarted || mStopped)
        throw AException("Anthropic stream event arrived outside an active message");

    if (type == "message_stop") {
        if (!mOpenBlocks.empty())
            throw AException("Anthropic message stopped with an incomplete content block");
        if (!mFinishedChoice)
            throw AException("Anthropic message stopped without a stop reason");
        mStopped = true;
        auto chunk = makeChunk({ { "id", mId }, { "model", mModel } });
        chunk["choices"] = AJson::Array { makeChunkChoice(AJson::Object {
            { "extra_content", AJson::Object { { "anthropic_content", mContent } } },
        }) };
        return chunk;
    }

    if (type == "content_block_stop") {
        const auto blockIndex = boundedIndex(event["index"], "content block");
        if (!mOpenBlocks.erase(blockIndex))
            throw AException("Anthropic stopped an unknown content block");
        if (auto found = mToolJsonByBlock.find(blockIndex); found != mToolJsonByBlock.end()) {
            auto input = AJson::fromString(found->second);
            if (!input.isObject())
                throw AException("Anthropic tool arguments must decode to a JSON object");
            mContent[blockIndex]["input"] = std::move(input);
        } else if (mToolIndexByBlock.contains(blockIndex) && !mToolHasInitialInput[blockIndex]) {
            auto chunk = makeChunk({ { "id", mId }, { "model", mModel } });
            chunk["choices"] = AJson::Array { makeChunkChoice(AJson::Object {
                { "tool_calls", AJson::Array { AJson::Object {
                      { "index", mToolIndexByBlock[blockIndex] },
                      { "function", AJson::Object { { "arguments", "{}" } } },
                  } } },
            }) };
            return chunk;
        }
        return std::nullopt;
    }

    if (type == "content_block_start") {
        const auto blockIndex = boundedIndex(event["index"], "content block");
        const auto& block = event["content_block"];
        if (static_cast<size_t>(blockIndex) != mContent.size())
            throw AException("Anthropic stream content block indices must be consecutive");
        const auto blockType = block["type"].asStringOpt().valueOr("");
        if (blockType != "text" && blockType != "thinking" && blockType != "redacted_thinking" && blockType != "tool_use")
            throw AException("Anthropic content block type '{}' is not supported"_format(blockType));
        mContent << block;
        mOpenBlocks.emplace(blockIndex, true);
        if (blockType != "tool_use") {
            auto chunk = makeChunk({ { "id", mId }, { "model", mModel } });
            AJson delta = AJson::Object{};
            if (blockType == "text")
                delta["content"] = block["text"].asStringOpt().valueOr("");
            if (blockType == "thinking")
                delta["reasoning"] = block["thinking"].asStringOpt().valueOr("");
            chunk["choices"] = AJson::Array { makeChunkChoice(std::move(delta)) };
            return chunk;
        }
        if (mNextToolIndex >= 1024)
            throw AException("Anthropic tool-call count exceeds the supported range");
        const auto toolIndex = mNextToolIndex++;
        mToolIndexByBlock.emplace(blockIndex, toolIndex);
        if (!block["input"].isObject())
            throw AException("Anthropic tool-use input must be a JSON object");
        const auto hasInitialInput = !block["input"].asObject().empty();
        mToolHasInitialInput.emplace(blockIndex, hasInitialInput);
        AJson::Object function { { "name", requiredString(block["name"], "tool-use name") } };
        if (hasInitialInput)
            function["arguments"] = AJson::toString(block["input"]);
        AJson delta = AJson::Object {
            { "tool_calls", AJson::Array { AJson::Object {
                  { "index", toolIndex },
                  { "id", requiredString(block["id"], "tool-use id") },
                  { "type", "function" },
                  { "function", std::move(function) },
              } } },
        };
        auto chunk = makeChunk({ { "id", mId }, { "model", mModel } });
        chunk["choices"] = AJson::Array { makeChunkChoice(std::move(delta)) };
        return chunk;
    }

    if (type == "content_block_delta") {
        const auto blockIndex = boundedIndex(event["index"], "content block");
        if (!mOpenBlocks.contains(blockIndex))
            throw AException("Anthropic delta targets an unknown or closed content block");
        const auto& delta = event["delta"];
        const auto deltaType = delta["type"].asStringOpt().valueOr("");
        const auto blockType = mContent[blockIndex]["type"].asStringOpt().valueOr("");
        AJson messageDelta = AJson::Object{};
        if (deltaType == "text_delta") {
            if (blockType != "text")
                throw AException("Anthropic text delta targets a non-text content block");
            messageDelta["content"] = delta["text"];
            mContent[blockIndex]["text"] = AString(mContent[blockIndex]["text"].asStringOpt().valueOr("") + delta["text"].asString());
        } else if (deltaType == "thinking_delta") {
            if (blockType != "thinking")
                throw AException("Anthropic thinking delta targets a non-thinking content block");
            messageDelta["reasoning"] = delta["thinking"];
            mContent[blockIndex]["thinking"] = AString(mContent[blockIndex]["thinking"].asStringOpt().valueOr("") + delta["thinking"].asString());
        } else if (deltaType == "input_json_delta") {
            const auto found = mToolIndexByBlock.find(blockIndex);
            if (found == mToolIndexByBlock.end())
                throw AException("Anthropic sent tool JSON for an unknown content block");
            if (mToolHasInitialInput[blockIndex])
                throw AException("Anthropic tool-use input cannot have both initial input and JSON deltas");
            messageDelta["tool_calls"] = AJson::Array { AJson::Object {
                { "index", found->second },
                { "function", AJson::Object { { "arguments", delta["partial_json"] } } },
            } };
            const auto partialJson = delta["partial_json"].asString();
            if (!partialJson.empty())
                mToolJsonByBlock[blockIndex] += partialJson;
        } else if (deltaType == "signature_delta") {
            if (blockType != "thinking")
                throw AException("Anthropic signature delta targets a non-thinking content block");
            mContent[blockIndex]["signature"] = AString(mContent[blockIndex]["signature"].asStringOpt().valueOr("") + delta["signature"].asString());
            return std::nullopt;
        } else {
            throw AException("Anthropic stream delta type '{}' is not supported"_format(deltaType));
        }
        auto chunk = makeChunk({ { "id", mId }, { "model", mModel } });
        chunk["choices"] = AJson::Array { makeChunkChoice(std::move(messageDelta)) };
        return chunk;
    }

    if (type == "message_delta") {
        const auto& delta = event["delta"];
        const auto stopReason = finishReason(delta["stop_reason"].asStringOpt().valueOr(""));
        if (event["usage"].isObject() && event["usage"]["output_tokens"].asLongIntOpt().hasValue()) {
            mOutputTokens = event["usage"]["output_tokens"].asLongIntOpt().valueOr(mOutputTokens);
        }
        AJson chunk = makeChunk({
            { "id", mId },
            { "model", mModel },
            { "usage", usageJson(mInputTokens, mOutputTokens, mCacheReadTokens, mCacheCreationTokens) },
        });
        if (!stopReason.empty() && !mFinishedChoice) {
            chunk["choices"] = AJson::Array { makeChunkChoice(AJson::Object{}, AJson(stopReason)) };
            mFinishedChoice = true;
        }
        return chunk;
    }

    throw AException("Anthropic stream event type '{}' is not supported"_format(type));
}

void EventConverter::finish() const {
    if (!mStopped)
        throw AException("Anthropic stream ended before message_stop");
}

} // namespace util::provider::anthropic
