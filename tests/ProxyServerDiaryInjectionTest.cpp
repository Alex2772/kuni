//
// Offline tests for the mandatory compact diary injection in proxy mode.
//
// Architecture: MockLlmService (httplib) <-- ProxyServerImpl <-- OpenAIChatImpl (ACurl), with the
// injection backed by an OpenAIMock (embeddings) and a temporary Diary - the same way
// WorkerDiaryInjectionTest drives the Telegram mode. The mock LLM service records the upstream
// request, which is where the injected cards are asserted.
//

#include <gtest/gtest.h>

#include <chrono>
#include <string>

#include <range/v3/all.hpp>

#include "MockLlmService.h"
#include "OpenAIChatImpl.h"
#include "OpenAIMock.h"
#include "Diary.h"
#include "config.h"
#include "proxy_server/proxy_server.h"
#include "util/await_synchronously.h"

namespace {
constexpr auto ID_A = "1700000001";
constexpr auto ID_B = "1700000002";

// the mock embedding: entries crafted parallel to this vector are "related" (relatedness 1.0),
// opposite - 0.0 (see WorkerDiaryInjectionTest).
std::valarray<double> queryVector() {
    return {1.0, 0.0, 0.0};
}

AString lastUserMessage(const AJson& request) {
    for (const auto& message : request["messages"].asArray() | ranges::view::reverse) {
        if (message["role"].asStringOpt().valueOr("") == "user") {
            return message["content"].asStringOpt().valueOr(AString {});
        }
    }
    return {};
}

size_t occurrences(AStringView haystack, AStringView needle) {
    size_t count = 0;
    for (auto pos = haystack.find(needle); pos != AStringView::npos;
         pos = haystack.find(needle, pos + needle.length())) {
        ++count;
    }
    return count;
}
}   // namespace

class ProxyServerDiaryInjectionTest: public ::testing::Test {
protected:
    static constexpr int PROXY_PORT = 19534; // well away from ProxyServerTest's port

    void SetUp() override {
        mDiaryDir = APath("test_data_proxy_diary_injection") /
                    AString::number(std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::system_clock::now().time_since_epoch())
                                        .count());
        mDiaryDir.removeFileRecursive();
        mOpenAI = _new<OpenAIMock>();
        // a fresh future per call: copies of one fromValue() future share the same value, which the
        // first co_await consumes, leaving the next caller with an empty vector
        ON_CALL(*mOpenAI, embedding(testing::_, testing::_))
            .WillByDefault([] { return AFuture<std::valarray<double>>::fromValue(queryVector()); });
        mDiary = _new<Diary>(Diary::Init {
          .diaryDir = mDiaryDir,
          .openAI = mOpenAI,
        });
        saveKnobs();
    }

    void TearDown() override {
        restoreKnobs();
        // the proxy (and its DiaryInjection holding a reference to the diary) must die first
        proxy = nullptr;
        client = nullptr;
        mDiary = nullptr;
        mOpenAI = nullptr;
        mDiaryDir.removeFileRecursive();
    }

    // config() is a process-wide singleton shared by all suites, so every mutation is restored on
    // teardown.
    static void setKnobs(size_t maxEntries, float minRelatedness, size_t cooldown, size_t maxChars) {
        auto& cfg = const_cast<Config&>(config());
        cfg.diaryInjectionMaxEntries = maxEntries;
        cfg.diaryInjectionMinRelatedness = minRelatedness;
        cfg.diaryInjectionCooldown = cooldown;
        cfg.diaryInjectionMaxChars = maxChars;
    }

    void saveKnobs() {
        const auto& cfg = config();
        mSavedMaxEntries = cfg.diaryInjectionMaxEntries;
        mSavedMinRelatedness = cfg.diaryInjectionMinRelatedness;
        mSavedCooldown = cfg.diaryInjectionCooldown;
        mSavedMaxChars = cfg.diaryInjectionMaxChars;
    }

    void restoreKnobs() {
        auto& cfg = const_cast<Config&>(config());
        cfg.diaryInjectionMaxEntries = mSavedMaxEntries;
        cfg.diaryInjectionMinRelatedness = mSavedMinRelatedness;
        cfg.diaryInjectionCooldown = mSavedCooldown;
        cfg.diaryInjectionMaxChars = mSavedMaxChars;
    }

    void saveEntry(const AString& id, const AString& body, std::valarray<double> embedding) {
        mDiary->save(Diary::EntryEx {
          .id = id,
          .metadata = {
            .embedding = std::move(embedding),
          },
          .freeformBody = body,
        });
    }

    void startProxy(bool withInjection,
                    proxy_server::ToolFactory factory = [](const IOpenAIChat::Session&) { return OpenAITools{}; }) {
        proxy_server::Config cfg {
          .upstreamEndpoint = {
            .baseUrl = "http://127.0.0.1:{}/v1/"_format(llm.port),
            .bearerKey = "",
          },
          .port = PROXY_PORT,
          .toolsFactory = std::move(factory),
        };
        if (withInjection) {
            cfg.diary = mDiary;
            cfg.openAI = mOpenAI;
        }
        proxy = proxy_server::init(std::move(cfg));
        proxy->waitUntilReady();
        client = std::make_shared<OpenAIChatImpl>();
    }

    IOpenAIChat::Params clientParams() {
        return IOpenAIChat::Params {
            .systemPrompt = "You are a test assistant.",
            .config = EndpointAndModel {
                .endpoint = {
                    .baseUrl = "http://127.0.0.1:{}/v1/"_format(PROXY_PORT),
                    .bearerKey = "",
                },
                .model = "test-model",
            },
        };
    }

    // Runs chatStreaming and blocks until completed. Returns the final accumulated response.
    IOpenAIChat::Response awaitStreaming(IOpenAIChat::Session messages) {
        auto sr = client->chatStreaming(clientParams(), std::move(messages));
        util::await_synchronously(std::move(sr->completed));
        return *sr->response;
    }

    MockLlmService llm;
    std::shared_ptr<OpenAIChatImpl> client;
    std::shared_ptr<proxy_server::IProxyServer> proxy;
    _<OpenAIMock> mOpenAI;
    _<Diary> mDiary;
    APath mDiaryDir;

    size_t mSavedMaxEntries = 0;
    float mSavedMinRelatedness = 0;
    size_t mSavedCooldown = 0;
    size_t mSavedMaxChars = 0;
};

// ---------------------------------------------------------------------------
// With the injection on, the upstream request's last user message starts with
// a card, and the client's response is unaffected by it.
// ---------------------------------------------------------------------------
TEST_F(ProxyServerDiaryInjectionTest, InjectsCardIntoLastUserMessage) {
    setKnobs(1, 0.8f, 20, 500);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {1.0, 0.0, 0.0});
    saveEntry(ID_B, "Unrelated note\nCompletely different topic about trains.", {-1.0, 0.0, 0.0});

    llm.enqueue(MockLlmService::makeSseText("Hello from LLM"));
    // the query is what was embedded: the mock would accept any text, so the text itself is checked here
    AString embeddedText;
    EXPECT_CALL(*mOpenAI, embedding(testing::_, testing::_))
        .WillOnce([&embeddedText](const IOpenAIChat::Params&, AString input) {
            embeddedText = std::move(input);
            return AFuture<std::valarray<double>>::fromValue(queryVector());
        });
    startProxy(true);

    auto response = awaitStreaming({ { IOpenAIChat::Message::Role::USER, "я сегодня покушал салатик" } });

    // the conversation only: a system prompt is not something that was said
    EXPECT_EQ(embeddedText, "я сегодня покушал салатик");

    ASSERT_EQ(llm.receivedRequests.size(), 1u);
    const auto content = lastUserMessage(llm.receivedRequests.at(0));
    EXPECT_TRUE(content.startsWith("<diary_entry id=")) << content;
    EXPECT_EQ(occurrences(content, "<diary_entry id="), 1u);
    EXPECT_TRUE(content.contains(ID_A));
    EXPECT_TRUE(content.contains("rel=1.00"));
    EXPECT_TRUE(content.contains("Canteen salad story"));
    // the original message is still there, right after the card
    EXPECT_TRUE(content.contains("я сегодня покушал салатик"));
    EXPECT_FALSE(content.contains(ID_B)) << "the unrelated entry must not be injected";

    // the cards went upstream only: the client sees exactly the text the LLM produced
    ASSERT_FALSE(response.choices.empty());
    EXPECT_EQ(response.choices.at(0).message.content, "Hello from LLM");
}

// ---------------------------------------------------------------------------
// With diaryInjectionMaxEntries = 0 the injection is really off even when it is
// wired: no embedding request, the upstream request is identical to the
// pre-injection behaviour.
// ---------------------------------------------------------------------------
TEST_F(ProxyServerDiaryInjectionTest, DisabledWhenMaxEntriesIsZero) {
    setKnobs(0, 0.8f, 20, 500);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {1.0, 0.0, 0.0});

    EXPECT_CALL(*mOpenAI, embedding(testing::_, testing::_)).Times(0);

    llm.enqueue(MockLlmService::makeSseText("Hello from LLM"));
    startProxy(true);

    auto response = awaitStreaming({ { IOpenAIChat::Message::Role::USER, "я сегодня покушал салатик" } });

    ASSERT_EQ(llm.receivedRequests.size(), 1u);
    const auto& messages = llm.receivedRequests.at(0)["messages"].asArray();
    ASSERT_EQ(messages.size(), 2u);
    EXPECT_EQ(messages.first()["role"].asString(), "system");
    EXPECT_EQ(lastUserMessage(llm.receivedRequests.at(0)), "я сегодня покушал салатик");

    ASSERT_FALSE(response.choices.empty());
    EXPECT_EQ(response.choices.at(0).message.content, "Hello from LLM");
}

// ---------------------------------------------------------------------------
// One cooldown ring per proxy instance: the same entry does not come back in
// the next client request, and is remembered again once the window has passed.
// ---------------------------------------------------------------------------
TEST_F(ProxyServerDiaryInjectionTest, CooldownBlocksRepeatedInjection) {
    setKnobs(1, 0.8f, 1, 500);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {1.0, 0.0, 0.0});
    saveEntry(ID_B, "Wrecking ball memory\nA wrecking ball ruined our old canteen last spring.", {0.8, 0.6, 0.0});

    llm.enqueue(MockLlmService::makeSseText("first"));
    llm.enqueue(MockLlmService::makeSseText("second"));
    llm.enqueue(MockLlmService::makeSseText("third"));
    startProxy(true);

    awaitStreaming({ { IOpenAIChat::Message::Role::USER, "msg1" } });
    awaitStreaming({ { IOpenAIChat::Message::Role::USER, "msg2" } });
    awaitStreaming({ { IOpenAIChat::Message::Role::USER, "msg3" } });

    ASSERT_EQ(llm.receivedRequests.size(), 3u);
    // request 1: A wins (relatedness 1.0)
    EXPECT_TRUE(lastUserMessage(llm.receivedRequests.at(0)).contains(ID_A));
    // request 2: A is on cooldown, B is injected instead
    EXPECT_TRUE(lastUserMessage(llm.receivedRequests.at(1)).contains(ID_B));
    EXPECT_FALSE(lastUserMessage(llm.receivedRequests.at(1)).contains(ID_A));
    // request 3: the cooldown window has passed, A is remembered again
    EXPECT_TRUE(lastUserMessage(llm.receivedRequests.at(2)).contains(ID_A));
    EXPECT_FALSE(lastUserMessage(llm.receivedRequests.at(2)).contains(ID_B));
}

// ---------------------------------------------------------------------------
// The tool-call rounds of one client request reuse the already injected
// messages: the user message carries the card exactly once, the follow-up
// upstream request does not get a second injection.
// ---------------------------------------------------------------------------
TEST_F(ProxyServerDiaryInjectionTest, ToolCallRoundsAreNotInjectedAgain) {
    setKnobs(1, 0.8f, 20, 500);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {1.0, 0.0, 0.0});

    // First LLM response: proxy-intercepted tool call.
    llm.enqueue(MockLlmService::makeSseToolCall("test_tool", R"({"input":"ping"})"));
    // Second LLM response: final answer after the tool result is injected.
    llm.enqueue(MockLlmService::makeSseText("Tool said: pong. Done."));

    startProxy(true, [](const IOpenAIChat::Session&) {
        return OpenAITools {{
            .name = "test_tool",
            .description = "A test tool",
            .parameters = {
                .properties = { { "input", { .type = "string", .description = "input" } } },
                .required = { "input" },
            },
            .handler = [](OpenAITools::Ctx) -> AFuture<AString> { co_return "pong"; },
        }};
    });

    auto response = awaitStreaming({ { IOpenAIChat::Message::Role::USER, "ping" } });

    ASSERT_EQ(llm.receivedRequests.size(), 2u);

    // first upstream request carries the card
    const auto firstUserMessage = lastUserMessage(llm.receivedRequests.at(0));
    EXPECT_EQ(occurrences(firstUserMessage, "<diary_entry id="), 1u);

    // the tool-call round reuses the already injected user message verbatim: still exactly one
    // card in the whole request
    const auto secondUserMessage = lastUserMessage(llm.receivedRequests.at(1));
    EXPECT_EQ(secondUserMessage, firstUserMessage);
    EXPECT_EQ(occurrences(AJson::toString(llm.receivedRequests.at(1)), "<diary_entry id="), 1u);

    ASSERT_FALSE(response.choices.empty());
    EXPECT_EQ(response.choices.at(0).message.content, "Tool said: pong. Done.");
}

// ---------------------------------------------------------------------------
// A failing embedding endpoint leaves the request intact: the proxy logs the
// error and sends the request without cards instead of failing it.
// ---------------------------------------------------------------------------
TEST_F(ProxyServerDiaryInjectionTest, FailingEmbeddingLeavesRequestIntact) {
    setKnobs(1, 0.8f, 20, 500);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {1.0, 0.0, 0.0});

    ON_CALL(*mOpenAI, embedding(testing::_, testing::_))
        .WillByDefault([](IOpenAIChat::Params, AString) -> AFuture<std::valarray<double>> {
            throw AException("embedding endpoint is down");
        });

    llm.enqueue(MockLlmService::makeSseText("Hello from LLM"));
    startProxy(true);

    auto response = awaitStreaming({ { IOpenAIChat::Message::Role::USER, "я сегодня покушал салатик" } });

    ASSERT_EQ(llm.receivedRequests.size(), 1u);
    EXPECT_EQ(lastUserMessage(llm.receivedRequests.at(0)), "я сегодня покушал салатик");
    EXPECT_EQ(occurrences(lastUserMessage(llm.receivedRequests.at(0)), "<diary_entry id="), 0u);

    ASSERT_FALSE(response.choices.empty());
    EXPECT_EQ(response.choices.at(0).message.content, "Hello from LLM");
}
