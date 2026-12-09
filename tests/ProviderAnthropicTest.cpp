#include "util/ProviderAnthropic.h"
#include "util/OpenAIEventDecoder.h"
#include "util/openai_streaming.h"

#include <gtest/gtest.h>

namespace {
using util::provider::anthropic::makeMessagesRequest;
using util::provider::anthropic::toOpenAIResponse;

const char* JSON_RESPONSE = R"({
    "id":"msg_local", "type":"message", "role":"assistant", "model":"claude-local",
    "content":[
        {"type":"thinking","thinking":"Need two tools.","signature":"signed-native-value"},
        {"type":"text","text":"Checking."},
        {"type":"tool_use","id":"tool_a","name":"weather","input":{"city":"Москва"}},
        {"type":"tool_use","id":"tool_b","name":"clock","input":{}}
    ],
    "stop_reason":"tool_use", "stop_sequence":null,
    "usage":{"input_tokens":7,"output_tokens":9,"cache_read_input_tokens":5,"cache_creation_input_tokens":3}
})";

const std::string TOOL_STREAM =
    "event: message_start\r\n"
    "data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_local\",\"model\":\"claude-local\",\"usage\":{\"input_tokens\":7,\"output_tokens\":1,\"cache_read_input_tokens\":5,\"cache_creation_input_tokens\":3}}}\r\n\r\n"
    "event: content_block_start\r\n"
    "data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"thinking\",\"thinking\":\"\"}}\r\n\r\n"
    "event: content_block_delta\r\n"
    "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"Need two tools.\"}}\r\n\r\n"
    "event: content_block_delta\r\n"
    "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"signature_delta\",\"signature\":\"signed-native-\"}}\r\n\r\n"
    "event: content_block_delta\r\n"
    "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"signature_delta\",\"signature\":\"value\"}}\r\n\r\n"
    "event: content_block_stop\r\n"
    "data: {\"type\":\"content_block_stop\",\"index\":0}\r\n\r\n"
    "event: ping\r\ndata: {\"type\":\"ping\"}\r\n\r\n"
    "event: content_block_start\r\n"
    "data: {\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"text\",\"text\":\"Checking.\"}}\r\n\r\n"
    "event: content_block_stop\r\ndata: {\"type\":\"content_block_stop\",\"index\":1}\r\n\r\n"
    "event: content_block_start\r\n"
    "data: {\"type\":\"content_block_start\",\"index\":2,\"content_block\":{\"type\":\"tool_use\",\"id\":\"tool_a\",\"name\":\"weather\",\"input\":{}}}\r\n\r\n"
    "event: content_block_delta\r\n"
    "data: {\"type\":\"content_block_delta\",\"index\":2,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"city\\\":\"}}\r\n\r\n"
    "event: content_block_delta\r\n"
    "data: {\"type\":\"content_block_delta\",\"index\":2,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"\\\"Москва\\\"}\"}}\r\n\r\n"
    "event: content_block_stop\r\ndata: {\"type\":\"content_block_stop\",\"index\":2}\r\n\r\n"
    "event: content_block_start\r\n"
    "data: {\"type\":\"content_block_start\",\"index\":3,\"content_block\":{\"type\":\"tool_use\",\"id\":\"tool_b\",\"name\":\"clock\",\"input\":{}}}\r\n\r\n"
    "event: content_block_stop\r\ndata: {\"type\":\"content_block_stop\",\"index\":3}\r\n\r\n"
    "event: message_delta\r\n"
    "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\",\"stop_sequence\":null},\"usage\":{\"output_tokens\":9}}\r\n\r\n"
    "event: message_delta\r\n"
    "data: {\"type\":\"message_delta\",\"delta\":{},\"usage\":{\"output_tokens\":9}}\r\n\r\n"
    "event: message_stop\r\ndata: {\"type\":\"message_stop\"}\r\n\r\n";

AJson baseRequest() {
    return AJson::fromString(R"({"model":"claude-local","max_tokens":128,"messages":[{"role":"user","content":"hello"}]})");
}

void start(util::provider::anthropic::EventConverter& converter) {
    converter.consume(AJson::fromString(R"({"type":"message_start","message":{"id":"msg","model":"local","usage":{"input_tokens":1,"output_tokens":0}}})"));
}
} // namespace

TEST(ProviderAnthropic, ConvertsSystemImagesToolsAndMultipleResultsWithoutOpenAIFields) {
    const auto request = AJson::fromString(R"({
        "model":"claude-local", "max_tokens":128, "stream":true, "temperature":0.4, "top_k":20.0,
        "messages":[
            {"role":"system","content":"first"}, {"role":"system","content":"second"},
            {"role":"user","content":[
                {"type":"text","text":"look"},
                {"type":"image_url","image_url":{"url":"data:image/jpg;base64,AQID"}},
                {"type":"image_url","image_url":{"url":"https://example.invalid/image.png"}}
            ]},
            {"role":"assistant","content":null,"tool_calls":[
                {"type":"function","id":"a","function":{"name":"weather","arguments":"{\"city\":\"Москва\"}"}},
                {"type":"function","id":"b","function":{"name":"clock","arguments":"{}"}}
            ]},
            {"role":"tool","tool_call_id":"a","name":"weather","content":"snow"},
            {"role":"tool","tool_call_id":"b","name":"clock","content":"12:00"}
        ],
        "tools":[{"type":"function","function":{"name":"weather","description":"get weather","strict":true,
            "parameters":{"type":"object","properties":{"city":{"type":"string"}},"required":["city"],"additionalProperties":false}}}],
        "tool_choice":"required", "parallel_tool_calls":false, "stop":["END"]
    })");
    const auto native = makeMessagesRequest(request);
    EXPECT_EQ(native["system"].asString(), "first\nsecond");
    EXPECT_EQ(native["model"].asString(), "claude-local");
    EXPECT_EQ(native["max_tokens"].asLongInt(), 128);
    EXPECT_EQ(native["top_k"].asLongInt(), 20);
    EXPECT_TRUE(native["stream"].asBool());
    ASSERT_EQ(native["messages"].asArray().size(), 3u);
    const auto& images = native["messages"][0]["content"];
    EXPECT_EQ(images[0]["text"].asString(), "look");
    EXPECT_EQ(images[1]["source"]["media_type"].asString(), "image/jpeg");
    EXPECT_EQ(images[1]["source"]["data"].asString(), "AQID");
    EXPECT_EQ(images[2]["source"]["type"].asString(), "url");
    EXPECT_EQ(images[2]["source"]["url"].asString(), "https://example.invalid/image.png");
    const auto& tools = native["messages"][1]["content"];
    ASSERT_EQ(tools.asArray().size(), 2u);
    EXPECT_EQ(tools[0]["type"].asString(), "tool_use");
    EXPECT_EQ(tools[0]["input"]["city"].asString(), "Москва");
    const auto& results = native["messages"][2];
    EXPECT_EQ(results["role"].asString(), "user");
    ASSERT_EQ(results["content"].asArray().size(), 2u);
    EXPECT_EQ(results["content"][0]["tool_use_id"].asString(), "a");
    EXPECT_EQ(results["content"][1]["content"].asString(), "12:00");
    EXPECT_EQ(native["tools"][0]["input_schema"]["required"][0].asString(), "city");
    EXPECT_FALSE(native["tools"][0].contains("function"));
    EXPECT_EQ(native["tool_choice"]["type"].asString(), "any");
    EXPECT_TRUE(native["tool_choice"]["disable_parallel_tool_use"].asBool());
    EXPECT_EQ(native["stop_sequences"][0].asString(), "END");
    EXPECT_FALSE(native.contains("tool_calls"));
    EXPECT_FALSE(native.contains("session_id"));
}

TEST(ProviderAnthropic, JsonResponsePreservesThinkingToolOrderAndUsageForNextTurn) {
    const auto native = AJson::fromString(JSON_RESPONSE);
    const auto converted = toOpenAIResponse(native);
    const auto response = aui::from_json<IOpenAIChat::Response>(converted);
    EXPECT_EQ(response.id, "msg_local");
    EXPECT_EQ(response.created, 0);
    EXPECT_EQ(response.model, "claude-local");
    ASSERT_EQ(response.choices.size(), 1u);
    const auto& choice = response.choices.first();
    EXPECT_EQ(choice.finish_reason, "tool_calls");
    EXPECT_EQ(choice.message.content, "Checking.");
    EXPECT_EQ(choice.message.reasoning, "Need two tools.");
    ASSERT_EQ(choice.message.tool_calls.size(), 2u);
    EXPECT_EQ(choice.message.tool_calls[0].index, 0);
    EXPECT_EQ(choice.message.tool_calls[1].index, 1);
    EXPECT_EQ(AJson::fromString(choice.message.tool_calls[0].function.arguments)["city"].asString(), "Москва");
    EXPECT_EQ(response.usage.prompt_tokens, 15);
    EXPECT_EQ(response.usage.completion_tokens, 9);
    EXPECT_EQ(response.usage.total_tokens, 24);
    EXPECT_EQ(response.usage.prompt_cache_hit_tokens, 5);
    EXPECT_EQ(response.usage.prompt_cache_miss_tokens, 10);
    auto next = baseRequest();
    next["messages"].asArray() << aui::to_json(choice.message);
    const auto nativeNext = makeMessagesRequest(next);
    EXPECT_EQ(AJson::toString(nativeNext["messages"][1]["content"]), AJson::toString(native["content"]));
}

TEST(ProviderAnthropic, EverySseSplitMatchesJsonResponseIncludingSignedThinkingAndDenseToolIndices) {
    const auto expected = aui::from_json<IOpenAIChat::Response>(toOpenAIResponse(AJson::fromString(JSON_RESPONSE)));
    for (size_t split = 0; split <= TOOL_STREAM.size(); ++split) {
        util::provider::anthropic::EventConverter converter;
        IOpenAIChat::Response actual{};
        util::OpenAIEventDecoder decoder([&](const AJson& event) {
            const auto converted = converter.consume(event);
            if (!converted)
                return;
            const auto chunk = aui::from_json<util::openai_streaming::StreamingChunk>(*converted);
            if (!chunk.id.empty()) actual.id = chunk.id;
            if (!chunk.model.empty()) actual.model = chunk.model;
            if ((*converted)["usage"].isObject()) actual.usage = chunk.usage;
            chunk.collectTo(actual.choices);
        });
        decoder.feed(std::string_view(TOOL_STREAM).substr(0, split));
        decoder.feed(std::string_view(TOOL_STREAM).substr(split));
        decoder.finish();
        converter.finish();
        ASSERT_EQ(actual.choices.size(), 1u) << split;
        EXPECT_EQ(actual.id, expected.id) << split;
        EXPECT_EQ(actual.model, expected.model) << split;
        EXPECT_EQ(actual.usage.total_tokens, expected.usage.total_tokens) << split;
        EXPECT_EQ(actual.usage.prompt_cache_hit_tokens, 5) << split;
        EXPECT_EQ(actual.choices[0].finish_reason, "tool_calls") << split;
        EXPECT_EQ(actual.choices[0].message.content, expected.choices[0].message.content) << split;
        EXPECT_EQ(actual.choices[0].message.reasoning, expected.choices[0].message.reasoning) << split;
        ASSERT_EQ(actual.choices[0].message.tool_calls.size(), 2u) << split;
        EXPECT_EQ(actual.choices[0].message.tool_calls[0].id, "tool_a") << split;
        EXPECT_EQ(actual.choices[0].message.tool_calls[0].function.arguments, "{\"city\":\"Москва\"}") << split;
        EXPECT_EQ(actual.choices[0].message.tool_calls[1].id, "tool_b") << split;
        EXPECT_EQ(actual.choices[0].message.tool_calls[1].function.arguments, "{}") << split;
        EXPECT_EQ(AJson::toString(actual.choices[0].message.extra_content), AJson::toString(expected.choices[0].message.extra_content)) << split;
    }
}

TEST(ProviderAnthropic, UnsupportedParametersAndContentFailExplicitly) {
    for (const auto* field : { "seed", "min_p", "presence_penalty", "repeat_penalty", "response_format" }) {
        auto request = baseRequest();
        request[field] = 1;
        EXPECT_THROW(makeMessagesRequest(request), AException) << field;
    }
    auto request = baseRequest();
    request["top_k"] = 2.5;
    EXPECT_THROW(makeMessagesRequest(request), AException);
    request = baseRequest();
    request["messages"][0]["content"] = AJson::Array { AJson::Object { { "type", "input_audio" } } };
    EXPECT_THROW(makeMessagesRequest(request), AException);
    request["messages"][0]["content"] = AJson::Array { AJson::Object {
        { "type", "image_url" }, { "image_url", AJson::Object { { "url", "data:image/bmp;base64,AQID" } } },
    } };
    EXPECT_THROW(makeMessagesRequest(request), AException);
    request = baseRequest();
    request["messages"][0]["role"] = "developer";
    EXPECT_THROW(makeMessagesRequest(request), AException);
}

TEST(ProviderAnthropic, RejectsOutOfOrderIndicesIncompleteStreamsAndMalformedToolArguments) {
    util::provider::anthropic::EventConverter converter;
    EXPECT_THROW(converter.consume(AJson::fromString(R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"bad"}})")), AException);
    start(converter);
    for (const auto index : { -1, 1, 1024 }) {
        EXPECT_THROW(converter.consume(AJson::Object {
            { "type", "content_block_start" }, { "index", index },
            { "content_block", AJson::Object { { "type", "text" }, { "text", "" } } },
        }), AException) << index;
    }
    EXPECT_THROW(converter.finish(), AException);
    converter.consume(AJson::fromString(R"({"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"t","name":"f","input":{}}})"));
    converter.consume(AJson::fromString(R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{broken"}})"));
    EXPECT_THROW(converter.consume(AJson::fromString(R"({"type":"content_block_stop","index":0})")), AException);
}

TEST(ProviderAnthropic, ErrorEventsAndUnsupportedNativeBlocksDoNotBecomeEmptySuccesses) {
    util::provider::anthropic::EventConverter converter;
    EXPECT_THROW(converter.consume(AJson::fromString(R"({"type":"error","error":{"type":"overloaded_error","message":"busy"}})")), AException);
    start(converter);
    EXPECT_THROW(converter.consume(AJson::fromString(R"({"type":"content_block_start","index":0,"content_block":{"type":"server_tool_use","id":"s","name":"web_search","input":{}}})")), AException);
    auto response = AJson::fromString(JSON_RESPONSE);
    response["content"] = AJson::Array { AJson::Object { { "type", "web_search_tool_result" } } };
    EXPECT_THROW(toOpenAIResponse(response), AException);
}
