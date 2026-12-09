//
// Created by alex2772 on 5/9/26.
//

#include "IOpenAIChat.h"

#include "AUI/Util/ARandom.h"

#include <range/v3/view/zip.hpp>

AJson AJsonConv<IOpenAIChat::Session>::toJson(const IOpenAIChat::Session& v) {
    AJson::Array result;
    AMap<AString, AString> toolNames;
    const auto open = "<{}>"_format(IOpenAIChat::EMBEDDING_TAG);
    const auto close = "</{}>"_format(IOpenAIChat::EMBEDDING_TAG);
    for (const auto& message : v) {
        for (const auto& call : message.tool_calls) {
            if (!call.id.empty() && !call.function.name.empty()) {
                toolNames[call.id] = call.function.name;
            }
        }
        auto json = aui::to_json(message);
        if (message.role == IOpenAIChat::Message::Role::TOOL && message.name.empty()) {
            if (auto name = toolNames.contains(message.tool_call_id)) {
                json["name"] = name->second;
            }
        }
        std::string_view content = message.content;
        AJson::Array parts;
        while (!content.empty()) {
            const auto begin = content.find(open);
            const auto end = begin == std::string_view::npos ? std::string_view::npos : content.find(close, begin + open.size());
            if (end == std::string_view::npos) {
                parts << AJson::Object { { "type", "text" }, { "text", AString(content) } };
                break;
            }
            if (begin != 0) {
                parts << AJson::Object { { "type", "text" }, { "text", AString(content.substr(0, begin)) } };
            }
            parts << AJson::Object {
                { "type", "image_url" },
                { "image_url",
                  AJson::Object { { "url", AString(content.substr(begin + open.size(), end - begin - open.size())) } } },
            };
            content.remove_prefix(end + close.size());
        }
        if (parts.size() > 1 || (!parts.empty() && parts[0]["type"].asString() == "image_url")) {
            json["content"] = std::move(parts);
        }
        result << std::move(json);
    }
    return result;
}

void AJsonConv<IOpenAIChat::Session, void>::fromJson(AJson json, IOpenAIChat::Session& dst) {
    dst.resize(json.asArray().size());
    for (const auto&[in, out] : ranges::views::zip(json.asArray(), dst)) {
        aui::from_json(in, out);
    }
}

AString IOpenAIChat::stripImageEmbeddings(AStringView text) {
    AString out;
    const auto open = "<{}>"_format(EMBEDDING_TAG);
    const auto close = "</{}>"_format(EMBEDDING_TAG);
    std::string_view remaining = text;
    for (;;) {
        const auto begin = remaining.find(open);
        out += remaining.substr(0, begin);
        if (begin == std::string_view::npos) {
            return out;
        }
        out += "[image]";
        const auto end = remaining.find(close, begin + open.size());
        if (end == std::string_view::npos) {
            return out;
        }
        remaining.remove_prefix(end + close.size());
    }
}

AJson AJsonConv<IOpenAIChat::Message::ToolCall>::toJson(const IOpenAIChat::Message::ToolCall& value) {
    AJson json = AJson::Object {
        { "id", static_cast<const AString&>(value.id) },
        { "type", value.type.empty() ? AString("function") : AString(value.type) },
        { "function", aui::to_json(value.function) },
    };
    if (!value.extra_content.isEmpty() && !value.extra_content.isNull())
        json["extra_content"] = value.extra_content;
    return json;
}

void AJsonConv<IOpenAIChat::Message::ToolCall>::fromJson(const AJson& json, IOpenAIChat::Message::ToolCall& value) {
    value = {};
    value.id = json["id"].asStringOpt().valueOr("");
    value.type = json["type"].asStringOpt().valueOr("");
    const auto index = json["index"].asLongIntOpt().valueOr(0);
    if (index < 0 || index >= 1024) {
        throw AException("LLM tool call index is outside the supported range");
    }
    value.index = static_cast<int>(index);
    value.extra_content = json["extra_content"];
    if (json["function"].isObject()) {
        aui::from_json(json["function"], value.function);
    }
}

AJson AJsonConv<IOpenAIChat::Message>::toJson(const IOpenAIChat::Message& value) {
    AJson json = AJson::Object {
        { "role", aui::to_json(value.role) },
        { "content", static_cast<const AString&>(value.content) },
    };
    if (!value.name.empty())
        json["name"] = static_cast<const AString&>(value.name);
    if (!value.reasoning.empty())
        json["reasoning"] = static_cast<const AString&>(value.reasoning);
    if (!value.reasoning_content.empty())
        json["reasoning_content"] = static_cast<const AString&>(value.reasoning_content);
    if (!value.tool_call_id.empty())
        json["tool_call_id"] = static_cast<const AString&>(value.tool_call_id);
    if (!value.tool_calls.empty())
        json["tool_calls"] = aui::to_json(value.tool_calls);
    if (!value.extra_content.isEmpty() && !value.extra_content.isNull())
        json["extra_content"] = value.extra_content;
    return json;
}

void AJsonConv<IOpenAIChat::Message>::fromJson(const AJson& json, IOpenAIChat::Message& value) {
    value = {};
    if (json["role"].isString())
        aui::from_json(json["role"], value.role);
    value.content = json["content"].asStringOpt().valueOr("");
    if (json["content"].isArray()) {
        for (const auto& part : json["content"].asArray()) {
            const auto type = part["type"].asStringOpt().valueOr("");
            if (type == "text")
                value.content += part["text"].asStringOpt().valueOr("");
            if (type == "image_url") {
                value.content += "<{}>{}</{}>"_format(
                    IOpenAIChat::EMBEDDING_TAG, part["image_url"]["url"].asStringOpt().valueOr(""), IOpenAIChat::EMBEDDING_TAG);
            }
        }
    }
    value.name = json["name"].asStringOpt().valueOr("");
    value.reasoning = json["reasoning"].asStringOpt().valueOr("");
    value.reasoning_content = json["reasoning_content"].asStringOpt().valueOr("");
    value.tool_call_id = json["tool_call_id"].asStringOpt().valueOr("");
    value.extra_content = json["extra_content"];
    if (json["tool_calls"].isArray())
        aui::from_json(json["tool_calls"], value.tool_calls);
}

AString IOpenAIChat::Session::nextSessionId() {
    static ARandom r;
    return r.nextUuid().toString();
}

AFuture<IOpenAIChat::Response> IOpenAIChat::chat(Params params, IOpenAIChat::Session messages) {
    auto streaming = chatStreaming(std::move(params), std::move(messages));
    co_await streaming->completed;
    co_return *streaming->response;
}

void AJsonConv<IOpenAIChat::Response::Usage, void>::fromJson(const AJson& v, IOpenAIChat::Response::Usage& dst) {
    aui::zero(dst);
    if (!v.isObject()) {
        // OpenAI-compatible endpoints (e.g. gpt-4o-mini) send `"usage": null` in every streaming chunk but
        // the last one. The OPTIONAL field flag only covers a missing key, not an explicit null.
        return;
    }
    dst.prompt_tokens = v["prompt_tokens"].asLongIntOpt().valueOr(0);
    dst.completion_tokens = v["completion_tokens"].asLongIntOpt().valueOr(0);
    dst.total_tokens = v["total_tokens"].asLongIntOpt().valueOr(0);
    dst.prompt_cache_hit_tokens = v["prompt_cache_hit_tokens"].asLongIntOpt()
        .valueOr([&]() -> int64_t {
            auto promptTokenDetails = v["prompt_tokens_details"].asObjectOpt();
            if (!promptTokenDetails) {
                return -1;
            }
            return (*promptTokenDetails)["cached_tokens"].asLongIntOpt().valueOr(-1); // openrouter
        });
    if (dst.prompt_cache_hit_tokens < 0) {
        dst.prompt_cache_hit_tokens = 0;
    } else {
        dst.prompt_cache_miss_tokens = v["prompt_cache_miss_tokens"].asLongIntOpt() // deepseek
            .valueOr(dst.prompt_tokens - dst.prompt_cache_hit_tokens); // openrouter
    }
}

AJson AJsonConv<IOpenAIChat::Response::Usage, void>::toJson(const IOpenAIChat::Response::Usage& from) {
    AJson dst;
    dst["prompt_tokens"] = from.prompt_tokens;
    dst["completion_tokens"] = from.completion_tokens;
    dst["total_tokens"] = from.total_tokens;
    if (from.prompt_cache_hit_tokens > 0 || from.prompt_cache_miss_tokens > 0) {
        dst["prompt_cache_miss_tokens"] = from.prompt_cache_miss_tokens;
        dst["prompt_cache_hit_tokens"] = from.prompt_cache_hit_tokens;
    }
    return dst;
}
