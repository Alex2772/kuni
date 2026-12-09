#include "OpenAIChatImpl.h"
#include "config.h"
#include "util/await_synchronously.h"
#include <atomic>
#include <filesystem>
#include <gtest/gtest.h>
#include <httplib.h>
#include <thread>

namespace {
const std::string TEXT_EVENT =
    R"(data: {"id":"test","model":"local","choices":[{"index":0,"delta":{"role":"assistant","content":"hello"},"finish_reason":"stop"}]})"
    "\n\n";

class LocalOpenAIServer {
public:
    httplib::Server server;
    std::thread thread;
    std::atomic<int> calls = 0;
    int port;

    explicit LocalOpenAIServer(std::function<void(int, const httplib::Request&, httplib::Response&)> handle) {
        const auto onRequest = [this, handle](const httplib::Request& request, httplib::Response& response) {
            handle(++calls, request, response);
        };
        server.Post("/v1/chat/completions", onRequest);
        server.Post("/v1/embeddings", onRequest);
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    ~LocalOpenAIServer() {
        server.stop();
        thread.join();
    }
    IOpenAIChat::Params params() const {
        return { .config = { .endpoint = { .baseUrl = "http://127.0.0.1:{}/v1/"_format(port) }, .model = "local" } };
    }
};

class OpenAITransportTest : public testing::Test {
protected:
    Config previous;
    void SetUp() override {
        auto& cfg = const_cast<Config&>(config());
        previous = cfg;
        cfg.fileLogsEnabled = false;
        cfg.llmRetryInitialDelay = std::chrono::seconds(0);
        cfg.llmRetryMaxDelay = std::chrono::seconds(0);
        cfg.llmRetryMaxAttempts = 3;
    }
    void TearDown() override { const_cast<Config&>(config()) = previous; }

    void expectError(const LocalOpenAIServer& server, AStringView expected) {
        OpenAIChatImpl client;
        try {
            util::await_synchronously(
                client.chat(server.params(), { { .role = IOpenAIChat::Message::Role::USER, .content = "hello" } }));
            FAIL() << "Expected request to fail";
        } catch (const AException& e) {
            EXPECT_TRUE(e.getMessage().contains(expected)) << e.getMessage();
        }
    }
};
}   // namespace

TEST_F(OpenAITransportTest, Retries429And5xxThenReturnsOneResponse) {
    LocalOpenAIServer server([](int attempt, const auto& request, auto& response) {
        const auto json = AJson::fromString(request.body);
        EXPECT_FALSE(json.contains("use_context"));
        EXPECT_FALSE(json.contains("include_sources"));
        EXPECT_FALSE(json.contains("session_id"));
        EXPECT_FALSE(json.contains("tools"));
        EXPECT_FALSE(request.get_header_value("x-session-id").empty());
        if (attempt < 3) {
            response.status = attempt == 1 ? 429 : 502;
            response.set_content(R"({"error":"temporary"})", "application/json");
            return;
        }
        response.set_content(TEXT_EVENT + "data: [DONE]\n\n", "text/event-stream");
    });
    OpenAIChatImpl client;
    auto response = util::await_synchronously(
        client.chat(server.params(), { { .role = IOpenAIChat::Message::Role::USER, .content = "hello" } }));
    ASSERT_EQ(response.choices.size(), 1u);
    EXPECT_EQ(response.choices.first().message.content, "hello");
    EXPECT_EQ(server.calls, 3);
}

TEST_F(OpenAITransportTest, NonRetryableStatusPreservesErrorBody) {
    LocalOpenAIServer server([](int, const auto&, auto& response) {
        response.status = 401;
        response.set_content(R"({"error":"invalid bearer key"})", "application/json");
    });
    expectError(server, "HTTP 401: {\"error\":\"invalid bearer key\"}");
    EXPECT_EQ(server.calls, 1);
}

TEST_F(OpenAITransportTest, RetryLimitIsBoundedAndKeepsFinalError) {
    LocalOpenAIServer server([](int, const auto&, auto& response) {
        response.status = 503;
        response.set_content("model unavailable", "text/plain");
    });
    expectError(server, "HTTP 503: model unavailable");
    EXPECT_EQ(server.calls, 3);
}

TEST_F(OpenAITransportTest, ZeroAttemptsDisablesRetries) {
    const_cast<Config&>(config()).llmRetryMaxAttempts = 0;
    LocalOpenAIServer server([](int, const auto&, auto& response) {
        response.status = 429;
        response.set_content("quota exhausted", "text/plain");
    });
    expectError(server, "HTTP 429: quota exhausted");
    EXPECT_EQ(server.calls, 1);
}

TEST_F(OpenAITransportTest, LaterChunksDoNotEraseMetadataOrUsage) {
    LocalOpenAIServer server([](int, const auto&, auto& response) {
        const std::string usage = R"(data: {"choices":[],"usage":{"prompt_tokens":7,"completion_tokens":3,"total_tokens":10}})";
        const std::string trailing = R"(data: {"choices":[],"usage":null})";
        response.set_content(TEXT_EVENT + usage + "\n\n" + trailing + "\n\ndata: [DONE]\n\n", "text/event-stream");
    });
    OpenAIChatImpl client;
    const auto response = util::await_synchronously(client.chat(server.params(), {}));
    EXPECT_EQ(response.id, "test");
    EXPECT_EQ(response.model, "local");
    EXPECT_EQ(response.usage.total_tokens, 10);
}

TEST_F(OpenAITransportTest, DoesNotReplayPartiallyDeliveredStream) {
    LocalOpenAIServer server([](int, const auto&, auto& response) {
        response.set_chunked_content_provider("text/event-stream", [](size_t offset, httplib::DataSink& sink) {
            if (offset == 0) {
                sink.write(TEXT_EVENT.data(), TEXT_EVENT.size());
                return true;
            }
            return false;   // Close without a final HTTP chunk, after output was delivered.
        });
    });
    OpenAIChatImpl client;
    auto streaming = client.chatStreaming(server.params(), { { .role = IOpenAIChat::Message::Role::USER, .content = "hello" } });
    EXPECT_THROW(util::await_synchronously(streaming->completed), AException);
    EXPECT_EQ(server.calls, 1);
    ASSERT_EQ(streaming->response->choices.size(), 1u);
    EXPECT_EQ(streaming->response->choices.first().message.content, "hello");
}

TEST_F(OpenAITransportTest, MalformedSseFailsWithoutReplay) {
    LocalOpenAIServer server([](int, const auto&, auto& response) {
        response.set_content("data: {broken}\n\n", "text/event-stream");
    });
    OpenAIChatImpl client;
    EXPECT_THROW(util::await_synchronously(client.chat(server.params(), {})), AException);
    EXPECT_EQ(server.calls, 1);
}

TEST_F(OpenAITransportTest, InvalidChoiceIndexIsReportedWithoutQueueingOrRetry) {
    LocalOpenAIServer server([](int, const auto&, auto& response) {
        response.set_content(
            "data: {\"choices\":[{\"index\":-1,\"delta\":{\"content\":\"bad\"}}]}\n\n", "text/event-stream");
    });
    expectError(server, "choice index");
    EXPECT_EQ(server.calls, 1);
}

TEST_F(OpenAITransportTest, RetriesConnectionLossBeforeAnySseEvent) {
    LocalOpenAIServer server([](int attempt, const auto&, auto& response) {
        if (attempt < 3) {
            response.set_chunked_content_provider("text/event-stream", [](size_t, httplib::DataSink&) {
                return false;
            });
            return;
        }
        response.set_content(TEXT_EVENT + "data: [DONE]\n\n", "text/event-stream");
    });
    OpenAIChatImpl client;
    const auto response = util::await_synchronously(client.chat(server.params(), {}));
    ASSERT_EQ(response.choices.size(), 1u);
    EXPECT_EQ(response.choices.first().message.content, "hello");
    EXPECT_EQ(server.calls, 3);
}

TEST_F(OpenAITransportTest, JsonRequestRetriesAndKeepsSessionInHeader) {
    LocalOpenAIServer server([](int attempt, const auto& request, auto& response) {
        EXPECT_EQ(request.get_header_value("x-session-id"), "my-session");
        EXPECT_FALSE(AJson::fromString(request.body).contains("session_id"));
        if (attempt == 1) {
            response.status = 503;
            response.set_content("overloaded", "text/plain");
        } else {
            response.set_content(R"({"answer":"ok"})", "application/json");
        }
    });
    const auto result = util::await_synchronously(OpenAIChatImpl::makeHttpRequest(
        server.params().config.endpoint, R"({"session_id":"my-session","messages":[]})", "my-session"));
    EXPECT_EQ(result["answer"].asString(), "ok");
    EXPECT_EQ(server.calls, 2);
}

TEST_F(OpenAITransportTest, EmbeddingStripsImageDataAndRetriesErrors) {
    LocalOpenAIServer server([](int attempt, const auto& request, auto& response) {
        EXPECT_EQ(AJson::fromString(request.body)["input"].asString(), "before[image]after");
        if (attempt == 1) {
            response.status = 429;
            response.set_content("quota", "text/plain");
        } else {
            response.set_content(R"({"data":[{"embedding":[0.5,1.0]}]})", "application/json");
        }
    });
    OpenAIChatImpl client;
    const auto result = util::await_synchronously(
        client.embedding(server.params(), "before<kuni_embedding>private-base64</kuni_embedding>after"));
    ASSERT_EQ(result.size(), 2u);
    EXPECT_EQ(result[0], 0.5);
    EXPECT_EQ(server.calls, 2);
}

TEST_F(OpenAITransportTest, DisabledFileLoggingLeavesRequestAndResponseFilesUntouched) {
    const auto snapshot = [] {
        std::map<std::string, std::filesystem::file_time_type> files;
        if (std::filesystem::exists("last_query.json"))
            files["last_query.json"] = std::filesystem::last_write_time("last_query.json");
        if (std::filesystem::exists("logs")) {
            for (const auto& entry : std::filesystem::directory_iterator("logs")) {
                files[entry.path().string()] = entry.last_write_time();
            }
        }
        return files;
    };
    const auto before = snapshot();
    LocalOpenAIServer server([](int, const auto&, auto& response) {
        response.set_content(TEXT_EVENT + "data: [DONE]\n\n", "text/event-stream");
    });
    OpenAIChatImpl client;
    util::await_synchronously(client.chat(server.params(), {}));
    EXPECT_EQ(snapshot(), before);
}
