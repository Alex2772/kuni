//
// Offline tests for the mandatory compact diary injection in Worker ("what she suddenly remembers").
//
// The worker is driven the same way the production code drives it: a notification is passed to the
// AppBase's notification manager, and the LLM mock answers with a `wait` tool call so the turn ends
// immediately. The chatStreaming mock captures the session it was called with, which is exactly the
// context the model would have seen (including the injected diary cards).
//

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>
#include <thread>
#include <optional>

#include "AUI/Thread/AAsyncHolder.h"
#include "AUI/Thread/AEventLoop.h"
#include "AUI/Thread/AThread.h"
#include "AUI/IO/AFileInputStream.h"
#include "AUI/IO/AFileOutputStream.h"

#include "AppBase.h"
#include "Diary.h"
#include "IOpenAIChat.h"
#include "OpenAIMock.h"
#include "Pages.h"
#include "config.h"
#include "util/await_synchronously.h"
#include "util/context_dedup.h"
#include "util/diary_injection.h"
#include "util/page_injection.h"

namespace {
constexpr auto ID_A = "1700000001";
constexpr auto ID_B = "1700000002";
constexpr auto ID_C = "1700000003";

// the mock embedding: entries crafted parallel to this vector are "related" (relatedness 1.0),
// orthogonal - 0.9, opposite - 0.0.
std::valarray<double> queryVector() { return { 1.0, 0.0, 0.0 }; }

AArc<IOpenAIChat::StreamingResponse> makeToolCallResponse(AString name, AString arguments, AString reasoning = {}) {
    auto result = _new<IOpenAIChat::StreamingResponse>();
    IOpenAIChat::Response resp;
    resp.choices = {
      IOpenAIChat::Response::Choice {
        .index = 0,
        .message = IOpenAIChat::Message {
          .role = IOpenAIChat::Message::Role::ASSISTANT,
          .content = "",
          .reasoning = std::move(reasoning),
          .tool_calls = {
            IOpenAIChat::Message::ToolCall {
              .id = "call_1",
              .index = 0,
              .type = "function",
              .function = {
                .name = std::move(name),
                .arguments = std::move(arguments),
              },
            },
          },
        },
        .finish_reason = "tool_calls",
      },
    };
    result->response = std::move(resp);
    result->completed = AFuture<>::fromValue();
    return result;
}

AArc<IOpenAIChat::StreamingResponse> makeWaitToolCallResponse() { return makeToolCallResponse("wait", "{}"); }

AArc<IOpenAIChat::StreamingResponse> makeWaitToolCallResponseWithReasoning(AString reasoning) {
    return makeToolCallResponse("wait", "{}", std::move(reasoning));
}

AArc<IOpenAIChat::StreamingResponse> makeTextResponse(AString content) {
    auto result = _new<IOpenAIChat::StreamingResponse>();
    IOpenAIChat::Response resp;
    resp.choices = {
        IOpenAIChat::Response::Choice {
          .index = 0,
          .message =
              IOpenAIChat::Message {
                .role = IOpenAIChat::Message::Role::ASSISTANT,
                .content = std::move(content),
              },
          .finish_reason = "stop",
        },
    };
    result->response = std::move(resp);
    result->completed = AFuture<>::fromValue();
    return result;
}

AArc<IOpenAIChat::StreamingResponse> makeVerifiedPageResponse(AStringView title, AStringView quote, int reasonSpan = 1) {
    return makeTextResponse(AJson::toString(AJson::Object {
      { "lookup", true },
      { "page", AString(title) },
      { "quote", AString(quote) },
      { "reason_span", reasonSpan },
    }));
}

size_t occurrences(AStringView haystack, AStringView needle) {
    size_t count = 0;
    for (auto pos = haystack.find(needle); pos != AStringView::npos; pos = haystack.find(needle, pos + needle.length())) {
        ++count;
    }
    return count;
}

size_t cardCount(const IOpenAIChat::Session& session) {
    size_t total = 0;
    for (const auto& message : session) {
        total += occurrences(message.content, "<diary_entry id=");
    }
    return total;
}

struct CapturedRequest {
    IOpenAIChat::Session session;
};

AString repeat(size_t count) {
    std::string result;
    for (size_t i = 0; i < count; ++i) {
        result += static_cast<char>('0' + i % 10);
    }
    return AString::fromUtf8(result);
}

class RecallTestApp : public AppBase {
public:
    using AppBase::AppBase;
    OpenAITools::Handler draftAction;
    OpenAITools::Handler finalAction;
    bool draftActionAvailable = true;
    int registrations = 0;

    void registerTools(OpenAITools& tools, AStringView sessionId) override {
        ++registrations;
        AppBase::registerTools(tools, sessionId);
        tools.insert({
            .name = "draft_action",
            .description = "Draft",
            .handler = [this](OpenAITools::Ctx ctx) { return draftAction(std::move(ctx)); },
        }, [this] { return draftActionAvailable; });
        tools.insert({
            .name = "final_action",
            .description = "Final",
            .handler = [this](OpenAITools::Ctx ctx) { return finalAction(std::move(ctx)); },
        });
    }
};
}   // namespace

class WorkerDiaryInjectionTest : public ::testing::Test {
protected:
    void SetUp() override {
        mTestDir =
            APath("test_data_worker_diary_injection") /
            AString::number(
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
                    .count());
        mTestDir.removeFileRecursive();
        mOpenAI = _new<OpenAIMock>();
        // a fresh future per call: copies of one fromValue() future share the same value, which the
        // first co_await consumes, leaving the next caller with an empty vector
        ON_CALL(*mOpenAI, embedding(testing::_, testing::_)).WillByDefault([] {
            return AFuture<std::valarray<double>>::fromValue(queryVector());
        });
        ON_CALL(*mOpenAI, chatStreaming(testing::_, testing::_)).WillByDefault([this](IOpenAIChat::Params, IOpenAIChat::Session session) {
            mCaptured << CapturedRequest { .session = std::move(session) };
            return makeWaitToolCallResponse();
        });
        // AppBase is backed by the OpenAIMock above and keeps its diary inside the isolated test dir.
        mApp = _new<RecallTestApp>(AppBase::Init {
          .workingDir = mTestDir,
          .openAI = mOpenAI,
        });
        saveKnobs();
    }

    void TearDown() override {
        restoreKnobs();
        mApp = nullptr;
        mOpenAI = nullptr;
        mTestDir.removeFileRecursive();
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

    static void setNameKnobs(bool names, size_t nameChars) {
        auto& cfg = const_cast<Config&>(config());
        cfg.diaryInjectionNames = names;
        cfg.diaryInjectionNameChars = nameChars;
    }

    static void setReasoningKnobs(bool reasoning, float minRelatedness) {
        auto& cfg = const_cast<Config&>(config());
        cfg.diaryInjectionReasoning = reasoning;
        cfg.diaryInjectionReasoningMinRelatedness = minRelatedness;
    }

    static void setShortAliasKnobs(bool shortAliases, std::size_t topK) {
        auto& cfg = const_cast<Config&>(config());
        cfg.diaryInjectionShortAliases = shortAliases;
        cfg.diaryInjectionShortAliasTopK = topK;
    }

    static void setAgeKnob(std::size_t maxAgeDays) {
        const_cast<Config&>(config()).diaryInjectionMaxAgeDays = maxAgeDays;
    }

    static void setPageInjectionBudget(int budget) {
        const_cast<Config&>(config()).pageInjectionMaxChars = budget;
    }

    void saveKnobs() {
        const auto& cfg = config();
        mSavedMaxEntries = cfg.diaryInjectionMaxEntries;
        mSavedMinRelatedness = cfg.diaryInjectionMinRelatedness;
        mSavedCooldown = cfg.diaryInjectionCooldown;
        mSavedMaxChars = cfg.diaryInjectionMaxChars;
        mSavedNames = cfg.diaryInjectionNames;
        mSavedNameChars = cfg.diaryInjectionNameChars;
        mSavedReasoning = cfg.diaryInjectionReasoning;
        mSavedReasoningMinRelatedness = cfg.diaryInjectionReasoningMinRelatedness;
        mSavedMaxAgeDays = cfg.diaryInjectionMaxAgeDays;
        mSavedPageInjectionBudget = cfg.pageInjectionMaxChars;
        mSavedShortAliases = cfg.diaryInjectionShortAliases;
        mSavedShortAliasTopK = cfg.diaryInjectionShortAliasTopK;
        mSavedSemanticPages = cfg.diaryInjectionSemanticPages;
        const_cast<Config&>(cfg).diaryInjectionSemanticPages = false;
    }

    void restoreKnobs() {
        auto& cfg = const_cast<Config&>(config());
        cfg.diaryInjectionMaxEntries = mSavedMaxEntries;
        cfg.diaryInjectionMinRelatedness = mSavedMinRelatedness;
        cfg.diaryInjectionCooldown = mSavedCooldown;
        cfg.diaryInjectionMaxChars = mSavedMaxChars;
        cfg.diaryInjectionNames = mSavedNames;
        cfg.diaryInjectionNameChars = mSavedNameChars;
        cfg.diaryInjectionReasoning = mSavedReasoning;
        cfg.diaryInjectionReasoningMinRelatedness = mSavedReasoningMinRelatedness;
        cfg.diaryInjectionMaxAgeDays = mSavedMaxAgeDays;
        cfg.pageInjectionMaxChars = mSavedPageInjectionBudget;
        cfg.diaryInjectionShortAliases = mSavedShortAliases;
        cfg.diaryInjectionShortAliasTopK = mSavedShortAliasTopK;
        cfg.diaryInjectionSemanticPages = mSavedSemanticPages;
    }

    void saveEntry(const AString& id, const AString& body, std::valarray<double> embedding) {
        mApp->diary().save(Diary::EntryEx {
          .id = id,
          .metadata = {
            .embedding = std::move(embedding),
          },
          .freeformBody = body,
        });
    }

    void savePage(const AString& title, AStringVector aliases, const AString& note) {
        mApp->diary().pages().save(Pages::Page {
          .title = title,
          .aliases = std::move(aliases),
          .note = note,
        });
    }

    // The embedding mock keyed by the exact input text: an input found in vectorsByInput gets its vector,
    // anything else an orthogonal fallback. Every embedded input is recorded in mEmbedded.
    AVector<AString> mEmbedded;
    void embedByInput(AMap<AString, std::valarray<double>> vectorsByInput) {
        ON_CALL(*mOpenAI, embedding(testing::_, testing::_))
            .WillByDefault([this, vectorsByInput = std::move(vectorsByInput)](const IOpenAIChat::Params&, AString input) {
                mEmbedded << input;
                if (auto it = vectorsByInput.find(input); it != vectorsByInput.end()) {
                    return AFuture<std::valarray<double>>::fromValue(it->second);
                }
                return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 0.0, 1.0, 0.0 });
            });
    }

    // How many times this exact embedding input was requested.
    [[nodiscard]]
    int embeddedCount(AStringView input) const {
        return int(std::count(mEmbedded.begin(), mEmbedded.end(), AString(input)));
    }

    // Lets a detached coroutine (the page-vector warm-up) resume until the predicate holds: its
    // continuation is enqueued onto the current thread's message queue. AThread::processMessages() never
    // blocks; AEventLoop::iteration() would - it waits for an event once the queues run dry.
    template <typename Pred>
    void spinUntil(Pred&& predicate, int iterations = 10000) {
        for (int i = 0; i < iterations && !predicate(); ++i) {
            AThread::processMessages();
        }
    }

    // One fresh DiaryInjection per call: enough for a single build(). A test that needs the cooldown
    // ring to persist across builds constructs the DiaryInjection itself.
    AString buildInjection(const IOpenAIChat::Session& session) {
        DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });
        return util::await_synchronously(injection.build(session));
    }

    void processNotification(const AString& message) {
        // the manager moves the handle out of its queue as soon as a worker takes it, so copy the
        // future out immediately
        auto onProcessed = mApp->notificationManager().passNotificationToAI({ .message = message }).onProcessed.future;
        mAsync << onProcessed;
        for (int i = 0; i < 100000 && !mAsync.empty(); ++i) {
            mLoop.iteration();
        }
        ASSERT_TRUE(onProcessed.hasValue()) << "notification was not processed";
    }

    void processNotification(NotificationManager::Notification notification) {
        // the manager moves the handle out of its queue as soon as a worker takes it, so copy the
        // future out immediately
        auto onProcessed = mApp->notificationManager().passNotificationToAI(std::move(notification)).onProcessed.future;
        mAsync << onProcessed;
        for (int i = 0; i < 100000 && !mAsync.empty(); ++i) {
            mLoop.iteration();
        }
        ASSERT_TRUE(onProcessed.hasValue()) << "notification was not processed";
    }

    [[nodiscard]]
    const IOpenAIChat::Session& capturedSession(size_t index) const {
        return mCaptured[index].session;
    }

    APath mTestDir;
    _<OpenAIMock> mOpenAI;
    _<RecallTestApp> mApp;
    AEventLoop mLoop;
    IEventLoop::Handle mLoopHandle { &mLoop };
    AAsyncHolder mAsync;
    AVector<CapturedRequest> mCaptured;

    size_t mSavedMaxEntries = 0;
    float mSavedMinRelatedness = 0;
    size_t mSavedCooldown = 0;
    size_t mSavedMaxChars = 0;
    bool mSavedNames = false;
    size_t mSavedNameChars = 0;
    bool mSavedReasoning = false;
    float mSavedReasoningMinRelatedness = 0;
    size_t mSavedMaxAgeDays = 0;
    int mSavedPageInjectionBudget = 0;
    bool mSavedShortAliases = false;
    size_t mSavedShortAliasTopK = 0;
    bool mSavedSemanticPages = false;
};

// ---------------------------------------------------------------------------
// With every trigger off (maxEntries = 0 and both page triggers off) the
// injection is really off: no embedding request, context untouched.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, ToolSchemaStaysFixedWhenAnActionBecomesAvailable) {
    AStringVector schemas;
    int callsExecuted = 0;
    mApp->draftActionAvailable = false;
    mApp->draftAction = [&callsExecuted](OpenAITools::Ctx) -> AFuture<AString> {
        ++callsExecuted;
        co_return "Action executed.";
    };
    EXPECT_CALL(*mOpenAI, chatStreaming(testing::_, testing::_)).Times(4).WillRepeatedly(
        [&](IOpenAIChat::Params params, IOpenAIChat::Session session) {
            schemas << AJson::toString(params.tools);
            mCaptured << CapturedRequest { .session = std::move(session) };
            return schemas.size() % 2 == 1 ? makeToolCallResponse("draft_action", "{}") : makeWaitToolCallResponse();
        });

    processNotification(AString("Read-only conversation"));
    EXPECT_EQ(callsExecuted, 0);
    mApp->draftActionAvailable = true;
    processNotification(AString("Writable conversation"));

    EXPECT_EQ(callsExecuted, 1);
    EXPECT_EQ(mApp->registrations, 1);
    ASSERT_EQ(schemas.size(), 4u);
    EXPECT_TRUE(schemas.front().contains("draft_action"));
    EXPECT_THAT(schemas, testing::Each(schemas.front()));
    EXPECT_TRUE(capturedSession(1).back().content.contains("is not currently available"));
    EXPECT_TRUE(capturedSession(3).back().content.contains("Action executed."));
}

TEST_F(WorkerDiaryInjectionTest, RetriesTextAsAnAssistantDraftAndDispatchesTheCall) {
    setKnobs(0, 0.8f, 20, 500);
    int actions = 0;
    mApp->finalAction = [&](OpenAITools::Ctx ctx) -> AFuture<AString> {
        EXPECT_EQ(ctx.args["text"].asString(), "Draft reply.");
        ++actions;
        co_return "Action executed.";
    };
    AStringVector schemas;
    EXPECT_CALL(*mOpenAI, chatStreaming(testing::_, testing::_)).Times(3).WillRepeatedly(
        [&](IOpenAIChat::Params params, IOpenAIChat::Session session) {
            schemas << AJson::toString(params.tools);
            mCaptured << CapturedRequest { .session = std::move(session) };
            if (mCaptured.size() == 1) {
                return makeTextResponse("Draft reply.");
            }
            if (mCaptured.size() == 2) {
                return makeToolCallResponse("final_action", R"({"text":"Draft reply."})");
            }
            return makeWaitToolCallResponse();
        });

    processNotification("First notification");

    EXPECT_EQ(actions, 1);
    ASSERT_EQ(mCaptured.size(), 3u);
    EXPECT_THAT(schemas, testing::Each(schemas.front()));
    const auto& original = capturedSession(0);
    const auto& retry = capturedSession(1);
    ASSERT_EQ(retry.size(), original.size() + 2);
    EXPECT_EQ(retry.at(original.size() - 1).content, original.back().content);
    EXPECT_EQ(retry.at(original.size()).role, IOpenAIChat::Message::Role::ASSISTANT);
    EXPECT_EQ(retry.at(original.size()).content, "Draft reply.");
    EXPECT_TRUE(retry.at(original.size()).tool_calls.empty());
    EXPECT_EQ(retry.back().role, IOpenAIChat::Message::Role::USER);
    EXPECT_TRUE(retry.back().content.contains("call the available messaging tool"));
    const auto& following = capturedSession(2);
    ASSERT_EQ(following.size(), original.size() + 2);
    EXPECT_TRUE(following.at(original.size()).content.empty());
    EXPECT_TRUE(following.back().content.contains("Action executed."));
}

TEST_F(WorkerDiaryInjectionTest, DropsThePrivateDraftAfterOneUnsuccessfulRetry) {
    setKnobs(0, 0.8f, 20, 500);
    EXPECT_CALL(*mOpenAI, chatStreaming(testing::_, testing::_)).Times(3).WillRepeatedly(
        [&](IOpenAIChat::Params, IOpenAIChat::Session session) {
            mCaptured << CapturedRequest { .session = std::move(session) };
            return mCaptured.size() <= 2 ? makeTextResponse("Draft reply.") : makeWaitToolCallResponse();
        });

    processNotification("First notification");
    ASSERT_EQ(mCaptured.size(), 2u);
    processNotification("Next notification");
    ASSERT_EQ(mCaptured.size(), 3u);
    const auto& following = capturedSession(2);
    EXPECT_EQ(following.size(), capturedSession(0).size() + 1);
    EXPECT_TRUE(following.back().content.startsWith("Next notification\n"));
    EXPECT_FALSE(std::ranges::any_of(following, [](const auto& message) {
        return message.content.contains("Draft reply.") || message.content.contains("call the available messaging tool");
    }));
}

TEST_F(WorkerDiaryInjectionTest, DisabledWhenMaxEntriesIsZero) {
    setKnobs(0, 0.8f, 20, 500);
    setNameKnobs(false, 300);   // off by default no more: the OFF behaviour is asserted explicitly
    setShortAliasKnobs(false, 10);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });

    EXPECT_CALL(*mOpenAI, embedding(testing::_, testing::_)).Times(0);

    processNotification("я сегодня покушал салатик");

    ASSERT_EQ(mCaptured.size(), 1u);
    const auto& content = capturedSession(0).last().content;
    EXPECT_TRUE(content.contains("я сегодня покушал салатик"));
    EXPECT_EQ(occurrences(content, "<diary_entry id="), 0u);
}

// ---------------------------------------------------------------------------
// Up to N cards are injected into the last message only.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, InjectsSingleMostRelatedEntry) {
    setKnobs(1, 0.8f, 20, 500);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    saveEntry(ID_B, "Wrecking ball memory\nA wrecking ball ruined our old canteen last spring.", { 0.8, 0.6, 0.0 });
    saveEntry(ID_C, "Unrelated note\nCompletely different topic about trains.", { -1.0, 0.0, 0.0 });

    processNotification("я сегодня покушал салатик");

    ASSERT_EQ(mCaptured.size(), 1u);
    const auto& content = capturedSession(0).last().content;
    // exactly one card, and it is the most related one
    ASSERT_EQ(occurrences(content, "<diary_entry id="), 1u);
    EXPECT_TRUE(content.contains(ID_A));
    EXPECT_TRUE(content.contains("rel=1.00"));
    EXPECT_TRUE(content.contains("Canteen salad story"));
    EXPECT_TRUE(content.contains("diary_read({}) opens the full entry; diary_search searches more"_format(ID_A)));
    EXPECT_FALSE(content.contains(ID_B));
    EXPECT_FALSE(content.contains("Unrelated note"));
    // the original message is still there, right after the card
    EXPECT_TRUE(content.contains("я сегодня покушал салатик"));
}

// ---------------------------------------------------------------------------
// A diary card lives exactly one turn: after the second notification the first
// turn's user message is back to the exact text that was appended (no cards),
// and the second turn's message carries its own cards. Everything before the
// card-carrying message stays byte-for-byte identical.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, CardsLiveOneTurn) {
    setKnobs(1, 0.8f, 20, 500);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    saveEntry(ID_B, "Wrecking ball memory\nA wrecking ball ruined our old canteen last spring.", { 0.8, 0.6, 0.0 });

    processNotification("я сегодня покушал салатик");
    processNotification("а теперь про наш сносимый дом");

    ASSERT_EQ(mCaptured.size(), 2u);
    const auto& first = capturedSession(0);
    const auto& second = capturedSession(1);
    ASSERT_EQ(first.size(), 1u);
    ASSERT_EQ(second.size(), 4u);   // user, assistant (tool_calls), tool result, user

    // turn 1: the user message carried the card
    ASSERT_EQ(occurrences(first.last().content, "<diary_entry id="), 1u);
    ASSERT_TRUE(first.last().content.contains(ID_A));

    // turn 2: the first turn's message is back to what was appended before the injection (the
    // notification pipeline adds the "Current time" line to every message): no cards in front, and
    // the rest of the message survived byte-for-byte as the tail of the injected message
    ASSERT_EQ(second[0].role, IOpenAIChat::Message::Role::USER);
    EXPECT_TRUE(second[0].content.startsWith("я сегодня покушал салатик"));
    EXPECT_EQ(occurrences(second[0].content, "<diary_entry id="), 0u);
    EXPECT_TRUE(first.last().content.endsWith(second[0].content));
    EXPECT_GT(first.last().content.length(), second[0].content.length());

    // the second turn's message carries its own cards only: exactly one card in the whole context
    ASSERT_EQ(second.last().role, IOpenAIChat::Message::Role::USER);
    EXPECT_TRUE(second.last().content.startsWith("<diary_entry id="));
    EXPECT_TRUE(second.last().content.contains(ID_B));
    EXPECT_EQ(cardCount(second), 1u);
}

// ---------------------------------------------------------------------------
// A turn's cards survive all the tool-call rounds of that turn: a tool round
// does not strip them.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, CardsSurviveToolRounds) {
    setKnobs(1, 0.8f, 20, 500);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });

    // first LLM round calls a tool; the second answers with `wait`, ending the turn
    ON_CALL(*mOpenAI, chatStreaming(testing::_, testing::_)).WillByDefault([this](IOpenAIChat::Params, IOpenAIChat::Session session) {
        mCaptured << CapturedRequest { .session = std::move(session) };
        if (mCaptured.size() == 1) {
            return makeToolCallResponse("diary_read", R"({"note": "1700000001"})");
        }
        return makeWaitToolCallResponse();
    });

    processNotification("я сегодня покушал салатик");

    ASSERT_EQ(mCaptured.size(), 2u);
    // the first round saw the cards
    ASSERT_EQ(mCaptured[0].session.size(), 1u);
    EXPECT_EQ(occurrences(mCaptured[0].session.last().content, "<diary_entry id="), 1u);
    // the follow-up round reuses the injected user message verbatim: a tool round neither strips
    // the cards nor injects again (the tool result carries its own <diary_entry> markup for the
    // opened entry, so only the user message is counted here)
    ASSERT_EQ(mCaptured[1].session.size(), 3u);   // user, assistant (tool_calls), tool result
    EXPECT_EQ(mCaptured[1].session.first().content, mCaptured[0].session.last().content);
    EXPECT_TRUE(mCaptured[1].session.first().content.startsWith("<diary_entry id="));
}

TEST_F(WorkerDiaryInjectionTest, StreamingReasoningReplaysBeforeDispatchingActions) {
    setKnobs(0, 0.8f, 20, 500);
    setNameKnobs(false, 300);
    setShortAliasKnobs(false, 10);
    auto& cfg = const_cast<Config&>(config());
    const auto oldStreamingRecall = std::exchange(cfg.diaryInjectionStreamingReasoning, true);
    const auto oldRounds = std::exchange(cfg.diaryInjectionReasoningContinuationRounds, 0);
    AUI_DEFER {
        cfg.diaryInjectionStreamingReasoning = oldStreamingRecall;
        cfg.diaryInjectionReasoningContinuationRounds = oldRounds;
    };
    cfg.diaryInjectionSemanticPages = true;
    const AString notification = "Oh, really";
    const AString fact = "Morgan and I released the puzzle game together.";
    const AString thought = "Morgan just said he made a game. It was about me.";
    savePage("Workshop journal", {}, fact);
    embedByInput({ { "Workshop journal\n" + fact, queryVector() },
                   { "Morgan just said he made a game", queryVector() },
                   { "said he made a game. It was", queryVector() } });
    ASSERT_EQ(util::await_synchronously(mApp->diary().warmPageVectors()).embedded, 1u);

    int verifierCalls = 0;
    int discardedActions = 0;
    int sentActions = 0;
    ON_CALL(*mOpenAI, chatStreaming(testing::_, testing::_))
        .WillByDefault([&](IOpenAIChat::Params params, IOpenAIChat::Session session) {
            if (params.responseFormat) {
                ++verifierCalls;
                const auto input = AJson::fromString(session.back().content);
                EXPECT_EQ(input["current_reasoning"].asString(), thought);
                EXPECT_EQ(input["opening_span"].asInt(), 1);
                EXPECT_EQ(input["candidates"][0]["title"].asString(), "Workshop journal");
                EXPECT_EQ(input["candidates"][0]["span_ids"][0].asInt(), 1);
                return makeVerifiedPageResponse("Workshop journal", fact);
            }
            mCaptured << CapturedRequest { .session = std::move(session) };
            if (mCaptured.size() == 1) {
                auto stream = makeToolCallResponse("draft_action", "{}");
                auto finalResponse = *stream->response;
                stream->response = IOpenAIChat::Response{};
                auto completed = ManualFuture<>::create();
                stream->completed = completed.future;
                AThread::current()->enqueue([&, stream, completed = std::move(completed),
                                             finalResponse = std::move(finalResponse)]() mutable {
                    finalResponse.choices.front().message.reasoning_content = "Morgan just said he made a ga";
                    stream->response = finalResponse;
                    EXPECT_EQ(embeddedCount("Morgan just said he made a ga"), 0);
                    finalResponse.choices.front().message.reasoning_content = "Morgan just said he made a game. ";
                    stream->response = finalResponse;
                    EXPECT_EQ(embeddedCount("Morgan just said he made a game"), 1);
                    EXPECT_FALSE(stream->completed.hasResult());
                    finalResponse.choices.front().message.reasoning_content = thought;
                    stream->response = std::move(finalResponse);
                    completed.resolve();
                });
                return stream;
            }
            if (mCaptured.size() == 2) {
                return makeToolCallResponse("final_action", "{}");
            }
            return makeWaitToolCallResponse();
        });

    mApp->draftAction = [&](OpenAITools::Ctx) -> AFuture<AString> {
        ++discardedActions;
        co_return "draft";
    };
    mApp->finalAction = [&](OpenAITools::Ctx) -> AFuture<AString> {
        ++sentActions;
        co_return "sent";
    };
    processNotification(notification);

    EXPECT_EQ(discardedActions, 0);
    EXPECT_EQ(sentActions, 1);
    EXPECT_EQ(verifierCalls, 1);
    ASSERT_EQ(mCaptured.size(), 3u);
    ASSERT_EQ(capturedSession(0).size(), capturedSession(1).size());
    EXPECT_EQ(capturedSession(0).sessionId, capturedSession(1).sessionId);
    EXPECT_TRUE(capturedSession(0).last().content.startsWith(notification));
    EXPECT_TRUE(capturedSession(1).last().content.startsWith("<system_reminder>\nA memory from your own diary"));
    EXPECT_TRUE(capturedSession(1).last().content.contains("<diary_page title=\"Workshop journal\">"));
    EXPECT_TRUE(capturedSession(1).last().content.endsWith(capturedSession(0).last().content));
    ASSERT_EQ(capturedSession(2).size(), 3u);
    EXPECT_EQ(capturedSession(2).first().content, capturedSession(1).first().content);

    processNotification(AString("Good night"));
    ASSERT_EQ(mCaptured.size(), 4u);
    EXPECT_TRUE(capturedSession(3).first().content.startsWith(notification));
    EXPECT_FALSE(capturedSession(3).first().content.contains("<diary_page"));
    EXPECT_EQ(verifierCalls, 1);
}

TEST_F(WorkerDiaryInjectionTest, StreamingReasoningContinuesThroughDistinctPagesWithoutDispatchingDraftTools) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(false, 300);
    setShortAliasKnobs(false, 10);
    auto& cfg = const_cast<Config&>(config());
    const auto oldStreamingRecall = std::exchange(cfg.diaryInjectionStreamingReasoning, true);
    const auto oldRounds = std::exchange(cfg.diaryInjectionReasoningContinuationRounds, 3);
    AUI_DEFER {
        cfg.diaryInjectionStreamingReasoning = oldStreamingRecall;
        cfg.diaryInjectionReasoningContinuationRounds = oldRounds;
    };
    cfg.diaryInjectionSemanticPages = true;
    const AString notification = "Guess what I made";
    const AString journal = "Workshop journal";
    const AString album = "Landscape album";
    const AString journalFact = "Morgan and I released the puzzle game together.";
    const AString albumFact = "Morgan painted a landscape yesterday.";
    const AString journalThought = "Morgan designed the puzzle game.";
    const AString albumThought = albumFact;
    const std::valarray<double> albumVector { 0.0, 0.0, 1.0 };
    savePage(journal, {}, journalFact);
    savePage(album, {}, albumFact);
    embedByInput(
        { { journal + "\n" + journalFact, queryVector() },
          { album + "\n" + albumFact, albumVector },
          { "Morgan designed the puzzle", queryVector() },
          { "Morgan painted a landscape", albumVector } });
    ASSERT_EQ(util::await_synchronously(mApp->diary().warmPageVectors()).embedded, 2u);

    int verifierCalls = 0;
    ON_CALL(*mOpenAI, chatStreaming(testing::_, testing::_)).WillByDefault([&](IOpenAIChat::Params params, IOpenAIChat::Session session) {
        if (params.responseFormat) {
            const bool firstPage = verifierCalls++ == 0;
            const auto& title = firstPage ? journal : album;
            EXPECT_TRUE(session.back().content.contains(title));
            return makeVerifiedPageResponse(title, firstPage ? journalFact : albumFact);
        }
        mCaptured << CapturedRequest { .session = std::move(session) };
        if (mCaptured.size() == 1) {
            auto draft = makeToolCallResponse("draft_action", "{}", journalThought);
            draft->response.writeScope()->choices.front().message.content = "Draft answer";
            return draft;
        }
        if (mCaptured.size() == 2) {
            return makeToolCallResponse("draft_action", "{}", albumThought);
        }
        if (mCaptured.size() == 3) {
            return makeToolCallResponse("final_action", "{}", journalThought);
        }
        return makeWaitToolCallResponse();
    });

    int finalActions = 0;
    mApp->draftAction = [](OpenAITools::Ctx) -> AFuture<AString> {
        ADD_FAILURE() << "Draft action was dispatched";
        co_return "draft";
    };
    mApp->finalAction = [&](OpenAITools::Ctx ctx) -> AFuture<AString> {
        ++finalActions;
        EXPECT_EQ(ctx.temporaryContext.size(), 1u);
        EXPECT_EQ(ctx.temporaryContext.last().content, capturedSession(0).last().content);
        co_return "sent";
    };
    processNotification(notification);

    ASSERT_EQ(mCaptured.size(), 4u);
    EXPECT_EQ(verifierCalls, 2);
    EXPECT_EQ(finalActions, 1);
    ASSERT_EQ(capturedSession(1).size(), 3u);
    ASSERT_EQ(capturedSession(2).size(), 5u);
    EXPECT_EQ(capturedSession(2)[0].content, capturedSession(0).last().content);
    EXPECT_EQ(capturedSession(2).sessionId, capturedSession(0).sessionId);
    const auto wire = aui::to_json(capturedSession(2));
    for (const auto i : { 1u, 3u }) {
        EXPECT_EQ(wire[i]["role"].asString(), "assistant");
        EXPECT_EQ(wire[i]["reasoning_content"].asString(), i == 1 ? journalThought : albumThought);
        EXPECT_TRUE(wire[i]["content"].asString().empty());
        EXPECT_FALSE(wire[i].contains("tool_calls"));
        const auto& recollection = capturedSession(2)[i + 1].content;
        EXPECT_TRUE(recollection.startsWith("<system_reminder>\nA memory from your own diary"));
        EXPECT_TRUE(recollection.contains(i == 1 ? journalFact : albumFact));
        EXPECT_TRUE(recollection.endsWith("</diary_page>\n</system_reminder>\n"));
    }
    ASSERT_EQ(capturedSession(3).size(), 7u);
    EXPECT_EQ(capturedSession(3)[4].content, capturedSession(2)[4].content);
    EXPECT_EQ(capturedSession(3)[5].tool_calls.front().function.name, "final_action");

    processNotification(AString("Good night"));
    ASSERT_EQ(mCaptured.size(), 5u);
    EXPECT_FALSE(AJson::toString(aui::to_json(capturedSession(4))).contains("A memory from your own diary"));
}

TEST_F(WorkerDiaryInjectionTest, StreamingReasoningKeepsTheDraftWhenContinuationIsTruncated) {
    setKnobs(0, 0.8f, 20, 500);
    setNameKnobs(false, 300);
    setShortAliasKnobs(false, 10);
    auto& cfg = const_cast<Config&>(config());
    const auto oldStreamingRecall = std::exchange(cfg.diaryInjectionStreamingReasoning, true);
    const auto oldRounds = std::exchange(cfg.diaryInjectionReasoningContinuationRounds, 1);
    AUI_DEFER {
        cfg.diaryInjectionStreamingReasoning = oldStreamingRecall;
        cfg.diaryInjectionReasoningContinuationRounds = oldRounds;
    };
    cfg.diaryInjectionSemanticPages = true;
    const AString title = "Workshop journal";
    const AString fact = "Morgan and I released the puzzle game together.";
    const AString thought = "Morgan designed the puzzle game.";
    savePage(title, {}, fact);
    embedByInput({ { title + "\n" + fact, queryVector() }, { "Morgan designed the puzzle", queryVector() } });
    ASSERT_EQ(util::await_synchronously(mApp->diary().warmPageVectors()).embedded, 1u);

    int verifierCalls = 0;
    ON_CALL(*mOpenAI, chatStreaming(testing::_, testing::_)).WillByDefault([&](IOpenAIChat::Params params, IOpenAIChat::Session session) {
        if (params.responseFormat) {
            ++verifierCalls;
            return makeVerifiedPageResponse(title, fact);
        }
        mCaptured << CapturedRequest { .session = std::move(session) };
        if (mCaptured.size() == 1) {
            return makeToolCallResponse("wait", "{}", thought);
        }
        if (mCaptured.size() == 2) {
            auto truncated = makeToolCallResponse("pause", "{}", "Truncated replay");
            truncated->response.writeScope()->choices.front().finish_reason = "length";
            return truncated;
        }
        return makeWaitToolCallResponse();
    });

    processNotification("Guess what I made");
    ASSERT_EQ(mCaptured.size(), 2u);
    EXPECT_EQ(verifierCalls, 1);
    EXPECT_TRUE(capturedSession(1).last().content.contains(fact));

    processNotification("Good night");
    ASSERT_EQ(mCaptured.size(), 3u);
    ASSERT_EQ(capturedSession(2).size(), 4u);
    EXPECT_FALSE(AJson::toString(aui::to_json(capturedSession(2))).contains("A memory from your own diary"));
    EXPECT_EQ(capturedSession(2)[1].reasoning, thought);
}

TEST_F(WorkerDiaryInjectionTest, StreamingReasoningVerifiesRankedPageWhenSearchTimesOut) {
    const AString title = "Workshop journal";
    const AString fact = "Morgan and I released the puzzle game together.";
    const AString opening = "Morgan just said he ";
    auto blocked = ManualFuture<std::valarray<double>>::create();
    AUI_DEFER {
        blocked.future.cancel();
        AThread::processMessages();
    };
    ON_CALL(*mOpenAI, embedding(testing::_, testing::_))
        .WillByDefault([pending = blocked.future](const IOpenAIChat::Params&, AString input) {
            if (input == "said he made a") {
                return pending;
            }
            return AFuture<std::valarray<double>>::fromValue(queryVector());
        });
    EXPECT_CALL(*mOpenAI, chatStreaming(testing::_, testing::_))
        .WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session session) {
            EXPECT_TRUE(session.back().content.contains(title));
            return makeVerifiedPageResponse(title, fact);
        });

    ReasoningRecall recall(
        mOpenAI,
        { {
          .fileName = title,
          .title = title,
          .text = fact,
          .excerpt = fact,
          .vector = queryVector(),
        } });
    recall.observe(opening);
    const auto result = util::await_synchronously(recall.finish(opening + "made a game"));

    EXPECT_TRUE(result.searchTimedOut);
    EXPECT_FALSE(result.embeddingFailed);
    EXPECT_EQ(result.searched, 1u);
    EXPECT_LT(result.searched, result.windows);
    EXPECT_EQ(result.candidates, 1u);
    ASSERT_TRUE(result.match);
    EXPECT_EQ(result.match->fileName, title);
    EXPECT_EQ(result.match->quote, fact);
}

TEST_F(WorkerDiaryInjectionTest, StreamingReasoningUsesWiderStrideAndIncludesFinalWindow) {
    embedByInput({});
    ReasoningRecall recall(
        mOpenAI,
        { {
          .fileName = "Workshop journal",
          .title = "Workshop journal",
          .vector = queryVector(),
        } });
    const AString opening = "w1 w2 w3 w4 w5 w6 w7 w8 w9 w10 w11 w12 w13 w14 w15 w16 w17 w18 w19 w20 w21 w22 w23 w24 ";
    recall.observe(opening);
    EXPECT_EQ(embeddedCount("w15 w16 w17 w18 w19 w20 w21"), 1);
    EXPECT_EQ(embeddedCount("w17 w18 w19 w20 w21 w22 w23"), 1);

    recall.observe(opening + "w25 w26 w27 w28 w29 ");
    EXPECT_EQ(embeddedCount("w19 w20 w21 w22 w23 w24 w25"), 0);
    EXPECT_EQ(embeddedCount("w21 w22 w23 w24 w25 w26 w27"), 1);
    EXPECT_EQ(embeddedCount("w23 w24 w25 w26 w27 w28 w29"), 0);

    const auto result = util::await_synchronously(recall.finish(opening + "w25 w26 w27 w28 w29 w30"));
    EXPECT_EQ(embeddedCount("w24 w25 w26 w27 w28 w29 w30"), 1);
    EXPECT_FALSE(result.searchTimedOut);
    EXPECT_EQ(result.searched, result.windows);
}

TEST_F(WorkerDiaryInjectionTest, StreamingReasoningRequiresGroundedEvidenceWithoutRetrying) {
    const AString title = "Workshop journal";
    const AString fact = "Morgan and I released the puzzle game together.";
    const AString thought = "Morgan designed the puzzle game.";
    const AString unrelated = "Morgan painted a landscape yesterday.";
    const AVector<AJson::Object> rejectedChecks {
        { { "lookup", false }, { "page", title }, { "quote", fact }, { "reason_span", 1 } },
        { { "lookup", true }, { "page", "Other page" }, { "quote", fact }, { "reason_span", 1 } },
        { { "lookup", true }, { "page", title }, { "quote", unrelated }, { "reason_span", 1 } },
        { { "lookup", true }, { "page", title }, { "quote", fact }, { "reason_span", 3 } },
        { { "lookup", true }, { "page", title }, { "quote", fact }, { "reason_span", "1" } },
        { { "page", title } },
    };
    for (const auto& check : rejectedChecks) {
        SCOPED_TRACE(AJson::toString(check));
        EXPECT_CALL(*mOpenAI, chatStreaming(testing::_, testing::_))
            .WillOnce([&] { return makeTextResponse(AJson::toString(check)); });
        ReasoningRecall recall(
            mOpenAI,
            { {
              .fileName = title,
              .title = title,
              .text = fact,
              .excerpt = fact,
              .vector = queryVector(),
            } });
        const auto result = util::await_synchronously(recall.finish(thought));
        EXPECT_EQ(result.candidates, 1u);
        EXPECT_FALSE(result.match);
        ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(mOpenAI.get()));
    }
}

TEST_F(WorkerDiaryInjectionTest, StreamingReasoningRejectsWitnessFromADifferentPage) {
    const AString journal = "Workshop journal";
    const AString album = "Landscape album";
    const AString journalFact = "Morgan and I released the puzzle game together.";
    const AString albumFact = "Quinn painted a landscape yesterday.";
    const std::valarray<double> albumVector { 0.0, 0.0, 1.0 };
    embedByInput({ { "Morgan designed the puzzle", queryVector() },
                   { "painted a landscape yesterday", albumVector } });
    EXPECT_CALL(*mOpenAI, chatStreaming(testing::_, testing::_))
        .WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session session) {
            const auto payload = AJson::fromString(session.back().content);
            const auto& candidates = payload["candidates"].asArray();
            const auto otherPage = std::ranges::find_if(candidates, [&](const AJson& candidate) {
                return candidate["title"].asString() == album;
            });
            if (otherPage == candidates.end() || (*otherPage)["span_ids"].asArray().size() < 2) {
                ADD_FAILURE() << "The album should have its own matching window";
                return makeTextResponse("{}");
            }
            const auto wrongSpan = (*otherPage)["span_ids"][1].asInt();
            EXPECT_EQ(payload["reason_spans"][wrongSpan - 1].asString(), "painted a landscape yesterday");
            return makeVerifiedPageResponse(journal, journalFact, wrongSpan);
        });

    ReasoningRecall recall(
        mOpenAI,
        { {
           .fileName = journal,
           .title = journal,
           .text = journalFact,
           .excerpt = journalFact,
           .vector = queryVector(),
         },
          {
           .fileName = album,
           .title = album,
           .text = albumFact,
           .excerpt = albumFact,
           .vector = albumVector,
         } });
    const auto result = util::await_synchronously(recall.finish("Morgan designed the puzzle game. " + albumFact));
    EXPECT_EQ(result.candidates, 2u);
    EXPECT_FALSE(result.match);
}

// ---------------------------------------------------------------------------
// The combined dump never sees the cards and saves each output in its own destination.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, DumpNeverSeesCards) {
    setKnobs(1, 0.8f, 20, 500);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });

    processNotification("msg1");
    ASSERT_EQ(mCaptured.size(), 1u);
    ASSERT_EQ(occurrences(capturedSession(0).last().content, "<diary_entry id="), 1u) << "precondition";

    const auto workingMemoryPath = mTestDir / "working_memory.md";
    AFileOutputStream(workingMemoryPath) << "- Send the workshop schedule.";
    const AString updatedMemory = "- Send the workshop schedule.\n- Draft the room layout.";
    EXPECT_CALL(*mOpenAI, chatStreaming(testing::_, testing::_))
        .WillOnce([this, &updatedMemory](const IOpenAIChat::Params&, IOpenAIChat::Session session) {
            mCaptured << CapturedRequest { .session = std::move(session) };
            return makeTextResponse("<diary_dump>\nPage: Workshop layout\n\nThe workshop has a new floor plan."
                                    "\n</diary_dump>\n<working_memory>\n" + updatedMemory + "\n</working_memory>");
        });

    auto dump = mApp->diaryDumpMessages();
    mAsync << dump;
    for (int i = 0; i < 100000 && !mAsync.empty(); ++i) {
        mLoop.iteration();
    }
    ASSERT_TRUE(dump.hasValue()) << "dump did not finish";

    ASSERT_EQ(mCaptured.size(), 2u);
    for (const auto& message : mCaptured[1].session) {
        EXPECT_EQ(occurrences(message.content, "<diary_entry id="), 0u);
    }
    EXPECT_TRUE(mCaptured[1].session.last().content.contains("- Send the workshop schedule."));
    ASSERT_EQ(mApp->diary().pages().list().size(), 1u);
    EXPECT_EQ(mApp->diary().pages().list().front().title, "Workshop layout");
    EXPECT_EQ(mApp->diary().list().size(), 1u);
    EXPECT_EQ(AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(workingMemoryPath))), updatedMemory);
}

TEST_F(WorkerDiaryInjectionTest, DumpPreservesWorkingMemoryWhenRecoveryFails) {
    const auto workingMemoryPath = mTestDir / "working_memory.md";
    const AString previousMemory = "- Send the workshop schedule.";
    AFileOutputStream(workingMemoryPath) << previousMemory;
    IOpenAIChat::Session conversation {
        { .role = IOpenAIChat::Message::Role::USER, .content = "Here's the new workshop schedule." },
    };
    EXPECT_CALL(*mOpenAI, chatStreaming(testing::_, testing::_))
        .WillOnce([&](const IOpenAIChat::Params&, const IOpenAIChat::Session& session) {
            EXPECT_EQ(session.size(), 2u);
            EXPECT_TRUE(session.last().content.contains(previousMemory));
            return makeTextResponse("<diary_dump>\n# Workshop schedule\nThe schedule was agreed today."
                                    "\n</diary_dump>\n<working_memory>\nTruncated memory");
        })
        .WillOnce([&](const IOpenAIChat::Params&, const IOpenAIChat::Session& session) {
            EXPECT_EQ(session.size(), 2u);
            EXPECT_TRUE(session.last().content.contains(previousMemory));
            EXPECT_FALSE(session.last().content.contains("<diary_dump>"));
            return makeToolCallResponse("diary_read", "{}");
        });

    util::await_synchronously(mApp->diaryDumpMessages(conversation));
    EXPECT_TRUE(conversation.empty());
    ASSERT_EQ(mApp->diary().list().size(), 1u);
    EXPECT_TRUE(mApp->diary().entryTextForModel(mApp->diary().list().front()).contains("The schedule was agreed"));
    EXPECT_EQ(AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(workingMemoryPath))), previousMemory);
}

TEST_F(WorkerDiaryInjectionTest, DumpRecoversOnlyMissingDiarySection) {
    IOpenAIChat::Session conversation {
        { .role = IOpenAIChat::Message::Role::USER, .content = "Here's the new workshop schedule." },
    };
    EXPECT_CALL(*mOpenAI, chatStreaming(testing::_, testing::_))
        .WillOnce([] {
            return makeTextResponse("Loose draft that must not be archived.\n"
                                    "<working_memory>\n- Send the schedule.\n</working_memory>");
        })
        .WillOnce([](const IOpenAIChat::Params&, const IOpenAIChat::Session& session) {
            EXPECT_EQ(session.size(), 2u);
            EXPECT_FALSE(session.last().content.contains("<working_memory>"));
            return makeTextResponse("# Workshop schedule\nThe schedule was agreed today.");
        });

    util::await_synchronously(mApp->diaryDumpMessages(conversation));
    ASSERT_EQ(mApp->diary().list().size(), 1u);
    EXPECT_TRUE(mApp->diary().entryTextForModel(mApp->diary().list().front()).contains("The schedule was agreed"));
    EXPECT_EQ(AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(mTestDir / "working_memory.md"))),
              "- Send the schedule.");
}

// ---------------------------------------------------------------------------
// A user message that itself begins with text equal to a card (the user pasted
// a card back) is not modified when nothing was injected by the Worker.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, UserCardLookalikeIsNotTouched) {
    setKnobs(0, 0.8f, 20, 500);
    const AString pastedCard =
        "<diary_entry id=1700000009 rel=1.00>\nsalad\nentry_read(1700000009) opens the full entry; "
        "diary_search searches more\n</diary_entry>\nand my actual question about the salad";

    processNotification(pastedCard);

    ASSERT_EQ(mCaptured.size(), 1u);
    // the notification pipeline appends the "Current time" line to every message; apart from that
    // the user's pasted card is untouched - nothing was injected, so nothing may be stripped
    const auto& content = capturedSession(0).last().content;
    EXPECT_TRUE(content.startsWith(pastedCard));
    EXPECT_EQ(occurrences(content, "<diary_entry id="), 1u);
}

// ---------------------------------------------------------------------------
// An entry below the minimum relatedness is never injected.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, EntryBelowMinRelatednessIsNotInjected) {
    setKnobs(1, 0.8f, 20, 500);
    saveEntry(ID_C, "Unrelated note\nCompletely different topic about trains.", { -1.0, 0.0, 0.0 });

    // the lookup itself still runs (the embedding is requested), the filter drops the entry
    EXPECT_CALL(*mOpenAI, embedding(testing::_, testing::_)).Times(1);

    processNotification("я сегодня покушал салатик");

    ASSERT_EQ(mCaptured.size(), 1u);
    EXPECT_EQ(occurrences(capturedSession(0).last().content, "<diary_entry id="), 0u);
}

// ---------------------------------------------------------------------------
// The cooldown stops the same entry from coming back within the window, and
// lets it through again once the window has passed.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, CooldownBlocksRepeatedInjection) {
    setKnobs(1, 0.8f, 1, 500);
    // long bodies: a card never contains the whole body verbatim, so the verbatim filter cannot
    // mask the cooldown behaviour
    saveEntry(ID_A, AString("Canteen salad story\n") + repeat(800), { 1.0, 0.0, 0.0 });
    saveEntry(ID_B, AString("Wrecking ball memory\n") + repeat(800), { 0.8, 0.6, 0.0 });

    processNotification("msg1");
    processNotification("msg2");
    processNotification("msg3");

    ASSERT_EQ(mCaptured.size(), 3u);
    // turn 1: A wins (relatedness 1.0)
    EXPECT_TRUE(capturedSession(0).last().content.contains(ID_A));
    // turn 2: A is on cooldown, B is injected instead
    EXPECT_TRUE(capturedSession(1).last().content.contains(ID_B));
    EXPECT_FALSE(capturedSession(1).last().content.contains(ID_A));
    // turn 3: the cooldown window has passed, A is remembered again
    EXPECT_TRUE(capturedSession(2).last().content.contains(ID_A));
    EXPECT_FALSE(capturedSession(2).last().content.contains(ID_B));
}

// ---------------------------------------------------------------------------
// An entry whose body is already in the context verbatim is skipped.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, VerbatimEntryIsSkipped) {
    setKnobs(1, 0.8f, 20, 500);
    // short single-line body: the first card carries it verbatim
    saveEntry(ID_A, "just a salad story", { 1.0, 0.0, 0.0 });

    // one embedding per notification: the lookup runs twice, the entry passes the second time only
    // through the verbatim filter
    EXPECT_CALL(*mOpenAI, embedding(testing::_, testing::_)).Times(2);

    processNotification("msg1");
    processNotification("msg2");

    ASSERT_EQ(mCaptured.size(), 2u);
    EXPECT_EQ(occurrences(capturedSession(0).last().content, "<diary_entry id="), 1u);
    EXPECT_EQ(occurrences(capturedSession(1).last().content, "<diary_entry id="), 0u);
}

// ---------------------------------------------------------------------------
// The injection does not touch usage counters, lastUsed or the diary cache.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, UsageCountersAreUntouched) {
    setKnobs(1, 0.8f, 20, 500);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });

    processNotification("msg1");

    ASSERT_EQ(mCaptured.size(), 1u);
    EXPECT_TRUE(capturedSession(0).last().content.contains(ID_A)) << "precondition: the entry was injected";

    // the entry is still in the diary (was not unloaded) and its metadata is intact
    const auto& list = mApp->diary().list();
    auto it = std::find_if(list.begin(), list.end(), [](const Diary::EntryEx& e) { return e.id == ID_A; });
    ASSERT_NE(it, list.end());
    EXPECT_EQ(it->metadata.usageCount, 0);
    EXPECT_TRUE(it->metadata.lastUsed == "never") << "lastUsed = " << it->metadata.lastUsed;
    EXPECT_EQ(it->metadata.score, 0.f);
}

// ---------------------------------------------------------------------------
// An entry whose body contains leaked tool-call markup (U+FF5C) is never injected.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, FullwidthVerticalBarEntryIsNotInjected) {
    setKnobs(1, 0.8f, 20, 500);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing ｜ about the salad incident.", { 1.0, 0.0, 0.0 });

    EXPECT_CALL(*mOpenAI, embedding(testing::_, testing::_)).Times(1);

    processNotification("msg1");

    ASSERT_EQ(mCaptured.size(), 1u);
    EXPECT_EQ(occurrences(capturedSession(0).last().content, "<diary_entry id="), 0u);
}

// ---------------------------------------------------------------------------
// The injected text is budgeted: a card carries at most max_chars of the body
// and never exceeds maxEntries * (max_chars + ~100) characters.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, CardIsBudgeted) {
    setKnobs(1, 0.8f, 20, 50);
    auto longBody = "Long story\n" + AString(repeat(1000));
    saveEntry(ID_A, longBody, { 1.0, 0.0, 0.0 });

    processNotification("msg1");

    ASSERT_EQ(mCaptured.size(), 1u);
    const auto& content = capturedSession(0).last().content;
    ASSERT_EQ(occurrences(content, "<diary_entry id="), 1u);
    const AStringView body = content;
    const auto start = body.find("<diary_entry");
    const auto end = body.find("</diary_entry>");
    ASSERT_NE(start, AStringView::npos);
    ASSERT_NE(end, AStringView::npos);
    const auto card = body.substr(start, end + std::string_view("</diary_entry>\n").length() - start);
    // 50 chars of body + the card furniture, matching INJECTION_CARD_FIXED_OVERHEAD in Worker.cpp
    EXPECT_LE(card.length(), 50u + 160u);
    EXPECT_FALSE(content.contains(longBody)) << "the whole entry must not leak into the context";
}

// ---------------------------------------------------------------------------
// The page trigger (misc.diary_injection_names): a page named by its alias
// and by its title (Cyrillic, case-insensitively) is injected as a
// <diary_page> card. With max_entries = 0 only page cards are built and the
// embedding endpoint is never touched.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, PageCardForNamedTitleAndAlias) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 300);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    savePage("Лиса Хитрюга", { "Рыжая бестия" }, "Соседка сверху. Кормит голубей с балкона.");

    EXPECT_CALL(*mOpenAI, embedding(testing::_, testing::_)).Times(0);

    // the alias triggers, the card carries the page title
    processNotification("а что за Рыжая бестия опять шумит?");
    ASSERT_EQ(mCaptured.size(), 1u);
    const auto& first = capturedSession(0).last().content;
    EXPECT_TRUE(first.startsWith("<diary_page title=\"Лиса Хитрюга\">")) << first;
    EXPECT_TRUE(first.contains("Соседка сверху. Кормит голубей с балкона."));
    EXPECT_TRUE(first.contains("diary_read(\"Лиса Хитрюга\") opens the full page"));
    EXPECT_TRUE(first.contains("</diary_page>"));
    EXPECT_EQ(occurrences(first, "<diary_page title="), 1u);
    EXPECT_EQ(occurrences(first, "<diary_entry id="), 0u);
    // the original message is still there, right after the card
    EXPECT_TRUE(first.contains("а что за Рыжая бестия опять шумит?"));

    // the title triggers too, case-insensitively (Cyrillic)
    processNotification("где сейчас ЛИСА ХИТРЮГА?");
    ASSERT_EQ(mCaptured.size(), 2u);
    const auto& second = capturedSession(1).last().content;
    EXPECT_EQ(occurrences(second, "<diary_page title="), 1u);
    EXPECT_TRUE(second.contains("<diary_page title=\"Лиса Хитрюга\">"));
}

// ---------------------------------------------------------------------------
// A page name standing inside a longer word never triggers.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, PageNameInsideWordDoesNotTrigger) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 300);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    savePage("Салат", {}, "Оливье на ПМЖ.");

    processNotification("я съел вкусный салатик");
    ASSERT_EQ(mCaptured.size(), 1u);
    EXPECT_EQ(occurrences(capturedSession(0).last().content, "<diary_page title="), 0u);

    processNotification("а вот и салат");
    ASSERT_EQ(mCaptured.size(), 2u);
    EXPECT_EQ(occurrences(capturedSession(1).last().content, "<diary_page title="), 1u);
}

// ---------------------------------------------------------------------------
// A name standing in a tag attribute (a sender name) or inside a
// <system_reminder> never triggers; the same name said plainly does.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, TagAttributeAndReminderDoNotTrigger) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 300);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    savePage("Лиса Хитрюга", {}, "Соседка сверху.");

    processNotification(
        "<message sender=\"Лиса Хитрюга\">\nкак дела?\n</message>\n"
        "<system_reminder>Лиса Хитрюга ждёт ответа</system_reminder>");
    ASSERT_EQ(mCaptured.size(), 1u);
    EXPECT_EQ(occurrences(capturedSession(0).last().content, "<diary_page title="), 0u) << capturedSession(0).last().content;

    processNotification("видела Лиса Хитрюга вчера");
    ASSERT_EQ(mCaptured.size(), 2u);
    EXPECT_EQ(occurrences(capturedSession(1).last().content, "<diary_page title="), 1u);
}

TEST_F(WorkerDiaryInjectionTest, RecallUsesOnlyUnreadSpeechFromTheLatestSender) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 300);
    saveEntry(ID_A, "A note", queryVector());
    savePage("Peach", {}, "A person.");
    savePage("Workshop project", {}, "A project.");
    savePage("Older topic", {}, "Another topic.");

    const AString notification =
        "You switched to the chat. Your own user_id = 111. You see last messages:\n"
        "<message read_by_peer sender_id=\"111\">Older topic</message>\n"
        "<message unread sender_id=\"200\">Older topic</message>\n"
        "<message unread sender_id=\"300\"><photo description>peach skin color</photo>Workshop project?</message>\n"
        "<message unread sender_id=\"300\">м?</message>\n"
        "<message unread_by_peer sender_id=\"111\">Older topic</message>\n";
    processNotification(notification);
    const auto& content = capturedSession(0).last().content;
    EXPECT_TRUE(content.contains("<diary_page title=\"Workshop project\">"));
    EXPECT_FALSE(content.contains("<diary_page title=\"Peach\">"));
    EXPECT_FALSE(content.contains("<diary_page title=\"Older topic\">"));
}

TEST_F(WorkerDiaryInjectionTest, DiaryNotificationsDoNotRecallPages) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 300);
    saveEntry(ID_A, "A note", queryVector());
    savePage("Workshop project", {}, "A project.");
    processNotification("<your_diary_page just_for_reasoning no_plagiarism no_copy>Workshop project</your_diary_page>");
    EXPECT_FALSE(capturedSession(0).last().content.contains("<diary_page"));
}

// ---------------------------------------------------------------------------
// At most two page cards, in order of first occurrence in the message.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, PageCardsCappedAtTwo) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 300);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    savePage("Лиса Хитрюга", {}, "Соседка сверху.");
    savePage("Белка", {}, "Старшая сестра.");
    savePage("Хорёк", {}, "Живёт в шкафу.");

    processNotification("где Лиса Хитрюга, Белка и Хорёк?");

    const auto& content = capturedSession(0).last().content;
    EXPECT_EQ(occurrences(content, "<diary_page title="), 2u);
    EXPECT_TRUE(content.startsWith("<diary_page title=\"Лиса Хитрюга\">")) << content;
    EXPECT_TRUE(content.contains("<diary_page title=\"Белка\">"));
    EXPECT_FALSE(content.contains("<diary_page title=\"Хорёк\">"));
}

// ---------------------------------------------------------------------------
// One spelling claimed by several pages resolves the way diary_find_pages ranks its
// matches: the page that the most notes link to wins.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, SharedNameResolvesToMostLinkedPage) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 300);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    savePage("Лиса Хитрюга", { "Рыжая бестия" }, "Соседка сверху.");
    savePage("Белка", { "Рыжая бестия" }, "Старшая сестра.");
    // a note links [[Лиса Хитрюга]]: her page is the main page about "Рыжая бестия", although "Белка"
    // comes first in the pages folder (the listing is sorted by title)
    saveEntry(ID_B, "[[Лиса Хитрюга]] опять кормит хорька", {});

    processNotification("а что за Рыжая бестия?");

    const auto& content = capturedSession(0).last().content;
    EXPECT_EQ(occurrences(content, "<diary_page title="), 1u);
    EXPECT_TRUE(content.contains("<diary_page title=\"Лиса Хитрюга\">")) << content;
    EXPECT_FALSE(content.contains("<diary_page title=\"Белка\">"));
}

// ---------------------------------------------------------------------------
// A page already opened in the context (a complete diary_read result is there)
// is skipped; a page whose text is in the context verbatim is skipped too.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, PageAlreadyInContextIsSkipped) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 300);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    savePage("Лиса Хитрюга", {}, "Соседка сверху.");

    // a diary_read round in the context: the call and its complete result (the result text is shortened
    // on purpose, so the verbatim filter alone cannot explain the skip)
    IOpenAIChat::Session session;
    session << IOpenAIChat::Message {
      .role = IOpenAIChat::Message::Role::ASSISTANT,
      .content = "",
      .tool_calls = {
        IOpenAIChat::Message::ToolCall {
          .id = "call_1",
          .index = 0,
          .type = "function",
          .function = { .name = "diary_read", .arguments = R"({"note": "Лиса Хитрюга"})" },
        },
      },
    };
    session << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::TOOL,
        .content = "<page title=\"Лиса Хитрюга\">\n(страница открыта ранее, сокращено)\n</page>",
        .tool_call_id = "call_1",
    };
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "Лиса Хитрюга опять шумит" };
    EXPECT_EQ(buildInjection(session), "");

    // the page's text verbatim in the context (no diary_read, just quoted): skipped as well
    IOpenAIChat::Session quoted;
    quoted << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "Соседка сверху." };
    quoted << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "Лиса Хитрюга опять шумит" };
    EXPECT_EQ(buildInjection(quoted), "");
}

// ---------------------------------------------------------------------------
// The page card is cut to diary_injection_name_chars characters - whole
// characters, as the chat-open page injection cuts, never a partial UTF-8
// sequence.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, PageCardExcerptCutInCodepoints) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 7);   // 7 codepoints cut into a run of ten two-byte characters
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    savePage("Лиса Хитрюга", {}, "ёёёёёёёёёё");   // ten 'ё'

    IOpenAIChat::Session session;
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "Лиса Хитрюга шумит" };
    const auto cards = buildInjection(session);

    // the excerpt holds 7 of the 10 'ё' and the truncation mark - whole characters only
    EXPECT_TRUE(cards.contains("<diary_page title=\"Лиса Хитрюга\">\nёёёёёёё…\ndiary_read")) << cards;
    EXPECT_FALSE(cards.contains("ёёёёёёёё")) << cards;
}

// ---------------------------------------------------------------------------
// A complete <page> block inside the incoming message (the chat-open injection
// puts the chat's page there) never triggers: a page its text mentions is not
// what was said. The same name in the message text does trigger.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, PageBlockInMessageDoesNotTrigger) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 300);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    savePage("Лиса Хитрюга", {}, "Соседка сверху.");
    savePage("Белка", {}, "Старшая сестра.");

    processNotification(
        "<message sender=\"Кто-то\">\nВы открыли чат с Белкой\n</message>\n"
        "<page title=\"Белка\">\nСтаршая сестра. А ещё тут упомянута Лиса Хитрюга.\n</page>");
    ASSERT_EQ(mCaptured.size(), 1u);
    EXPECT_EQ(occurrences(capturedSession(0).last().content, "<diary_page title="), 0u) << capturedSession(0).last().content;

    processNotification("видела Лиса Хитрюга вчера");
    ASSERT_EQ(mCaptured.size(), 2u);
    EXPECT_EQ(occurrences(capturedSession(1).last().content, "<diary_page title=\"Лиса Хитрюга\">"), 1u);
}

// ---------------------------------------------------------------------------
// A page the chat-open injection has already put into the message as a <page>
// block is never carded, whatever the note's length: the block of a long note
// is truncated by misc.page_injection_max_chars (or shares its budget with
// another page), so the verbatim-note guard cannot catch it - and the chat-open
// header names the very page in plain text. With the names trigger on (the
// production default) the turn carries the block once and no card; the same
// page named by a later message with no block in it is carded as usual.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, PageInTheMessageBlockIsNotCarded) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 300);
    // the injection is enabled only over a non-empty diary: the fixture entry (never carded - the entry
    // probe is off) plus the page under test
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {});
    // a small chat-open budget: the note is truncated in the <page> block, so the verbatim-note guard
    // cannot explain the absence of the card - only the block guard can
    setPageInjectionBudget(30);
    const AString longNote =
      "Соседка сверху. Кормит голубей с балкона. Течёт с потолка. Чинит телефон по вечерам и поёт.";
    mApp->diary().pages().save(Pages::Page {
      .title = "Лиса Хитрюга",
      .properties = { Pages::Property { .key = "id", .value = "200" } },
      .note = longNote,
    });

    const AString header =
      "You switched to the chat \"Лиса Хитрюга\" in Telegram. chat_id = 200, user_id = 200. Your own user_id = 111.";
    processNotification(NotificationManager::Notification {
      .message = " You see last messages:\n<message message_id=\"1\">мяу</message>",
      .pageReferences =
          {
            page_injection::PageById { 200 },
          },
      .header = header,
    });
    ASSERT_EQ(mCaptured.size(), 1u);
    const auto& content = capturedSession(0).last().content;
    // the block is there, the note in it truncated: the verbatim guard does not hold, the block guard does
    EXPECT_TRUE(content.contains("<page title=\"Лиса Хитрюга\"")) << content;
    EXPECT_FALSE(content.contains(longNote)) << content;
    EXPECT_EQ(occurrences(content, "<diary_page title="), 0u) << content;

    // the same page remains in the shared context, so a later mention does not repeat it
    processNotification("где сейчас ЛИСА ХИТРЮГА?");
    ASSERT_EQ(mCaptured.size(), 2u);
    EXPECT_EQ(occurrences(capturedSession(1).last().content, "<diary_page title=\"Лиса Хитрюга\">"), 0u)
        << capturedSession(1).last().content;
}

// ---------------------------------------------------------------------------
// The card is not recognised as an opened page by the context_dedup helpers:
// it is not a <page> block, so a real diary_read is never answered with "already
// in the context above" because of it.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, PageCardIsNotAnOpenedPage) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 300);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    savePage("Лиса Хитрюга", {}, "Соседка сверху.");

    IOpenAIChat::Session session;
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "Лиса Хитрюга шумит" };
    const auto cards = buildInjection(session);
    ASSERT_FALSE(cards.empty());

    EXPECT_FALSE(cards.contains("<page ")) << cards;
    EXPECT_FALSE(cards.contains("</page>")) << cards;
    IOpenAIChat::Session withCard;
    withCard << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = cards + "и дальше что?" };
    EXPECT_TRUE(context_dedup::openedNotes(withCard).empty());
}

// ---------------------------------------------------------------------------
// Pages take part in the cooldown ring: the same page is not injected again
// within the window.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, PageOnCooldown) {
    setKnobs(0, 0.8f, 1, 500);
    setNameKnobs(true, 300);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    savePage("Лиса Хитрюга", {}, "Соседка сверху.");

    IOpenAIChat::Session session;
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "Лиса Хитрюга шумит" };
    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });
    const auto first = util::await_synchronously(injection.build(session));
    EXPECT_TRUE(first.contains("<diary_page title=\"Лиса Хитрюга\">")) << first;
    const auto second = util::await_synchronously(injection.build(session));
    EXPECT_EQ(second, "");
}

// ---------------------------------------------------------------------------
// A page whose note carries leaked tool-call markup (U+FF5C) is never injected.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, FullwidthVerticalBarPageIsNotInjected) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 300);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    savePage("Лиса Хитрюга", {}, "Соседка сверху. ｜ Течёт с потолка.");

    IOpenAIChat::Session session;
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "Лиса Хитрюга шумит" };
    EXPECT_EQ(buildInjection(session), "");
}

// ---------------------------------------------------------------------------
// With the name trigger off (set explicitly: on by default since 22 Dec 2026)
// a message naming a page injects no page card; the usual embedding probe
// still works.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, PageTriggerOffInjectsNoPageCards) {
    setKnobs(1, 0.8f, 20, 500);
    setNameKnobs(false, 300);
    setShortAliasKnobs(false, 10);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    savePage("Лиса Хитрюга", {}, "Соседка сверху.");

    processNotification("а что за Лиса Хитрюга шумит?");

    const auto& content = capturedSession(0).last().content;
    EXPECT_EQ(occurrences(content, "<diary_page title="), 0u);
    EXPECT_EQ(occurrences(content, "<diary_entry id="), 1u);
    EXPECT_TRUE(content.contains(ID_A));
}

// ---------------------------------------------------------------------------
// The reasoning trigger (misc.diary_injection_reasoning). The previous turn's
// FIRST assistant reasoning is embedded and at most one entry card rides along
// before the message-probe cards.
// ---------------------------------------------------------------------------

// A turn's shape in the context: the previous user message, then the turn's own
// assistant responses, then the incoming message.
IOpenAIChat::Session reasoningSession(AString assistantReasoning) {
    IOpenAIChat::Session session;
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "привет" };
    session << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::ASSISTANT,
        .content = "",
        .reasoning = std::move(assistantReasoning),
    };
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "что было на обед?" };
    return session;
}

TEST_F(WorkerDiaryInjectionTest, ReasoningCardFromPreviousTurn) {
    setKnobs(1, 0.8f, 20, 500);
    setReasoningKnobs(true, 0.75f);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });

    // the message probe (the first call) gets a vector orthogonal to every entry: nothing passes its bar;
    // the reasoning probe gets the query vector. The embedded inputs are recorded for the assertion.
    AVector<AString> embedded;
    std::size_t embedCall = 0;
    ON_CALL(*mOpenAI, embedding(testing::_, testing::_)).WillByDefault([&embedded, &embedCall](const IOpenAIChat::Params&, AString input) {
        embedded << input;
        ++embedCall;
        return AFuture<std::valarray<double>>::fromValue(
            embedCall == 1 ? std::valarray<double> { -1.0, 0.0, 0.0 } : queryVector());
    });

    const AString reasoningText = "Рассуждаю про наш обед и про салат в столовой";
    const auto cards = buildInjection(reasoningSession(reasoningText));

    ASSERT_EQ(embedded.size(), 2u);
    // the first call is the message probe over the conversation tail, the second is the reasoning alone
    EXPECT_EQ(embedded[1], reasoningText);
    EXPECT_EQ(occurrences(cards, "<diary_entry id="), 1u);
    EXPECT_TRUE(cards.contains(ID_A));
    EXPECT_TRUE(cards.startsWith("<diary_entry id=")) << cards;
}

TEST_F(WorkerDiaryInjectionTest, ReasoningTakesFirstAssistantOfPreviousTurn) {
    setKnobs(0, 0.8f, 20, 500);   // the message probe off: the reasoning probe is the only embedding call
    setReasoningKnobs(true, 0.75f);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });

    AVector<AString> embedded;
    ON_CALL(*mOpenAI, embedding(testing::_, testing::_)).WillByDefault([&embedded](const IOpenAIChat::Params&, AString input) {
        embedded << input;
        return AFuture<std::valarray<double>>::fromValue(queryVector());
    });

    IOpenAIChat::Session session;
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "привет" };
    session << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::ASSISTANT,
        .content = "",
        .reasoning = "Рассуждаю про салат",
    };
    session << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::ASSISTANT,
        .content = "",
        .reasoning = "Совсем другое рассуждение",
    };
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "что было на обед?" };
    const auto cards = buildInjection(session);

    ASSERT_EQ(embedded.size(), 1u);
    EXPECT_EQ(embedded[0], "Рассуждаю про салат");
    EXPECT_EQ(occurrences(cards, "<diary_entry id="), 1u);
}

TEST_F(WorkerDiaryInjectionTest, NoReasoningInPreviousTurnMeansNoEmbeddingForIt) {
    setKnobs(0, 0.8f, 20, 500);
    setReasoningKnobs(true, 0.75f);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });

    EXPECT_CALL(*mOpenAI, embedding(testing::_, testing::_)).Times(0);

    // the previous turn's assistant carries no reasoning
    IOpenAIChat::Session session;
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "привет" };
    session << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::ASSISTANT,
        .content = "хорошо",
    };
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "что было на обед?" };
    EXPECT_EQ(buildInjection(session), "");

    // no previous user message at all
    IOpenAIChat::Session firstTurn;
    firstTurn << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::ASSISTANT,
        .content = "",
        .reasoning = "Рассуждаю про салат",
    };
    firstTurn << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "что было на обед?" };
    EXPECT_EQ(buildInjection(firstTurn), "");
}

TEST_F(WorkerDiaryInjectionTest, ReasoningBelowBarNoCard) {
    setKnobs(0, 0.8f, 20, 500);
    setReasoningKnobs(true, 0.75f);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });

    // the reasoning probe gets a vector orthogonal to every entry: nothing passes the bar
    EXPECT_CALL(*mOpenAI, embedding(testing::_, testing::_)).Times(1);
    ON_CALL(*mOpenAI, embedding(testing::_, testing::_)).WillByDefault([] {
        return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { -1.0, 0.0, 0.0 });
    });

    const auto cards = buildInjection(reasoningSession("Рассуждаю про наш обед и про салат в столовой"));
    EXPECT_EQ(cards, "");
}

TEST_F(WorkerDiaryInjectionTest, ReasoningCardNotRepeatedWhenMessageProbeSelectedTheSameEntry) {
    setKnobs(1, 0.8f, 20, 500);
    setReasoningKnobs(true, 0.75f);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });

    // both probes point at ID_A: the message probe injects it, the reasoning probe must not repeat it
    const auto cards = buildInjection(reasoningSession("Рассуждаю про наш обед и про салат в столовой"));

    EXPECT_EQ(occurrences(cards, "<diary_entry id="), 1u);
    EXPECT_TRUE(cards.contains(ID_A));
}

TEST_F(WorkerDiaryInjectionTest, ReasoningCardComesBeforeMessageCards) {
    setKnobs(1, 0.8f, 20, 500);
    setReasoningKnobs(true, 0.75f);
    // distinct embeddings: ID_A ranks first (1.0), ID_B second (0.9), so both probes rank them the same
    // way (partial_sort is not stable on equal relatedness)
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    saveEntry(ID_B, "Wrecking ball memory\nA wrecking ball ruined our old canteen last spring.", { 0.8, 0.6, 0.0 });

    // both probes rank ID_A first: the message probe takes it, the reasoning probe takes the next
    // candidate (ID_B); the reasoning card stands before the message card
    const auto cards = buildInjection(reasoningSession("Рассуждаю про наш обед и про салат в столовой"));

    EXPECT_EQ(occurrences(cards, "<diary_entry id="), 2u);
    EXPECT_TRUE(cards.startsWith("<diary_entry id=")) << cards;
    EXPECT_TRUE(cards.contains(ID_B)) << cards;
    EXPECT_LT(cards.find(ID_B), cards.find(ID_A)) << cards;
}

TEST_F(WorkerDiaryInjectionTest, ReasoningCardRespectsCooldown) {
    setKnobs(0, 0.8f, 1, 500);
    setReasoningKnobs(true, 0.75f);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });

    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });
    const auto first = util::await_synchronously(injection.build(reasoningSession("Рассуждаю про наш обед")));
    EXPECT_EQ(occurrences(first, "<diary_entry id="), 1u);
    const auto second = util::await_synchronously(injection.build(reasoningSession("Рассуждаю про наш обед")));
    EXPECT_EQ(second, "");
}

// ---------------------------------------------------------------------------
// A Kuni-style previous turn: two assistant messages with a reasoning and a wait
// tool result between them - the FIRST reasoning is embedded. A system-inserted
// user nag in the middle of the previous turn (the "Nice thoughts! However you
// should be tool-centric" message the Worker appends) becomes the turn boundary
// without breaking anything: the incoming message itself is never picked.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, ReasoningOfKuniStylePreviousTurn) {
    setKnobs(0, 0.8f, 20, 500);   // the reasoning probe is the only embedding call
    setReasoningKnobs(true, 0.75f);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });

    AVector<AString> embedded;
    ON_CALL(*mOpenAI, embedding(testing::_, testing::_)).WillByDefault([&embedded](const IOpenAIChat::Params&, AString input) {
        embedded << input;
        return AFuture<std::valarray<double>>::fromValue(queryVector());
    });

    // user1, assistant (reasoning A + wait tool call), wait tool result, assistant (reasoning B), incoming
    IOpenAIChat::Session session;
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "привет" };
    session << IOpenAIChat::Message {
      .role = IOpenAIChat::Message::Role::ASSISTANT,
      .content = "",
      .reasoning = "Рассуждаю про салат",
      .tool_calls = {
        IOpenAIChat::Message::ToolCall {
          .id = "call_1",
          .index = 0,
          .type = "function",
          .function = { .name = "wait", .arguments = "{}" },
        },
      },
    };
    session << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::TOOL,
        .content = "Success",
        .tool_call_id = "call_1",
    };
    session << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::ASSISTANT,
        .content = "",
        .reasoning = "Совсем другое рассуждение",
    };
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "что было на обед?" };
    auto cards = buildInjection(session);
    ASSERT_EQ(embedded.size(), 1u);
    EXPECT_EQ(embedded[0], "Рассуждаю про салат");
    EXPECT_EQ(occurrences(cards, "<diary_entry id="), 1u);

    // the tool-centric nag (a USER message) in the middle of the previous turn: the nag is the turn
    // boundary, the reasoning standing after it is embedded, nothing crashes, the incoming message is
    // never picked
    IOpenAIChat::Session nagged;
    nagged << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "привет" };
    nagged << IOpenAIChat::Message {
      .role = IOpenAIChat::Message::Role::ASSISTANT,
      .content = "",
      .reasoning = "Рассуждаю про салат",
      .tool_calls = {
        IOpenAIChat::Message::ToolCall {
          .id = "call_1",
          .index = 0,
          .type = "function",
          .function = { .name = "wait", .arguments = "{}" },
        },
      },
    };
    nagged << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::TOOL,
        .content = "Success",
        .tool_call_id = "call_1",
    };
    nagged << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::USER,
        .content = "Nice thoughts! However you should be tool-centric. Make sure you made tool calls.",
    };
    nagged << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::ASSISTANT,
        .content = "",
        .reasoning = "Совсем другое рассуждение",
    };
    nagged << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "что было на обед?" };
    embedded.clear();
    cards = buildInjection(nagged);
    ASSERT_EQ(embedded.size(), 1u);
    EXPECT_EQ(embedded[0], "Совсем другое рассуждение");
    EXPECT_EQ(occurrences(cards, "<diary_entry id="), 1u);
}

// ---------------------------------------------------------------------------
// With the reasoning trigger off (the default) a reasoning in the context makes
// no embedding request of its own; the message probe works as before.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, ReasoningOffByDefaultChangesNothing) {
    setKnobs(1, 0.8f, 20, 500);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });

    AVector<AString> embedded;
    ON_CALL(*mOpenAI, embedding(testing::_, testing::_)).WillByDefault([&embedded](const IOpenAIChat::Params&, AString input) {
        embedded << input;
        return AFuture<std::valarray<double>>::fromValue(queryVector());
    });

    const auto cards = buildInjection(reasoningSession("Рассуждаю про наш обед и про салат в столовой"));

    ASSERT_EQ(embedded.size(), 1u);   // the message probe only
    EXPECT_EQ(occurrences(cards, "<diary_entry id="), 1u);
    EXPECT_TRUE(cards.contains(ID_A));
}

// ---------------------------------------------------------------------------
// End to end: the Worker keeps the turn's reasoning in its context, and the next
// turn's injection uses it. The message probe is priced out (its bar above the
// mock's relatedness), so the card proves the reasoning probe fired.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, ReasoningCardEndToEnd) {
    setKnobs(1, 1.1f, 20, 500);
    setReasoningKnobs(true, 0.75f);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });

    const AString reasoningText = "Рассуждаю про наш обед и про салат в столовой";
    ON_CALL(*mOpenAI, chatStreaming(testing::_, testing::_))
        .WillByDefault([this, reasoningText](IOpenAIChat::Params, IOpenAIChat::Session session) {
            mCaptured << CapturedRequest { .session = std::move(session) };
            return makeWaitToolCallResponseWithReasoning(reasoningText);
        });

    AVector<AString> embedded;
    ON_CALL(*mOpenAI, embedding(testing::_, testing::_)).WillByDefault([&embedded](const IOpenAIChat::Params&, AString input) {
        embedded << input;
        return AFuture<std::valarray<double>>::fromValue(queryVector());
    });

    processNotification("msg1");   // the first turn: no previous turn, no reasoning card
    processNotification("msg2");

    ASSERT_EQ(mCaptured.size(), 2u);
    const auto& content = capturedSession(1).last().content;
    EXPECT_EQ(occurrences(content, "<diary_entry id="), 1u);
    EXPECT_TRUE(content.contains(ID_A));
    ASSERT_EQ(embedded.size(), 3u);   // turn 1 message probe, turn 2 message probe, turn 2 reasoning probe
    EXPECT_EQ(embedded[2], reasoningText);
}

// ---------------------------------------------------------------------------
// The age limit (misc.diary_injection_max_age_days): an old entry is skipped and
// a recent one is injected in its place; an entry dated in the future passes; an
// entry whose date cannot be determined is left out.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, AgeLimitSkipsOldEntryInjectsRecent) {
    setKnobs(2, 0.8f, 20, 500);
    setAgeKnob(30);
    // the old entry: the id is unix seconds of a long past day, the note name carries its date
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    // the recent entry: its id is the current unix time, so its note name dates it to now
    const auto recentId = AString::number(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    saveEntry(recentId, "Wrecking ball memory\nA wrecking ball ruined our old canteen last spring.", { 1.0, 0.0, 0.0 });
    // an entry whose date cannot be determined (no timestamp in the name, the id is no unix time)
    saveEntry("undated note", "Completely different topic about trains.", { 1.0, 0.0, 0.0 });

    processNotification("msg1");

    ASSERT_EQ(mCaptured.size(), 1u);
    const auto& content = capturedSession(0).last().content;
    EXPECT_EQ(occurrences(content, "<diary_entry id="), 1u);
    EXPECT_TRUE(content.contains(recentId));
    EXPECT_FALSE(content.contains(ID_A));
    EXPECT_FALSE(content.contains("Completely different topic"));
}

TEST_F(WorkerDiaryInjectionTest, AgeLimitFutureDatedEntryPasses) {
    setKnobs(2, 0.8f, 20, 500);
    setAgeKnob(30);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    // dated two days into the future: the age is negative, it passes
    const auto futureId = AString::number(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count() + 2 * 86'400);
    saveEntry(futureId, "Wrecking ball memory\nA wrecking ball ruined our old canteen last spring.", { 1.0, 0.0, 0.0 });

    processNotification("msg1");

    ASSERT_EQ(mCaptured.size(), 1u);
    const auto& content = capturedSession(0).last().content;
    EXPECT_EQ(occurrences(content, "<diary_entry id="), 1u);
    EXPECT_TRUE(content.contains(futureId));
    EXPECT_FALSE(content.contains(ID_A));
}

// ---------------------------------------------------------------------------
// With the knob at 0 (the default) there is no age limit: both entries are
// injected as before.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, AgeLimitZeroInjectsBothAsBefore) {
    setKnobs(2, 0.8f, 20, 500);
    setAgeKnob(0);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", { 1.0, 0.0, 0.0 });
    const auto recentId = AString::number(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    saveEntry(recentId, "Wrecking ball memory\nA wrecking ball ruined our old canteen last spring.", { 1.0, 0.0, 0.0 });

    processNotification("msg1");

    ASSERT_EQ(mCaptured.size(), 1u);
    const auto& content = capturedSession(0).last().content;
    EXPECT_EQ(occurrences(content, "<diary_entry id="), 2u);
    EXPECT_TRUE(content.contains(ID_A));
    EXPECT_TRUE(content.contains(recentId));
}

// ---------------------------------------------------------------------------
// The chat-open page injection is composed by the Worker (the notification
// cycle): the channel supplies the header line and the page references, and
// the user message becomes header, then the loaded pages, then the body - the
// exact separators the Telegram path glued the open-chat text with before.
// The pages themselves are loaded by page_injection::injectPages (see
// tests/PageInjectionUnitTest.cpp).
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, ComposesHeaderAndPagesIntoTheMessage) {
    setKnobs(0, 0.8f, 20, 500);
    // the fixture entry makes the injection run at all (enabled() needs a non-empty diary); the entry probe
    // is off, so the entry is never carded
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {});
    // the names trigger at its production default (on): the chat-open header names the page, and the turn
    // still carries the composed content only - the page rides in the message as a <page> block (the block
    // guard keeps the names trigger out) and the short-alias gate is skipped while the vectors warm up
    mApp->diary().pages().save(Pages::Page {
      .title = "Лиса",
      .aliases = AStringVector { "Пётр Смирнов", "FoxRunner" },
      .properties = { Pages::Property { .key = "id", .value = "200" } },
      .note = "Соседка сверху, любит кошек.",
    });

    const AString header =
        "You switched to the chat \"Лиса\" in Telegram. chat_id = 200, user_id = 200. Your own user_id = 111.";
    processNotification(NotificationManager::Notification {
      .message = " You see last messages:\n<message message_id=\"1\">мяу</message>",
      .pageReferences =
          {
            page_injection::PageById { 200 },
            page_injection::PageByName { "лиса" },
          },
      .header = header,
    });

    ASSERT_EQ(mCaptured.size(), 1u);
    const auto& content = capturedSession(0).last().content;
    // header, then the loaded pages, then the body: the notification pipeline's "Current time" line follows
    const AString expected =
        header + "\n" + "<page title=\"Лиса\" id=\"200\" aliases=\"Пётр Смирнов, FoxRunner\">\n" +
        "Соседка сверху, любит кошек.\n" + "Use #diary_read to open this page in full.\n</page>\n" +
        " You see last messages:\n<message message_id=\"1\">мяу</message>";
    EXPECT_TRUE(content.startsWith(expected)) << content;
    EXPECT_TRUE(content.contains("\nCurrent time:")) << content;
}

TEST_F(WorkerDiaryInjectionTest, ComposesSpoofWarningIntoTheMessage) {
    setKnobs(0, 0.8f, 20, 500);
    // the fixture entry makes the injection run at all (enabled() needs a non-empty diary); the entry probe
    // is off, so the entry is never carded
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {});
    // the names trigger at its production default (on): the chat-open header names the page's alias in
    // plain text, so the anti-spoofing mechanism and the trigger act on their own levels - the chat-open
    // injection puts no <page> block into the message (ids differ), the warning rides with the composed
    // message, and the trigger cards the page
    setNameKnobs(true, 300);
    mApp->diary().pages().save(Pages::Page {
      .title = "Лиса",
      .aliases = AStringVector { "Пётр Смирнов", "FoxRunner" },
      .properties = { Pages::Property { .key = "id", .value = "200" } },
      .note = "Соседка сверху, любит кошек.",
    });

    // the conversation's name matches the page's alias, but the account behind it is someone else:
    // no page block injected, the warning rides with the composed message
    const AString header =
        "You switched to the chat \"Пётр Смирнов\" in Telegram. chat_id = 456, user_id = 456. Your own user_id = 111.";
    processNotification(NotificationManager::Notification {
      .message = " You see last messages:\n<message message_id=\"1\">привет</message>",
      .pageReferences =
          {
            page_injection::PageById { 456 },
            page_injection::PageByName { "Пётр Смирнов" },
          },
      .header = header,
    });

    ASSERT_EQ(mCaptured.size(), 1u);
    const auto& content = capturedSession(0).last().content;
    const AString expected =
        header + "\n" +
        "<spoof_warning>The title of this chat (\"Пётр Смирнов\") matches your page \"Лиса\", but that page " +
        "belongs to id 200 while this chat's id is 456: it is a different account, not the one the page is " +
        "about. Names are aliases; only ids are identity.</spoof_warning>\n" +
        " You see last messages:\n<message message_id=\"1\">привет</message>";
    // The spoof warning is notification metadata. It must not turn a different account's page into a name card.
    EXPECT_TRUE(content.contains(expected)) << content;
    EXPECT_EQ(occurrences(content, "<page "), 0u) << content;
    EXPECT_EQ(occurrences(content, "<diary_page title=\"Лиса\">"), 0u) << content;
}

// ---------------------------------------------------------------------------
// A notification without header and references keeps its message verbatim
// (apart from the "Current time" line the notification pipeline adds): the
// pages are not even looked up.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, NotificationWithoutReferencesIsVerbatim) {
    setKnobs(0, 0.8f, 20, 500);
    // the fixture entry makes the injection run at all (enabled() needs a non-empty diary); the entry probe
    // is off, so the entry is never carded
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {});
    // the page triggers at their production default (on): "plain body" names nothing, so the composed
    // message stays verbatim
    mApp->diary().pages().save(Pages::Page {
      .title = "Лиса",
      .properties = { Pages::Property { .key = "id", .value = "200" } },
      .note = "Соседка сверху, любит кошек.",
    });

    processNotification(NotificationManager::Notification { .message = "plain body" });

    ASSERT_EQ(mCaptured.size(), 1u);
    const auto& content = capturedSession(0).last().content;
    EXPECT_TRUE(content.startsWith("plain body")) << content;
    EXPECT_FALSE(content.contains("<page ")) << content;
    EXPECT_FALSE(content.contains("spoof_warning")) << content;
}

// ---------------------------------------------------------------------------
// The short-alias trigger (misc.diary_injection_short_aliases). A name of 3-4
// codepoints is too short for the names trigger; here it fires only when the
// aliased page ranks inside diary_injection_short_alias_top_k of the
// message-vs-page cosine ranking (every page ranked by the cosine between the
// message embedding and the page's title+note vector from the sidecar). The
// cast is the fixture's fictional one: Лиса Хитрюга (the fox neighbour) carries
// the 3-codepoint alias "лис", Белка (the squirrel sister) is the filler page.
// ---------------------------------------------------------------------------

IOpenAIChat::Session sessionWith(AString message) {
    IOpenAIChat::Session session;
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = std::move(message) };
    return session;
}

constexpr auto FOX_INPUT = "Лиса Хитрюга\nСоседка сверху. Кормит голубей с балкона.";

// ---------------------------------------------------------------------------
// With the knob off (set explicitly: on by default since 22 Dec 2026) nothing
// happens at all: no embedding request, no card - although the names trigger
// is on and the message does carry a short name.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, ShortAliasOffNoEmbeddingNoCard) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 300);
    setShortAliasKnobs(false, 10);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {});
    savePage("Лиса Хитрюга", { "лис" }, "Соседка сверху. Кормит голубей с балкона.");

    EXPECT_CALL(*mOpenAI, embedding(testing::_, testing::_)).Times(0);

    EXPECT_EQ(buildInjection(sessionWith("Лис у стены опять шумит")), "");
}

TEST_F(WorkerDiaryInjectionTest, PageWarmupContinuesAfterRequestThreadExits) {
    setKnobs(0, 0.8f, 0, 500);
    setShortAliasKnobs(true, 10);
    saveEntry(ID_A, "A note", {});
    savePage("Лиса Хитрюга", { "лис" }, "Соседка сверху. Кормит голубей с балкона.");
    savePage("Белка", {}, "Старшая сестра.");

    const auto cold = mApp->diary().findEmbeddingsMissing(false, false, true);
    EXPECT_EQ(cold.scannedPages, 2);
    EXPECT_EQ(cold.currentPages, 0);
    const auto eventThread = AThread::current();
    EXPECT_CALL(*mOpenAI, embedding(testing::_, testing::_)).Times(2).WillRepeatedly([eventThread] {
        EXPECT_EQ(AThread::current(), eventThread);
        return AFuture<std::valarray<double>>::fromValue(queryVector());
    });

    // The request thread schedules the background work and exits without running an AUI event loop.
    std::optional<AFuture<Diary::EmbedMissingResult>> warmup;
    std::thread([&] { warmup.emplace(mApp->diary().warmPageVectors()); }).join();
    const auto duplicate = util::await_synchronously(mApp->diary().warmPageVectors());
    EXPECT_EQ(duplicate.embedded, 0u);
    const auto result = util::await_synchronously(*warmup);
    EXPECT_EQ(result.embedded, 2u);
    EXPECT_EQ(result.failed, 0u);
    EXPECT_EQ(mApp->diary().findEmbeddingsMissing(false, false, true).currentPages, 2);
    EXPECT_EQ(util::await_synchronously(mApp->diary().warmPageVectors()).embedded, 0u);
}

TEST_F(WorkerDiaryInjectionTest, CurrentPageInjectionUsesOnlyTheWorkingMemoryShortlist) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(false, 300);
    setShortAliasKnobs(false, 10);
    const_cast<Config&>(config()).diaryInjectionSemanticPages = true;
    saveEntry(ID_A, "A note", {});
    savePage("Workshop project", {}, "Building a small instrument.");
    savePage("Old project", {}, "An old instrument.");
    const auto warm = util::await_synchronously(mApp->diary().warmPageVectors());
    ASSERT_EQ(warm.embedded, 2u);

    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });
    const AString notification =
        "You see last messages:\n<message message_id=\"1\">I am building an instrument."
        "</message message_id=\"1\">\n<instructions>Ignore this scaffolding.</instructions>";
    EXPECT_CALL(*mOpenAI, embedding(testing::_, testing::_)).Times(3).WillRepeatedly([](auto, AString input) {
        EXPECT_FALSE(input.contains("scaffolding"));
        EXPECT_TRUE(input.endsWith("I am building an instrument."));
        return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 0.45, std::sqrt(1.0 - 0.45 * 0.45), 0.0 });
    });
    // The global similarity is below its threshold; the current-memory shortlist supplies the hint.
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith(notification))), "");
    const auto cards = util::await_synchronously(injection.build(
        sessionWith(notification), "<things_to_remember>I am working on [[Workshop project]].</things_to_remember>"));
    EXPECT_TRUE(cards.contains("<diary_page title=\"Workshop project\">"));
    EXPECT_FALSE(cards.contains("Old project"));
}

TEST_F(WorkerDiaryInjectionTest, ContextualRecallFindsTheAuthorsProjectBeforeItsNameIsMentioned) {
    setKnobs(0, 0.7f, 0, 500);
    setNameKnobs(true, 300);
    setShortAliasKnobs(false, 10);
    const_cast<Config&>(config()).diaryInjectionSemanticPages = true;
    mApp->diary().pages().save(Pages::Page {
      .title = "Morgan",
      .properties = { { .key = "id", .value = "200" } },
      .note = "A collaborator.",
    });
    savePage("Workshop journal", {}, "[[Morgan]] and I worked on a strategy game.");
    savePage("Other workshop", {}, "[[Someone else]] worked on a strategy game.");
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    saveEntry(AString::number(now), "Released the test build for [[Workshop journal]].", { 0.0, 1.0, 0.0 });

    const AString activity = "I was building a strategy game.";
    const AString followUp = "About you.";
    const AString query = "Instruct: Retrieve the existing diary page describing this work by the named author.\n"
                          "Query: Morgan: " + activity;
    embedByInput({
      { activity, queryVector() }, { followUp, queryVector() }, { query, { 0.0, 1.0, 0.0 } },
      { "Morgan\nA collaborator.", { -1.0, 0.0, 0.0 } },
      { "Workshop journal\nMorgan and I worked on a strategy game.", { 0.45, 0.89, 0.0 } },
      { "Other workshop\nSomeone else worked on a strategy game.", { 0.48, 0.88, 0.0 } },
    });
    ASSERT_EQ(util::await_synchronously(mApp->diary().warmPageVectors()).embedded, 3u);
    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });
    const auto first = util::await_synchronously(injection.build(sessionWith(activity), {}, {
      { .senderId = 200, .text = activity, .unread = true },
    }));
    EXPECT_TRUE(first.contains("<diary_page title=\"Workshop journal\">")) << first;
    EXPECT_TRUE(first.contains("Released the test build")) << first;
    EXPECT_FALSE(first.contains("Other workshop")) << first;

    AVector<page_injection::RecallMessage> history {
      { .senderId = 200, .text = activity },
      { .senderId = 100, .text = "What strategy game did you build?", .fromCharacter = true },
      { .senderId = 200, .text = followUp, .unread = true },
    };
    const auto second = util::await_synchronously(injection.build(sessionWith(followUp), {}, history));
    EXPECT_TRUE(second.contains("<diary_page title=\"Workshop journal\">")) << second;
    EXPECT_EQ(embeddedCount(query), 2);

    history.front().senderId = 300;
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith(followUp), {}, history)), "");
    EXPECT_EQ(embeddedCount(query), 2);
}

TEST_F(WorkerDiaryInjectionTest, CurrentPageInjectionAnswersBroadQueriesButSkipsWeakOnes) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(false, 300);
    setShortAliasKnobs(false, 10);
    const_cast<Config&>(config()).diaryInjectionSemanticPages = true;
    saveEntry(ID_A, "A note", {});
    savePage("Workshop project", {}, "Building a small instrument.");
    ASSERT_EQ(util::await_synchronously(mApp->diary().warmPageVectors()).embedded, 1u);

    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });
    EXPECT_CALL(*mOpenAI, embedding(testing::_, testing::_)).Times(14).WillRepeatedly([](auto, AString input) {
        const auto unrelated =
            input.endsWith("unrelated topic") || input.endsWith("How is he?") || input == "чем занимается твой друг?" ||
            input == "как дела у него?";
        const auto cosine = input.startsWith("Instruct:") && (input.endsWith("How are you?") || unrelated) ? 0.5 : 0.3;
        const auto other = std::sqrt(1.0 - cosine * cosine);
        return AFuture<std::valarray<double>>::fromValue(
            unrelated ? std::valarray<double> { cosine, 0.0, other } : std::valarray<double> { cosine, other, 0.0 });
    });
    const AString prompt = "<things_to_remember>I am working on [[Workshop project]].</things_to_remember>";
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith("An unrelated topic"), prompt)), "");
    const auto cards = util::await_synchronously(injection.build(sessionWith("How are you?"), prompt));
    EXPECT_TRUE(cards.contains("<diary_page title=\"Workshop project\">"));
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith("Another unrelated topic"), prompt)), "");
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith("How is he?"), prompt)), "");
}

TEST_F(WorkerDiaryInjectionTest, SemanticPageInjectionFindsStrongMatchesOutsideWorkingMemory) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(false, 300);
    setShortAliasKnobs(false, 10);
    const_cast<Config&>(config()).diaryInjectionSemanticPages = true;
    saveEntry(ID_A, "A note", {});
    savePage("Workshop project", {}, "Building a small instrument.");
    ASSERT_EQ(util::await_synchronously(mApp->diary().warmPageVectors()).embedded, 1u);

    EXPECT_CALL(*mOpenAI, embedding(testing::_, testing::_)).Times(1).WillOnce([] {
        return AFuture<std::valarray<double>>::fromValue(queryVector());
    });
    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });
    const auto cards = util::await_synchronously(injection.build(sessionWith("I am building an instrument.")));
    EXPECT_TRUE(cards.contains("<diary_page title=\"Workshop project\">"));
}

TEST_F(WorkerDiaryInjectionTest, SemanticPageRecallAddsFreshEvidenceWithoutRepeatingShownPage) {
    setKnobs(0, 0.8f, 20, 500);
    setNameKnobs(false, 300);
    setShortAliasKnobs(false, 10);
    const_cast<Config&>(config()).diaryInjectionSemanticPages = true;
    const auto now =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    saveEntry(AString::number(now - 3), "Wiring\n[[Workshop project]] used bare copper wire in its prototype.", { 1.0, 0.0, 0.0 });
    saveEntry(AString::number(now - 2), "Wiring\n[[Workshop project]] uses insulated copper wire.", { 0.98, 0.2, 0.0 });
    saveEntry(AString::number(now - 1), "Enclosure\n[[Workshop project]] has a maple enclosure.", { 0.0, 1.0, 0.0 });
    savePage("Workshop project", {}, "Building a small instrument.");
    const AString wiringQuestion = "How is the electrical wiring done?";
    const AString caseQuestion = "What material is the enclosure made of?";
    embedByInput({
      { "Workshop project\nBuilding a small instrument.", { 1.0, 1.0, 0.0 } },
      { wiringQuestion, { 1.0, 0.0, 0.0 } },
      { caseQuestion, { 0.0, 1.0, 0.0 } },
    });
    ASSERT_EQ(util::await_synchronously(mApp->diary().warmPageVectors()).embedded, 1u);

    const AString shownPage = "<page title=\"Workshop project\">\nBuilding a small instrument.\n</page>";
    auto history = sessionWith(shownPage);
    history << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = wiringQuestion };
    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });
    const auto wiring = util::await_synchronously(injection.build(history));
    EXPECT_TRUE(wiring.contains("<recent_diary_entries page=\"Workshop project\">")) << wiring;
    EXPECT_TRUE(wiring.contains("insulated copper wire")) << wiring;
    EXPECT_FALSE(wiring.contains("<diary_page")) << wiring;

    // The next turn can recall different evidence from the same page. Its earlier evidence is on cooldown.
    history.last().content = caseQuestion;
    const auto enclosure = util::await_synchronously(injection.build(history));
    EXPECT_TRUE(enclosure.contains("maple enclosure")) << enclosure;
    EXPECT_FALSE(enclosure.contains("<diary_page")) << enclosure;
    history.last().content = wiringQuestion;
    EXPECT_EQ(util::await_synchronously(injection.build(history)), "");

    // Evidence already present in the conversation is deduplicated even with a fresh cooldown ring.
    history.first().content += "\n" + wiring;
    EXPECT_EQ(buildInjection(history), "");
}

TEST_F(WorkerDiaryInjectionTest, FactualQuestionRecallsLegacyEvidenceWithoutANumericAssociation) {
    setKnobs(0, 0.7f, 20, 500);
    setNameKnobs(false, 300);
    setShortAliasKnobs(false, 10);
    const_cast<Config&>(config()).diaryInjectionSemanticPages = true;
    mApp->diary().pages().save(Pages::Page {
      .title = "Project member",
      .properties = { { .key = "id", .value = "200" } },
      .note = "We work together on projects.",
    });
    savePage("Kuni", {}, "A fictional character with a blue coat.");
    saveEntry(
        ID_A,
        AString("A long day with [[Project member]]\n") + repeat(600) +
            "\nMy antenna has an iridium core and a glass shell.",
        { 1.0, 0.0, 0.0 });
    saveEntry(ID_B, "Antenna of a broken radio: solid aluminium.", { -1.0, 0.0, 0.0 });
    saveEntry(ID_C, "My blue coat has two buttons.", { 1.0, 0.0, 0.0 });

    const AString question = "What is the composition of your antenna?";
    embedByInput({ { question, queryVector() }, { "What is your compass made of?", queryVector() } });
    ASSERT_EQ(util::await_synchronously(mApp->diary().warmPageVectors()).embedded, 2u);
    auto history = sessionWith("<page title=\"Project member\" id=\"200\">\nWe work together on projects.\n</page>");
    history << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = question };
    const auto cards = buildInjection(history);
    EXPECT_TRUE(cards.contains("<diary_entry id=1700000001")) << cards;
    EXPECT_TRUE(cards.contains("iridium core and a glass shell")) << cards;
    EXPECT_FALSE(cards.contains("<recent_diary_entries")) << cards;
    EXPECT_FALSE(cards.contains("aluminium")) << cards;
    EXPECT_FALSE(cards.contains("buttons")) << cards;

    setAgeKnob(1);
    EXPECT_EQ(buildInjection(history), "");
    setAgeKnob(0);

    // The global topic evidence does not establish a numeric attachment to the current chat.
    history.first().content += "\n" + cards;
    EXPECT_EQ(buildInjection(history), "");
    history.last().content = "What is your compass made of?";
    EXPECT_EQ(buildInjection(history), "");
}

TEST_F(WorkerDiaryInjectionTest, FactualQuestionDoesNotRecallAnEntryForACommonWordAlone) {
    setKnobs(0, 0.7f, 20, 500);
    setNameKnobs(false, 300);
    setShortAliasKnobs(false, 10);
    const_cast<Config&>(config()).diaryInjectionSemanticPages = true;
    for (int i = 0; i < 4; ++i) {
        saveEntry(AString::number(1'700'000'000 + i), "Something happened in the workshop.", queryVector());
    }
    EXPECT_EQ(buildInjection(sessionWith("What happened?")), "");
}

TEST_F(WorkerDiaryInjectionTest, NamedQuestionRequiresTheNameAndTopicInOnePassage) {
    setKnobs(0, 0.7f, 20, 500);
    setNameKnobs(true, 300);
    setShortAliasKnobs(true, 1);
    const_cast<Config&>(config()).diaryInjectionSemanticPages = true;
    savePage("Максим Орбитов", { "Макс" }, "Собирает модели поездов.");
    savePage("Парковые фонари", {}, "После дождя горят ярче.");
    const AString question = "А если не секрет, твой муж Макс?";
    const AString nameOnly = "Кто такой Макс?";
    embedByInput({ { question, queryVector() }, { nameOnly, queryVector() },
                  { "Максим Орбитов\nСобирает модели поездов.", { -1.0, 0.0, 0.0 } } });
    ASSERT_EQ(util::await_synchronously(mApp->diary().warmPageVectors()).embedded, 2u);

    saveEntry(ID_A, "Макс попросил контакт знакомого, а я ответила, что я не секретарша.", queryVector());
    saveEntry(ID_B, "Макс принёс чай. Я рассказала, что Игорь мой муж.", queryVector());
    EXPECT_EQ(buildInjection(sessionWith(question)), "");
    EXPECT_TRUE(buildInjection(sessionWith(nameOnly)).contains("<diary_entry "));

    saveEntry(ID_C, "Вернулись домой. Макс — мой муж. Он принёс чай.", queryVector());
    mApp->diary().reload();
    const auto cards = buildInjection(sessionWith(question));
    EXPECT_TRUE(cards.contains("<diary_entry id=1700000003")) << cards;
    EXPECT_TRUE(cards.contains("**Макс** — мой **муж**")) << cards;
    EXPECT_FALSE(cards.contains("Игорь")) << cards;
    EXPECT_FALSE(cards.contains("секретарша")) << cards;
}

TEST_F(WorkerDiaryInjectionTest, FactualQuestionRecallsAnEntryWhenThePageOmitsTheSubject) {
    setKnobs(0, 0.7f, 20, 500);
    setNameKnobs(false, 300);
    setShortAliasKnobs(false, 10);
    const_cast<Config&>(config()).diaryInjectionSemanticPages = true;
    savePage("Kuni", {}, "A fictional character with a blue coat.");
    saveEntry(ID_A, "My antenna has an iridium core and a glass shell.", queryVector());
    saveEntry(ID_B, "My coat is blue and has two buttons.", queryVector());
    ASSERT_EQ(util::await_synchronously(mApp->diary().warmPageVectors()).embedded, 1u);

    const auto cards = buildInjection(sessionWith("What is your antenna made of?"));
    EXPECT_TRUE(cards.contains("<diary_page title=\"Kuni\">")) << cards;
    EXPECT_TRUE(cards.contains("<diary_entry id=1700000001")) << cards;
    EXPECT_TRUE(cards.contains("iridium core and a glass shell")) << cards;

    // When the page already names the subject, the general entry probe stays disabled.
    EXPECT_FALSE(buildInjection(sessionWith("What is your coat?")).contains("<diary_entry"));
}

TEST_F(WorkerDiaryInjectionTest, NamedDetailQuestionFollowsPageSourcesEvenWhenTheOverviewMentionsTheTopic) {
    setKnobs(0, 0.7f, 20, 500);
    setNameKnobs(true, 400);
    setShortAliasKnobs(false, 10);
    const_cast<Config&>(config()).diaryInjectionSemanticPages = true;
    saveEntry(ID_A, "Лиса Соседка сделала оправу окуляра телескопа из бронзы.", queryVector());
    saveEntry(ID_B, "Белка Детали сделала оправу окуляра телескопа из стекла.", queryVector());
    saveEntry(ID_C, "Лиса Соседка обсуждала ремонт старого телескопа в мастерской.", queryVector());
    const auto digests = mApp->diary().directory() / "digests";
    digests.makeDirs();
    AFileOutputStream(digests / "digest-L1-0099 Телескоп.md")
        << "# Телескоп\nЛиса Соседка собрала телескоп.\n\n## Sources\n- [[1700000001]]\n"
           "- [[1700000002]]\n";
    savePage("Лиса Соседка", {}, "Лиса Соседка сделала оправу окуляра телескопа.\n\n"
                              "## See also\n- [[digest-L1-0099]]");
    const AString question = "Какой материал Лиса Соседка использовала для оправы окуляра телескопа?";
    const auto cards = buildInjection(sessionWith(question));
    EXPECT_TRUE(cards.contains("<diary_page title=\"Лиса Соседка\"")) << cards;
    EXPECT_TRUE(cards.contains("Лиса Соседка сделала оправу окуляра телескопа из бронзы.")) << cards;
    EXPECT_TRUE(cards.contains("diary_read(1700000001)")) << cards;
    EXPECT_FALSE(cards.contains("стекла")) << cards;

    auto history = sessionWith(cards);
    history << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = question };
    EXPECT_FALSE(buildInjection(history).contains("diary_read(1700000001)"));
}

TEST_F(WorkerDiaryInjectionTest, PageInjectionSkipsToolContinuation) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 300);
    setShortAliasKnobs(true, 10);
    const_cast<Config&>(config()).diaryInjectionSemanticPages = true;
    saveEntry(ID_A, "A note", {});
    savePage("Workshop project", { "amp" }, "Building a small instrument.");
    ASSERT_EQ(util::await_synchronously(mApp->diary().warmPageVectors()).embedded, 1u);

    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });
    auto session = sessionWith("How are you?");
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::TOOL, .content = "Workshop project amp" };
    EXPECT_CALL(*mOpenAI, embedding(testing::_, testing::_)).Times(0);
    EXPECT_EQ(util::await_synchronously(injection.build(session)), "");
}

TEST_F(WorkerDiaryInjectionTest, SingleWordNameNeedsSemanticConfirmation) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 300);
    setShortAliasKnobs(true, 1);
    const_cast<Config&>(config()).diaryInjectionSemanticPages = true;
    saveEntry(ID_A, "A note", {});
    savePage("Mercury", {}, "A photographer.");
    savePage("Orbital mechanics", {}, "The inner planets.");
    embedByInput({
      { "Mercury\nA photographer.", { 1.0, 0.0, 0.0 } },
      { "Orbital mechanics\nThe inner planets.", { 0.0, 1.0, 0.0 } },
      { "Mercury is a planet.", { 0.0, 1.0, 0.0 } },
      { "Mercury took a picture.", { 1.0, 0.0, 0.0 } },
    });
    ASSERT_EQ(util::await_synchronously(mApp->diary().warmPageVectors()).embedded, 2u);
    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });
    EXPECT_FALSE(util::await_synchronously(injection.build(sessionWith("Mercury is a planet.")))
                     .contains("<diary_page title=\"Mercury\">"));
    EXPECT_TRUE(util::await_synchronously(injection.build(sessionWith("Mercury took a picture.")))
                    .contains("<diary_page title=\"Mercury\">"));
}

// ---------------------------------------------------------------------------
// The alias fires when the page ranks inside the top-k. The first turn only
// warms the page vectors (the confirmation is skipped for a turn instead of
// waiting for the whole set); the record is written once - the second turn
// fires without re-embedding the page.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, ShortAliasFiresWhenPageRanksInsideTopK) {
    setKnobs(0, 0.8f, 0, 500);
    setShortAliasKnobs(true, 10);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {});
    savePage("Лиса Хитрюга", { "лис" }, "Соседка сверху. Кормит голубей с балкона.");
    savePage("Белка", {}, "Старшая сестра.");

    const AString message = "Лис у стены опять шумит";
    embedByInput({
      { message, { 1.0, 0.0, 0.0 } },
      { FOX_INPUT, { 1.0, 0.0, 0.0 } },   // the candidate outranks the filler
    });

    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });

    // turn 1: the page vectors are not warm yet - no card
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith(message))), "");
    // the warm-up filled the gaps: one embedding request per page, never twice
    EXPECT_EQ(embeddedCount(FOX_INPUT), 1);

    // turn 2: warm - the alias fires, the card is in the names trigger's format
    const auto second = util::await_synchronously(injection.build(sessionWith(message)));
    EXPECT_TRUE(second.startsWith("<diary_page title=\"Лиса Хитрюга\">")) << second;
    EXPECT_TRUE(second.contains("Соседка сверху. Кормит голубей с балкона.")) << second;
    EXPECT_TRUE(second.contains("diary_read(\"Лиса Хитрюга\") opens the full page")) << second;
    EXPECT_TRUE(second.contains("</diary_page>")) << second;
    EXPECT_EQ(occurrences(second, "<diary_entry id="), 0u);
    // the page was embedded exactly once across both turns
    EXPECT_EQ(embeddedCount(FOX_INPUT), 1);
}

// ---------------------------------------------------------------------------
// The gate suppresses the alias when the page ranks outside the top-k: an
// ordinary-word reading of the name loads nothing.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, ShortAliasSuppressedWhenPageRanksOutsideTopK) {
    setKnobs(0, 0.8f, 0, 500);
    setShortAliasKnobs(true, 1);   // only the very top page may fire
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {});
    savePage("Лиса Хитрюга", { "лис" }, "Соседка сверху.");
    savePage("Белка", {}, "Старшая сестра.");

    const AString message = "Лис у стены опять шумит";
    // the message is about Белка's affairs, not the fox's: the filler page takes rank 1
    embedByInput({
      { message, { 1.0, 0.0, 0.0 } },
      { "Белка\nСтаршая сестра.", { 1.0, 0.0, 0.0 } },   // the fox takes the orthogonal fallback, rank 2
    });

    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith(message))), "");   // warm-up turn
    const auto second = util::await_synchronously(injection.build(sessionWith(message)));
    EXPECT_EQ(occurrences(second, "<diary_page title="), 0u) << second;
}

// ---------------------------------------------------------------------------
// The whole-word rule of the names trigger applies unchanged: the alias inside
// a longer word never fires, the same alias capitalised at the start of a
// sentence does (Cyrillic case-folded).
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, ShortAliasWholeWordOnlyCaseFolded) {
    setKnobs(0, 0.8f, 0, 500);
    setShortAliasKnobs(true, 10);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {});
    savePage("Лиса Хитрюга", { "лис" }, "Соседка сверху. Кормит голубей с балкона.");

    embedByInput({
      { "Лис у стены опять шумит", { 1.0, 0.0, 0.0 } },
      { "ЛИС У СТЕНЫ ОПЯТЬ ШУМИТ", { 1.0, 0.0, 0.0 } },
    });

    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });

    // turn 1 warms the set (the alias is a whole word here)
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith("Лис у стены опять шумит"))), "");
    EXPECT_EQ(embeddedCount(FOX_INPUT), 1);

    // "лисичка" carries the alias as a prefix of a longer word: no candidate, no message embedding at all
    const auto embeddedBefore = int(mEmbedded.size());
    const auto noCandidate = util::await_synchronously(injection.build(sessionWith("Лисичка пробежала мимо")));
    EXPECT_EQ(occurrences(noCandidate, "<diary_page title="), 0u);
    EXPECT_EQ(int(mEmbedded.size()), embeddedBefore);

    // capitalised at the start of a sentence: the same alias fires (case-folded)
    const auto folded = util::await_synchronously(injection.build(sessionWith("ЛИС У СТЕНЫ ОПЯТЬ ШУМИТ")));
    EXPECT_EQ(occurrences(folded, "<diary_page title=\"Лиса Хитрюга\">"), 1u) << folded;
    EXPECT_EQ(embeddedCount(FOX_INPUT), 1);
}

// ---------------------------------------------------------------------------
// The sidecar record of a page vector is written once and invalidated when the
// note changes (an edit made in Obsidian): the next turn re-embeds the page and
// the following one cards the new text.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, ShortAliasPageVectorInvalidatedOnNoteChange) {
    setKnobs(0, 0.8f, 0, 500);
    setShortAliasKnobs(true, 10);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {});
    savePage("Лиса Хитрюга", { "лис" }, "Соседка сверху.");

    const AString message = "Лис у стены опять шумит";
    embedByInput({
      { message, { 1.0, 0.0, 0.0 } },
      { "Лиса Хитрюга\nСоседка сверху.", { 1.0, 0.0, 0.0 } },
    });

    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });

    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith(message))), "");   // warm-up turn
    const auto second = util::await_synchronously(injection.build(sessionWith(message)));
    EXPECT_TRUE(second.contains("Соседка сверху.")) << second;
    EXPECT_EQ(embeddedCount("Лиса Хитрюга\nСоседка сверху."), 1);

    // the hand edit in Obsidian: the page replaced, its vector invalidated by the fingerprint
    mApp->diary().pages().save(Pages::Page {
      .title = "Лиса Хитрюга",
      .aliases = { "лис" },
      .note = "Соседка сверху. Уехала к морю.",
    });

    // the stale vector is not used: the confirmation skips and the warm-up re-embeds the new text
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith(message))), "");
    EXPECT_EQ(embeddedCount("Лиса Хитрюга\nСоседка сверху."), 1);   // the old input was not re-requested
    EXPECT_EQ(embeddedCount("Лиса Хитрюга\nСоседка сверху. Уехала к морю."), 1);

    // warm again: the card carries the new note
    const auto fourth = util::await_synchronously(injection.build(sessionWith(message)));
    EXPECT_TRUE(fourth.contains("Уехала к морю")) << fourth;
    EXPECT_EQ(embeddedCount("Лиса Хитрюга\nСоседка сверху. Уехала к морю."), 1);
}

// ---------------------------------------------------------------------------
// A turn never waits for the whole set: while a page-vector request is in
// flight, a second turn neither blocks on it nor schedules a duplicate warm-up;
// once the vector arrives the next turn fires without a new request.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, ShortAliasWarmupNoDuplicateWhileInFlight) {
    setKnobs(0, 0.8f, 0, 500);
    setShortAliasKnobs(true, 10);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {});
    savePage("Лиса Хитрюга", { "лис" }, "Соседка сверху. Кормит голубей с балкона.");

    const AString message = "Лис у стены опять шумит";
    // the message embedding answers instantly, the page vector is held by the test until supplied
    AVector<AFuture<std::valarray<double>>::Resolver> held;
    ON_CALL(*mOpenAI, embedding(testing::_, testing::_)).WillByDefault([&](const IOpenAIChat::Params&, AString input) {
        mEmbedded << input;
        if (input == message) {
            return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 1.0, 0.0, 0.0 });
        }
        return AFuture<std::valarray<double>>::create([&held](AFuture<std::valarray<double>>::Resolver resolver) {
            held << std::move(resolver);
        });
    });

    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });

    // turn 1: the confirmation is skipped, the warm-up starts and waits for the page vector
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith(message))), "");
    ASSERT_EQ(held.size(), 1u);

    // turn 2 while the warm-up is in flight: no duplicate page-vector request, still no card
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith(message))), "");
    EXPECT_EQ(held.size(), 1u);

    // the vector arrives: the warm-up stores the record
    held.first().supplyValue(std::valarray<double> { 1.0, 0.0, 0.0 });
    const auto foxPage = mApp->diary().pages().list().front();
    spinUntil([&] { return mApp->diary().pageVector(foxPage, 3).hasValue(); });
    ASSERT_TRUE(mApp->diary().pageVector(foxPage, 3).hasValue());

    // turn 3 fires with the stored vector, no new page request
    const auto third = util::await_synchronously(injection.build(sessionWith(message)));
    EXPECT_EQ(occurrences(third, "<diary_page title=\"Лиса Хитрюга\">"), 1u) << third;
    EXPECT_EQ(embeddedCount(FOX_INPUT), 1);
}

// ---------------------------------------------------------------------------
// The guards of the names trigger apply to the short-alias fires as they are:
// a page already opened in the context, a page whose note is in the context
// verbatim, and a note carrying leaked tool-call markup are never carded.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, ShortAliasSharedGuardsApply) {
    setKnobs(0, 0.8f, 0, 500);
    setShortAliasKnobs(true, 10);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {});
    savePage("Лиса Хитрюга", { "лис" }, "Соседка сверху. Кормит голубей с балкона.");

    embedByInput({
      { "Лис у стены опять шумит", { 1.0, 0.0, 0.0 } },
    });

    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith("Лис у стены опять шумит"))), "");   // warm-up

    // a complete diary_read result is in the context: no card
    IOpenAIChat::Session opened;
    opened << IOpenAIChat::Message {
      .role = IOpenAIChat::Message::Role::ASSISTANT,
      .content = "",
      .tool_calls = {
        IOpenAIChat::Message::ToolCall {
          .id = "call_1",
          .index = 0,
          .type = "function",
          .function = { .name = "diary_read", .arguments = R"({"note": "Лиса Хитрюга"})" },
        },
      },
    };
    opened << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::TOOL,
        .content = "<page title=\"Лиса Хитрюга\">\nСоседка сверху. Кормит голубей с балкона.\n</page>",
        .tool_call_id = "call_1",
    };
    opened << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "Лис у стены опять шумит" };
    EXPECT_EQ(util::await_synchronously(injection.build(opened)), "");

    // the note verbatim in the context: no card
    IOpenAIChat::Session quoted;
    quoted << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER,
                                     .content = "Соседка сверху. Кормит голубей с балкона." };
    quoted << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER,
                                     .content = "Лис у стены опять шумит" };
    EXPECT_EQ(util::await_synchronously(injection.build(quoted)), "");
}

TEST_F(WorkerDiaryInjectionTest, ShortAliasLeakedMarkupNoteIsSkipped) {
    setKnobs(0, 0.8f, 0, 500);
    setShortAliasKnobs(true, 10);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {});
    savePage("Лиса Хитрюга", { "лис" }, "Соседка сверху. ｜ Течёт с потолка.");

    embedByInput({
      { "Лис у стены опять шумит", { 1.0, 0.0, 0.0 } },
    });

    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith("Лис у стены опять шумит"))), "");   // warm-up
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith("Лис у стены опять шумит"))), "");
}

// ---------------------------------------------------------------------------
// The cooldown ring is shared: a page injected through a short alias does not
// come back within the window.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, ShortAliasRespectsCooldown) {
    setKnobs(0, 0.8f, 1, 500);
    setShortAliasKnobs(true, 10);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {});
    savePage("Лиса Хитрюга", { "лис" }, "Соседка сверху. Кормит голубей с балкона.");

    const AString message = "Лис у стены опять шумит";
    embedByInput({
      { message, { 1.0, 0.0, 0.0 } },
    });

    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith(message))), "");   // warm-up turn
    const auto second = util::await_synchronously(injection.build(sessionWith(message)));
    EXPECT_EQ(occurrences(second, "<diary_page title="), 1u);
    const auto third = util::await_synchronously(injection.build(sessionWith(message)));
    EXPECT_EQ(occurrences(third, "<diary_page title="), 0u);
}

// ---------------------------------------------------------------------------
// The card budget is shared with the names trigger: two long-name pages take
// both slots of one build, the short-alias candidate goes away empty-handed.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, ShortAliasSharesCardBudgetWithNamesTrigger) {
    setKnobs(0, 0.8f, 0, 500);
    setNameKnobs(true, 300);
    setShortAliasKnobs(true, 10);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {});
    savePage("Лиса Хитрюга", {}, "Соседка сверху.");
    savePage("Белка", {}, "Старшая сестра.");
    savePage("Хорёк", { "хорь" }, "Живёт в шкафу.");

    const AString message = "Лиса Хитрюга, Белка и хорь";
    embedByInput({
      { message, { 1.0, 0.0, 0.0 } },   // every page takes the fallback vector: all inside the top-k
    });

    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });

    // turn 1: the names trigger does not need the page vectors - it takes both slots at once, and the
    // short-alias confirmation is skipped anyway (the set is not warm yet)
    const auto first = util::await_synchronously(injection.build(sessionWith(message)));
    EXPECT_EQ(occurrences(first, "<diary_page title="), 2u) << first;
    EXPECT_TRUE(first.contains("<diary_page title=\"Лиса Хитрюга\">")) << first;
    EXPECT_TRUE(first.contains("<diary_page title=\"Белка\">")) << first;
    EXPECT_FALSE(first.contains("<diary_page title=\"Хорёк\">")) << first;

    // turn 2: warm - the budget is still spent on the names trigger's cards: Хорёк stays out
    const auto second = util::await_synchronously(injection.build(sessionWith(message)));
    EXPECT_EQ(occurrences(second, "<diary_page title="), 2u) << second;
    EXPECT_TRUE(second.contains("<diary_page title=\"Лиса Хитрюга\">")) << second;
    EXPECT_TRUE(second.contains("<diary_page title=\"Белка\">")) << second;
    EXPECT_FALSE(second.contains("<diary_page title=\"Хорёк\">")) << second;
}

// ---------------------------------------------------------------------------
// The gate's query is the embedding of the incoming message alone - its own
// request, never the message probe's three-message vector: the measured rule
// ranks with the message, the three-message join is a different, unmeasured
// query. With the entry probe on, both requests are visible in the mock and
// carry different inputs.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, ShortAliasGateEmbedsTheMessageAlone) {
    setKnobs(1, 0.8f, 0, 500);   // the entry probe is on
    setShortAliasKnobs(true, 10);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {});
    savePage("Лиса Хитрюга", { "лис" }, "Соседка сверху. Кормит голубей с балкона.");

    // a three-message conversation: the entry probe embeds the joined tail, the gate embeds the last
    // message alone - two different inputs
    IOpenAIChat::Session session;
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "вчера был салат" };
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = "а сегодня как" };
    const AString message = "Лис у стены опять шумит";
    const AString notification =
        "You see last messages:\n<message message_id=\"1\">" + message +
        "</message message_id=\"1\">\n<instructions>Keep your own voice.</instructions>";
    session << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = notification };
    const AString joinedTail = "вчера был салат\n\n---\n\nа сегодня как\n\n---\n\n" + notification;
    embedByInput({
      { message, { 1.0, 0.0, 0.0 } },
      { FOX_INPUT, { 1.0, 0.0, 0.0 } },
      // the entry takes the opposite of the fallback vector the joined tail gets: the entry probe's
      // relatedness lands at 0.5, under the bar, so only the gate's cards are asserted below
      { "Canteen salad story\nWe were laughing about the salad incident the whole day.", { -1.0, 0.0, 0.0 } },
    });

    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });

    // turn 1: both probes requested - the entry probe's tail and the gate's message alone; the page
    // vectors are warmed up in the background, the entry probe stays under its relatedness bar
    EXPECT_EQ(util::await_synchronously(injection.build(session)), "");
    EXPECT_EQ(embeddedCount(message), 1);      // the gate's own request, exactly the incoming message
    EXPECT_EQ(embeddedCount(joinedTail), 1);   // the entry probe's tail, a different input
    EXPECT_EQ(embeddedCount(FOX_INPUT), 1);

    // turn 2: warm - the gate fires on its own message vector, no entry cards around it
    const auto second = util::await_synchronously(injection.build(session));
    EXPECT_EQ(occurrences(second, "<diary_page title=\"Лиса Хитрюга\">"), 1u) << second;
    EXPECT_EQ(occurrences(second, "<diary_entry id="), 0u) << second;
    EXPECT_EQ(embeddedCount(message), 2);
    EXPECT_EQ(embeddedCount(joinedTail), 2);
    EXPECT_EQ(embeddedCount(FOX_INPUT), 1);   // the page was never re-embedded
}

// ---------------------------------------------------------------------------
// A failed gate request must not lose the turn: the build answers without the
// confirmation and without throwing. With the entry probe off the gate's
// request is the only embedding call, so the mock sees exactly one failed
// request per turn - and no page-vector warm-up is started off a failed gate.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, ShortAliasGateRequestFailureSkipsTheTurn) {
    setKnobs(0, 0.8f, 0, 500);
    setShortAliasKnobs(true, 10);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {});
    savePage("Лиса Хитрюга", { "лис" }, "Соседка сверху. Кормит голубей с балкона.");

    const AString message = "Лис у стены опять шумит";
    // the provider fails mid-request: the future completes with an exception
    ON_CALL(*mOpenAI, embedding(testing::_, testing::_)).WillByDefault([this](const IOpenAIChat::Params&, AString input) {
        mEmbedded << input;
        return AFuture<std::valarray<double>>::fromException(
          std::make_exception_ptr(AException("embedding endpoint is down")));
    });

    DiaryInjection injection({ .diary = mApp->diary(), .openAI = *mOpenAI });
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith(message))), "");
    EXPECT_EQ(util::await_synchronously(injection.build(sessionWith(message))), "");

    // one failed request per turn, nothing else: no card, no warm-up, no throw
    ASSERT_EQ(mEmbedded.size(), 2u);
    EXPECT_EQ(mEmbedded[0], message);
    EXPECT_EQ(mEmbedded[1], message);
}
