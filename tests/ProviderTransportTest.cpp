#include "OpenAIChatImpl.h"
#include "util/await_synchronously.h"

#include <atomic>
#include <gtest/gtest.h>
#include <httplib.h>
#include <thread>

namespace {
const std::string START = "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_http\",\"model\":\"claude-local\",\"usage\":{\"input_tokens\":7,\"output_tokens\":1}}}\n\n";
const std::string TEXT =
    "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
    "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"hello\"}}\n\n"
    "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n";
const std::string END =
    "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":3}}\n\n"
    "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";

class LocalProviderServer {
public:
    httplib::Server server;
    std::thread thread;
    std::atomic<int> calls = 0;
    int port;

    explicit LocalProviderServer(std::function<void(int, const httplib::Request&, httplib::Response&)> handler) {
        server.Post("/v1/messages", [this, handler](const auto& request, auto& response) { handler(++calls, request, response); });
        server.Post("/v1/chat/completions", [this, handler](const auto& request, auto& response) { handler(++calls, request, response); });
        port = server.bind_to_any_port("127.0.0.1");
        if (port <= 0)
            throw AException("Cannot bind local provider mock");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    ~LocalProviderServer() { server.stop(); thread.join(); }
    IOpenAIChat::Params params() const {
        return {
            .systemPrompt = "system prompt",
            .config = {
                .endpoint = { .baseUrl = "http://127.0.0.1:{}/v1/"_format(port), .bearerKey = "local-key", .apiFormat = "anthropic_messages", .anthropicVersion = "2023-06-01" },
                .model = "claude-local",
            },
        };
    }
};

class ProviderTransportTest : public testing::Test {
protected:
    Config previous;
    void SetUp() override {
        auto& cfg = const_cast<Config&>(config());
        previous = cfg;
        cfg.fileLogsEnabled = false;
        cfg.llmRetryInitialDelay = std::chrono::seconds(0);
        cfg.llmRetryMaxDelay = std::chrono::seconds(0);
        cfg.llmRetryMaxAttempts = 3;
        cfg.llmMinP = std::nullopt;
        cfg.llmPresencePenalty = std::nullopt;
        cfg.llmRepetitionPenalty = std::nullopt;
    }
    void TearDown() override { const_cast<Config&>(config()) = previous; }
};
} // namespace

TEST_F(ProviderTransportTest, JsonRoundTripUsesNativeRouteConfigurableHeadersAndRetries429) {
    LocalProviderServer server([](int attempt, const auto& request, auto& response) {
        EXPECT_EQ(request.path, "/v1/messages");
        EXPECT_EQ(request.get_header_value("x-api-key"), "local-key");
        EXPECT_EQ(request.get_header_value("anthropic-version"), "custom-version");
        EXPECT_FALSE(request.has_header("Authorization"));
        EXPECT_EQ(request.get_header_value("x-session-id"), "json-session");
        const auto json = AJson::fromString(request.body);
        EXPECT_FALSE(json.contains("session_id"));
        EXPECT_EQ(json["system"].asString(), "test-system");
        EXPECT_EQ(json["messages"][0]["content"][0]["text"].asString(), "hello");
        if (attempt == 1) {
            response.status = 429;
            response.set_content(R"({"error":{"type":"rate_limit_error","message":"retry"}})", "application/json");
        } else {
            response.set_content(R"({"id":"msg_json","type":"message","role":"assistant","model":"claude-local","content":[{"type":"text","text":"done"}],"stop_reason":"end_turn","usage":{"input_tokens":4,"output_tokens":2}})", "application/json");
        }
    });
    auto endpoint = server.params().config.endpoint;
    endpoint.anthropicVersion = "custom-version";
    const auto json = util::await_synchronously(OpenAIChatImpl::makeHttpRequest(endpoint,
        R"({"model":"claude-local","max_tokens":8,"stream":false,"session_id":"remove-me","messages":[{"role":"system","content":"test-system"},{"role":"user","content":"hello"}]})", "json-session"));
    const auto response = aui::from_json<IOpenAIChat::Response>(json);
    EXPECT_EQ(response.id, "msg_json");
    ASSERT_EQ(response.choices.size(), 1u);
    EXPECT_EQ(response.choices.first().message.content, "done");
    EXPECT_EQ(response.choices.first().finish_reason, "stop");
    EXPECT_EQ(response.usage.total_tokens, 6);
    EXPECT_EQ(server.calls, 2);
}

TEST_F(ProviderTransportTest, StreamingToolUseAndImagesRoundTripToNextToolResultRequest) {
    LocalProviderServer server([](int attempt, const auto& request, auto& response) {
        EXPECT_EQ(request.path, "/v1/messages");
        const auto json = AJson::fromString(request.body);
        EXPECT_TRUE(json["stream"].asBool());
        EXPECT_EQ(json["system"].asString(), "system prompt");
        EXPECT_FALSE(request.get_header_value("x-session-id").empty());
        EXPECT_EQ(request.get_header_value("x-api-key"), "local-key");
        if (attempt == 1) {
            EXPECT_EQ(json["messages"][0]["content"][1]["source"]["media_type"].asString(), "image/jpeg");
            EXPECT_EQ(json["tools"][0]["name"].asString(), "weather");
            EXPECT_FALSE(json["tools"][0].contains("function"));
            const auto tool =
                "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"tool_use\",\"id\":\"tool_http\",\"name\":\"weather\",\"input\":{}}}\n\n"
                "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"city\\\":\\\"Moscow\\\"}\"}}\n\n"
                "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
                "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":8}}\n\n"
                "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
            response.set_content(START + TEXT + tool, "text/event-stream");
        } else {
            EXPECT_EQ(json["messages"][1]["role"].asString(), "assistant");
            EXPECT_EQ(json["messages"][1]["content"][1]["id"].asString(), "tool_http");
            EXPECT_EQ(json["messages"][1]["content"][1]["input"]["city"].asString(), "Moscow");
            EXPECT_EQ(json["messages"][2]["content"][0]["type"].asString(), "tool_result");
            EXPECT_EQ(json["messages"][2]["content"][0]["tool_use_id"].asString(), "tool_http");
            EXPECT_EQ(json["messages"][2]["content"][0]["content"].asString(), "snow");
            response.set_content(START + TEXT + END, "text/event-stream");
        }
    });
    auto params = server.params();
    params.tools = AJson::fromString(R"([{"type":"function","function":{"name":"weather","parameters":{"type":"object","properties":{"city":{"type":"string"}}}}}])");
    IOpenAIChat::Session history { { .role = IOpenAIChat::Message::Role::USER, .content = "look<kuni_embedding>data:image/jpg;base64,AQID</kuni_embedding>" } };
    OpenAIChatImpl client;
    const auto first = util::await_synchronously(client.chat(params, history));
    ASSERT_EQ(first.choices.size(), 1u);
    EXPECT_EQ(first.id, "msg_http");
    EXPECT_EQ(first.model, "claude-local");
    EXPECT_EQ(first.usage.prompt_tokens, 7);
    EXPECT_EQ(first.usage.completion_tokens, 8);
    const auto& choice = first.choices.first();
    EXPECT_EQ(choice.finish_reason, "tool_calls");
    ASSERT_EQ(choice.message.tool_calls.size(), 1u);
    EXPECT_EQ(choice.message.tool_calls[0].id, "tool_http");
    EXPECT_EQ(choice.message.tool_calls[0].index, 0);
    EXPECT_EQ(choice.message.tool_calls[0].function.name, "weather");
    EXPECT_EQ(choice.message.tool_calls[0].function.arguments, "{\"city\":\"Moscow\"}");
    history << choice.message;
    history << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::TOOL, .content = "snow", .tool_call_id = "tool_http" };
    const auto next = util::await_synchronously(client.chat(params, history));
    ASSERT_EQ(next.choices.size(), 1u);
    EXPECT_EQ(next.choices.first().message.content, "hello");
    EXPECT_EQ(next.choices.first().finish_reason, "stop");
    EXPECT_EQ(server.calls, 2);
}

TEST_F(ProviderTransportTest, TruncatedNativeStreamDoesNotReplayDeliveredContent) {
    LocalProviderServer server([](int, const auto&, auto& response) {
        response.set_content(START + TEXT, "text/event-stream");
    });
    OpenAIChatImpl client;
    auto streaming = client.chatStreaming(server.params(), {});
    EXPECT_THROW(util::await_synchronously(streaming->completed), AException);
    EXPECT_EQ(server.calls, 1);
    ASSERT_EQ(streaming->response->choices.size(), 1u);
    EXPECT_EQ(streaming->response->choices.first().message.content, "hello");
}

TEST_F(ProviderTransportTest, NativeStreamingRetriesHttpFailuresBeforeAnyEvent) {
    LocalProviderServer server([](int attempt, const auto&, auto& response) {
        if (attempt < 3) {
            response.status = attempt == 1 ? 429 : 503;
            response.set_content("temporary native failure", "text/plain");
            return;
        }
        response.set_content(START + TEXT + END, "text/event-stream");
    });
    OpenAIChatImpl client;
    const auto response = util::await_synchronously(client.chat(server.params(), {}));
    ASSERT_EQ(response.choices.size(), 1u);
    EXPECT_EQ(response.choices.first().message.content, "hello");
    EXPECT_EQ(server.calls, 3);
}

TEST_F(ProviderTransportTest, NativeConnectionLossAfterContentDoesNotReplay) {
    LocalProviderServer server([](int, const auto&, auto& response) {
        response.set_chunked_content_provider("text/event-stream", [](size_t offset, httplib::DataSink& sink) {
            if (offset == 0) {
                const auto content = START + TEXT;
                sink.write(content.data(), content.size());
                return true;
            }
            return false;
        });
    });
    OpenAIChatImpl client;
    auto streaming = client.chatStreaming(server.params(), {});
    EXPECT_THROW(util::await_synchronously(streaming->completed), AException);
    EXPECT_EQ(server.calls, 1);
    ASSERT_EQ(streaming->response->choices.size(), 1u);
    EXPECT_EQ(streaming->response->choices.first().message.content, "hello");
}

TEST_F(ProviderTransportTest, NativeErrorEventsKeepMessageAndDoNotRetry) {
    LocalProviderServer server([](int, const auto&, auto& response) {
        response.set_content(START + "event: error\ndata: {\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\",\"message\":\"local overload\"}}\n\n", "text/event-stream");
    });
    OpenAIChatImpl client;
    try {
        util::await_synchronously(client.chat(server.params(), {}));
        FAIL() << "Expected native error event to fail";
    } catch (const AException& exception) {
        EXPECT_TRUE(exception.getMessage().contains("local overload")) << exception.getMessage();
    }
    EXPECT_EQ(server.calls, 1);
}

TEST_F(ProviderTransportTest, DefaultFormatKeepsOpenAIHeadersAndRouteForClaudeModel) {
    LocalProviderServer server([](int, const auto& request, auto& response) {
        EXPECT_EQ(request.path, "/v1/chat/completions");
        EXPECT_EQ(request.get_header_value("Authorization"), "Bearer local-key");
        EXPECT_FALSE(request.has_header("x-api-key"));
        EXPECT_FALSE(request.has_header("anthropic-version"));
        response.set_content("data: {\"id\":\"openai\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"ok\"}}]}\n\ndata: [DONE]\n\n", "text/event-stream");
    });
    auto params = server.params();
    params.config.endpoint.apiFormat = Endpoint{}.apiFormat;
    OpenAIChatImpl client;
    const auto response = util::await_synchronously(client.chat(params, {}));
    ASSERT_EQ(response.choices.size(), 1u);
    EXPECT_EQ(response.choices.first().message.content, "ok");
    EXPECT_EQ(server.calls, 1);
}

TEST_F(ProviderTransportTest, AnthropicEmbeddingAndAudioRoutesFailBeforeHttp) {
    LocalProviderServer server([](int, const auto&, auto&) { ADD_FAILURE() << "Unsupported route must not make a request"; });
    OpenAIChatImpl client;
    EXPECT_THROW(util::await_synchronously(client.embedding(server.params(), "input")), AException);
    const_cast<Config&>(config()).llmAudioToText = server.params().config;
    EXPECT_THROW(util::await_synchronously(client.transcribeAudio({}, "ogg")), AException);
    EXPECT_EQ(server.calls, 0);
}

TEST_F(ProviderTransportTest, UnknownFormatFailsBeforeHttp) {
    LocalProviderServer server([](int, const auto&, auto&) { ADD_FAILURE() << "Unknown api_format must not make a request"; });
    auto params = server.params();
    params.config.endpoint.apiFormat = "guess_from_url";
    OpenAIChatImpl client;
    EXPECT_THROW(client.chatStreaming(params, {}), AException);
    EXPECT_EQ(server.calls, 0);
}
