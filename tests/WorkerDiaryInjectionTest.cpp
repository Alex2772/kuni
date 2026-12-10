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
#include <string>

#include "AUI/Thread/AAsyncHolder.h"
#include "AUI/Thread/AEventLoop.h"

#include "AppBase.h"
#include "Diary.h"
#include "IOpenAIChat.h"
#include "OpenAIMock.h"
#include "config.h"

namespace {
constexpr auto ID_A = "1700000001";
constexpr auto ID_B = "1700000002";
constexpr auto ID_C = "1700000003";

// the mock embedding: entries crafted parallel to this vector are "related" (relatedness 1.0),
// orthogonal - 0.9, opposite - 0.0.
std::valarray<double> queryVector() {
    return {1.0, 0.0, 0.0};
}

AArc<IOpenAIChat::StreamingResponse> makeToolCallResponse(AString name, AString arguments) {
    auto result = _new<IOpenAIChat::StreamingResponse>();
    IOpenAIChat::Response resp;
    resp.choices = {
      IOpenAIChat::Response::Choice {
        .index = 0,
        .message = IOpenAIChat::Message {
          .role = IOpenAIChat::Message::Role::ASSISTANT,
          .content = "",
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

AArc<IOpenAIChat::StreamingResponse> makeWaitToolCallResponse() {
    return makeToolCallResponse("wait", "{}");
}

AArc<IOpenAIChat::StreamingResponse> makeTextResponse(AString content) {
    auto result = _new<IOpenAIChat::StreamingResponse>();
    IOpenAIChat::Response resp;
    resp.choices = {
      IOpenAIChat::Response::Choice {
        .index = 0,
        .message = IOpenAIChat::Message {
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

size_t occurrences(AStringView haystack, AStringView needle) {
    size_t count = 0;
    for (auto pos = haystack.find(needle); pos != AStringView::npos;
         pos = haystack.find(needle, pos + needle.length())) {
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
}   // namespace

class WorkerDiaryInjectionTest: public ::testing::Test {
protected:
    void SetUp() override {
        mTestDir = APath("test_data_worker_diary_injection") /
                   AString::number(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count());
        mTestDir.removeFileRecursive();
        mOpenAI = _new<OpenAIMock>();
        // a fresh future per call: copies of one fromValue() future share the same value, which the
        // first co_await consumes, leaving the next caller with an empty vector
        ON_CALL(*mOpenAI, embedding(testing::_, testing::_))
            .WillByDefault([] { return AFuture<std::valarray<double>>::fromValue(queryVector()); });
        ON_CALL(*mOpenAI, chatStreaming(testing::_, testing::_))
            .WillByDefault([this](IOpenAIChat::Params, IOpenAIChat::Session session) {
                mCaptured << CapturedRequest { .session = std::move(session) };
                return makeWaitToolCallResponse();
            });
        // AppBase is backed by the OpenAIMock above and keeps its diary inside the isolated test dir.
        mApp = _new<AppBase>(AppBase::Init {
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

    void saveKnobs() {
        const auto& cfg = config();
        mSavedMaxEntries = cfg.diaryInjectionMaxEntries;
        mSavedMinRelatedness = cfg.diaryInjectionMinRelatedness;
        mSavedCooldown = cfg.diaryInjectionCooldown;
        mSavedMaxChars = cfg.diaryInjectionMaxChars;
        mSavedRemindUseAsk = cfg.remindUseAsk;
        // the <system_reminder> appends would sit between the cards and the user's text: off, so
        // the tests below can assert the message contents byte-for-byte
        const_cast<Config&>(config()).remindUseAsk = false;
    }

    void restoreKnobs() {
        auto& cfg = const_cast<Config&>(config());
        cfg.diaryInjectionMaxEntries = mSavedMaxEntries;
        cfg.diaryInjectionMinRelatedness = mSavedMinRelatedness;
        cfg.diaryInjectionCooldown = mSavedCooldown;
        cfg.diaryInjectionMaxChars = mSavedMaxChars;
        cfg.remindUseAsk = mSavedRemindUseAsk;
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

    [[nodiscard]]
    const IOpenAIChat::Session& capturedSession(size_t index) const {
        return mCaptured[index].session;
    }

    APath mTestDir;
    _<OpenAIMock> mOpenAI;
    _<AppBase> mApp;
    AEventLoop mLoop;
    IEventLoop::Handle mLoopHandle{&mLoop};
    AAsyncHolder mAsync;
    AVector<CapturedRequest> mCaptured;

    size_t mSavedMaxEntries = 0;
    float mSavedMinRelatedness = 0;
    size_t mSavedCooldown = 0;
    size_t mSavedMaxChars = 0;
    bool mSavedRemindUseAsk = false;
};

// ---------------------------------------------------------------------------
// With diaryInjectionMaxEntries = 0 the injection is really off: no embedding
// request, context untouched.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, DisabledWhenMaxEntriesIsZero) {
    setKnobs(0, 0.8f, 20, 500);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {1.0, 0.0, 0.0});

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
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {1.0, 0.0, 0.0});
    saveEntry(ID_B, "Wrecking ball memory\nA wrecking ball ruined our old canteen last spring.", {0.8, 0.6, 0.0});
    saveEntry(ID_C, "Unrelated note\nCompletely different topic about trains.", {-1.0, 0.0, 0.0});

    processNotification("я сегодня покушал салатик");

    ASSERT_EQ(mCaptured.size(), 1u);
    const auto& content = capturedSession(0).last().content;
    // exactly one card, and it is the most related one
    ASSERT_EQ(occurrences(content, "<diary_entry id="), 1u);
    EXPECT_TRUE(content.contains(ID_A));
    EXPECT_TRUE(content.contains("rel=1.00"));
    EXPECT_TRUE(content.contains("Canteen salad story"));
    EXPECT_TRUE(content.contains("entry_read({}) opens the full entry; entry_search searches more"_format(ID_A)));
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
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {1.0, 0.0, 0.0});
    saveEntry(ID_B, "Wrecking ball memory\nA wrecking ball ruined our old canteen last spring.", {0.8, 0.6, 0.0});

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
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {1.0, 0.0, 0.0});

    // first LLM round calls a tool; the second answers with `wait`, ending the turn
    ON_CALL(*mOpenAI, chatStreaming(testing::_, testing::_))
        .WillByDefault([this](IOpenAIChat::Params, IOpenAIChat::Session session) {
            mCaptured << CapturedRequest { .session = std::move(session) };
            if (mCaptured.size() == 1) {
                return makeToolCallResponse("entry_read", R"({"id": "1700000001"})");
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

// ---------------------------------------------------------------------------
// A dump never sees the cards: neither the diary-save request nor the working
// memory request.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, DumpNeverSeesCards) {
    setKnobs(1, 0.8f, 20, 500);
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {1.0, 0.0, 0.0});

    processNotification("msg1");
    ASSERT_EQ(mCaptured.size(), 1u);
    ASSERT_EQ(occurrences(capturedSession(0).last().content, "<diary_entry id="), 1u) << "precondition";

    // the dump asks the LLM twice (diary save + working memory); answer with plain text. A short
    // answer produces no dump pieces, so no embedding request fires either.
    ON_CALL(*mOpenAI, chatStreaming(testing::_, testing::_))
        .WillByDefault([this](IOpenAIChat::Params, IOpenAIChat::Session session) {
            mCaptured << CapturedRequest { .session = std::move(session) };
            return makeTextResponse("empty");
        });

    auto dump = mApp->diaryDumpMessages();
    mAsync << dump;
    for (int i = 0; i < 100000 && !mAsync.empty(); ++i) {
        mLoop.iteration();
    }
    ASSERT_TRUE(dump.hasValue()) << "dump did not finish";

    ASSERT_EQ(mCaptured.size(), 3u);   // the turn + the two dump requests
    for (size_t i = 1; i < mCaptured.size(); ++i) {
        for (const auto& message : mCaptured[i].session) {
            EXPECT_EQ(occurrences(message.content, "<diary_entry id="), 0u)
                << "dump request " << i << " sees a card: " << message.content;
        }
    }
}

// ---------------------------------------------------------------------------
// A user message that itself begins with text equal to a card (the user pasted
// a card back) is not modified when nothing was injected by the Worker.
// ---------------------------------------------------------------------------
TEST_F(WorkerDiaryInjectionTest, UserCardLookalikeIsNotTouched) {
    setKnobs(0, 0.8f, 20, 500);
    const AString pastedCard =
        "<diary_entry id=1700000009 rel=1.00>\nsalad\nentry_read(1700000009) opens the full entry; "
        "entry_search searches more\n</diary_entry>\nand my actual question about the salad";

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
    saveEntry(ID_C, "Unrelated note\nCompletely different topic about trains.", {-1.0, 0.0, 0.0});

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
    saveEntry(ID_A, AString("Canteen salad story\n") + repeat(800), {1.0, 0.0, 0.0});
    saveEntry(ID_B, AString("Wrecking ball memory\n") + repeat(800), {0.8, 0.6, 0.0});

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
    saveEntry(ID_A, "just a salad story", {1.0, 0.0, 0.0});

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
    saveEntry(ID_A, "Canteen salad story\nWe were laughing about the salad incident the whole day.", {1.0, 0.0, 0.0});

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
    saveEntry(ID_A, "Canteen salad story\nWe were laughing ｜ about the salad incident.", {1.0, 0.0, 0.0});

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
    saveEntry(ID_A, longBody, {1.0, 0.0, 0.0});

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
