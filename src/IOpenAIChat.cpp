//
// Created by alex2772 on 5/9/26.
//

#include "IOpenAIChat.h"

#include "AUI/Image/jpg/JpgImageLoader.h"
#include "AUI/Util/ARandom.h"

#include <range/v3/view/zip.hpp>
#include <range/v3/numeric/accumulate.hpp>
#include <range/v3/view/transform.hpp>

static constexpr auto MAX_REQUEST_LENGTH = 400'000; // ~128k tokens

static constexpr auto LOG_TAG = "IOpenAIChat";

AJson AJsonConv<IOpenAIChat::Session>::toJson(const IOpenAIChat::Session& v) {
    AJson::Array result;
    for (const auto& message: v) {
        // reverse engineered from vscode copilot plugin
        if (message.content.contains("</{}>"_format(IOpenAIChat::EMBEDDING_TAG))) {
            auto content = std::string_view(message.content);
            auto append = [&](const IOpenAIChat::Message& msg) {
                if (msg.content.empty()) {
                    return;
                }
                result << aui::to_json(msg);
            };
            for (;;) {
                auto tagPos = content.find("<{}>"_format(IOpenAIChat::EMBEDDING_TAG));
                append(IOpenAIChat::Message{
                    .role = message.role,
                    .content = content.substr(0, tagPos),
                });
                if (tagPos == std::string::npos) {
                    break;
                }
                content = content.substr(tagPos);
                content = content.substr(content.find(">") + 1);
                auto body = content.substr(0, content.find("</{}>"_format(IOpenAIChat::EMBEDDING_TAG)));
                append(IOpenAIChat::Message{
                    .role = message.role,
                    .content = "<attachments>",
                });
                result << AJson::Object{
                    {"role", aui::to_json(message.role)},
                    {"content",
                     AJson::Array{
                         AJson::Object{{"type", "image_url"}, {"image_url", body}},
                     }},
                };
                append(IOpenAIChat::Message{
                    .role = message.role,
                    .content = "</attachments>",
                });
                content = content.substr(body.length());
                content = content.substr(content.find(">") + 1);
            }
            continue;
        }
        auto encoded = aui::to_json(message);
        if (message.role == IOpenAIChat::Message::Role::ASSISTANT && message.content.empty() &&
            message.tool_calls.empty() && !message.reasoning_content.empty()) {
            encoded.asObject().removeIf([](const auto& field) { return field.first == "tool_calls"; });
        }
        result << std::move(encoded);
    }
    return result;
}

void AJsonConv<IOpenAIChat::Session, void>::fromJson(AJson json, IOpenAIChat::Session& dst) {
    dst.resize(json.asArray().size());
    for (const auto&[in, out] : ranges::views::zip(json.asArray(), dst)) {
        // for better compat
        if (in["tool_calls"].isArray()) {
            aui::from_json(in["tool_calls"], out.tool_calls);
        }
        // without the role every message of a parsed session looks like an assistant's; whatever sorts the
        // conversation by role (the diary injection skips system prompts) then works on a wrong picture
        if (in["role"].isString()) {
            out.role = aui::from_json<IOpenAIChat::Message::Role>(in["role"]);
        }
        out.tool_call_id = in["tool_call_id"].asStringOpt().valueOr("");
        out.reasoning = in["reasoning"].asStringOpt().valueOr("");
        out.reasoning_content  = in["reasoning_content"].asStringOpt().valueOr("");
        out.content  = in["content"].asStringOpt().valueOr("");
    }
}

AString IOpenAIChat::embedImage(AImageView image) {
    ALOG_TRACE(LOG_TAG) << "embedImage";
    AByteBuffer jpg;
    auto resized = image.resizedLinearDownscale({672, 672 * float(image.height()) / float(image.width())});
    JpgImageLoader::save(jpg, resized);
    // JpgImageLoader::save(AFileOutputStream("test.jpg"), resized);
    return embedBinary("image/jpg", jpg);
}

AString IOpenAIChat::embedBinary(AStringView mimeType, AByteBufferView data) {
    ALOG_TRACE(LOG_TAG) << "embedBinary";
    return "<{}>data:{};base64,{}</{}>"_format(EMBEDDING_TAG, mimeType, data.toBase64String(), EMBEDDING_TAG);
}

bool IOpenAIChat::Session::isTooLarge() const {
    static constexpr auto TRANSFORM_LENGTH = ranges::view::transform([](const IOpenAIChat::Message& i) {
        return i.reasoning.utf8().length() + i.reasoning_content.utf8().length() + i.content.utf8().length();
    });
    const auto length = ranges::accumulate(*this | TRANSFORM_LENGTH, size_t(0));
    return length >= MAX_REQUEST_LENGTH;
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

AFuture<AVector<std::valarray<double>>> IOpenAIChat::embeddings(Params params, AVector<AString> inputs) {
    AVector<std::valarray<double>> vectors;
    vectors.reserve(inputs.size());
    for (auto& input : inputs) {
        vectors << co_await embedding(params, std::move(input));
    }
    co_return vectors;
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
