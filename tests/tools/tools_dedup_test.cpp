//
// Tests for misc.tools_dedup: the guardrail that stops a diary tool from repeating what the conversation
// context already holds. With the knob off (the default) every output is byte-identical to the ungated one;
// with it on, an identical repeat of a marked call is answered by a stub (rule 1, here through
// OpenAITools::handleToolCalls), the readers' stubs live in the per-tool suites (rule 2) and the card
// compression in diary_grep/diary_search (rule 3).
//

#include "tools/proxy_tool_set.h"
#include "tools/diary_grep.h"
#include "tools/diary_read.h"
#include "tools/diary_search.h"
#include "tools/diary_search_excerpt.h"

#include "../OpenAIMock.h"
#include "../common.h"
#include "AUI/Json/Conversion.h"
#include "config.h"
#include "util/await_synchronously.h"
#include "util/context_dedup.h"

#include <AUI/IO/AFileOutputStream.h>
#include <AUI/Thread/AAsyncHolder.h>
#include <AUI/Thread/AEventLoop.h>

#include <gmock/gmock.h>

using namespace testing;

namespace {

APath makeDiaryDir(AStringView name) {
    auto dir = APath("test_data") / AString(name);
    if (dir.isDirectoryExists()) {
        dir.removeDirContentsRecursive();
    } else {
        dir.makeDirs();
    }
    return dir;
}

void saveEntry(Diary& diary, AString id, AString body, std::valarray<double> embedding = {}) {
    diary.save(Diary::EntryEx {
      .id = std::move(id),
      .metadata = {
        .embedding = std::move(embedding),
      },
      .freeformBody = std::move(body),
    });
}

OpenAITools::Ctx ctxFor(OpenAITools& tools, AJson args) {
    return OpenAITools::Ctx {
      .tools = tools,
      .args = std::move(args),
      .temporaryContext = emptySession(),
      .allToolCalls = noToolCalls(),
    };
}

OpenAITools::Ctx ctxIn(OpenAITools& tools, AJson args, const IOpenAIChat::Session& context) {
    return OpenAITools::Ctx {
      .tools = tools,
      .args = std::move(args),
      .temporaryContext = context,
      .allToolCalls = noToolCalls(),
    };
}

/**
 * @brief An assistant tool call and its result - the shape one round sits in the context in.
 */
IOpenAIChat::Message::ToolCall callIn(const AString& id, AString toolName, AString argsJson) {
    return IOpenAIChat::Message::ToolCall {
      .id = id,
      .type = "function",
      .function = { .name = std::move(toolName), .arguments = std::move(argsJson) },
    };
}

IOpenAIChat::Session contextWith(const IOpenAIChat::Message::ToolCall& call, AString result) {
    IOpenAIChat::Session session;
    session << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::ASSISTANT,
        .content = {},
        .tool_calls = { call },
    };
    session << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::TOOL,
        .content = std::move(result),
        .tool_call_id = call.id,
    };
    return session;
}

/**
 * @brief Sets misc.tools_dedup for the scope of the object: config() is a process-wide singleton shared by all
 *        suites, so the previous value is restored when the guard dies.
 */
struct ToolsDedupGuard {
    explicit ToolsDedupGuard(bool value) : saved(config().toolsDedup) {
        const_cast<Config&>(config()).toolsDedup = value;
    }
    ~ToolsDedupGuard() { const_cast<Config&>(config()).toolsDedup = saved; }
    bool saved;
};

/**
 * @brief Two entries matching "полк" written into a fresh diary under the given directory.
 */
void saveDedupFixture(Diary& diary) {
    saveEntry(diary, "1000", "Полка для специй у окна.", std::valarray<double> { 1.0, 0.0, 0.0 });
    saveEntry(diary, "2000", "Хорёк спит на той полке.", std::valarray<double> { 0.0, 1.0, 0.0 });
}

}   // namespace

// =====================================================================
// The baseline: with the knob off the context changes nothing.
// =====================================================================

TEST(ToolsDedupTest, KnobOffOutputsAreByteIdentical) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("tools_dedup_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});
    saveDedupFixture(diary);

    auto read = tools::diaryRead(diary);
    auto grep = tools::diaryGrep(diary);
    auto search = tools::diarySearch(diary);
    OpenAITools tools {};

    // the searches and the read answer from the diary, the embeddings are mocked
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    const auto context = contextWith(
        callIn("call_1", "diary_read", R"({"note": "1000"})"),
        "<diary_entry id=\"1000\">\nПолка для специй у окна.\n</diary_entry>");

    ToolsDedupGuard off(false);

    const auto readWithout =
        util::await_synchronously(read.handler(ctxFor(tools, AJson::Object { { "note", "1000" } })));
    const auto readWith = util::await_synchronously(read.handler(ctxIn(tools, AJson::Object { { "note", "1000" } }, context)));
    EXPECT_EQ(readWithout, readWith);

    const auto grepArgs = AJson::Object { {"pattern", "полк"} };
    const auto grepWithout = util::await_synchronously(grep.handler(ctxFor(tools, grepArgs)));
    const auto grepWith = util::await_synchronously(grep.handler(ctxIn(tools, grepArgs, context)));
    EXPECT_EQ(grepWithout, grepWith);

    const auto searchArgs = AJson::Object { {"query", "полка специи"}, {"max_results", AJson()} };
    const auto searchWithout = util::await_synchronously(search.handler(ctxFor(tools, searchArgs)));
    const auto searchWith = util::await_synchronously(search.handler(ctxIn(tools, searchArgs, context)));
    EXPECT_EQ(searchWithout, searchWith);
}

// =====================================================================
// Rule 1: an identical repeat of a marked call is answered by a stub instead of running.
// =====================================================================

TEST(ToolsDedupTest, SameCallInContextIsStubbedAndDifferentArgsRun) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("tools_dedup_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});
    saveDedupFixture(diary);

    OpenAITools tools { tools::diaryGrep(diary) };

    // grep never consults the embedding model
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    const auto context = contextWith(
        callIn("call_1", "diary_grep", R"({"pattern": "полк", "max_results": null})"),
        "<diary_grep pattern=\"полк\" notes_matched=\"2\" shown=\"2\">\n## [[1000]]\n\n**Полка** для специй у окна.\n\n</diary_grep>");

    ToolsDedupGuard on(true);

    // the same call again: the stub, and the search does not run (no diary_grep tags in the answer)
    const auto repeated = util::await_synchronously(
        tools.handleToolCalls({ callIn("call_2", "diary_grep", R"({"pattern": "полк", "max_results": null})") },
                              nullptr, context));
    EXPECT_EQ(repeated.size(), 1);
    EXPECT_TRUE(repeated.first().content.contains("#diary_grep")) << "result = " << repeated.first().content;
    EXPECT_TRUE(repeated.first().content.contains("already called with the same arguments"))
        << "result = " << repeated.first().content;
    EXPECT_TRUE(repeated.first().content.contains("not repeated")) << "result = " << repeated.first().content;
    EXPECT_FALSE(repeated.first().content.contains("<diary_grep")) << "result = " << repeated.first().content;

    // other arguments: the search runs
    const auto other = util::await_synchronously(
        tools.handleToolCalls({ callIn("call_3", "diary_grep", R"({"pattern": "хорёк", "max_results": null})") },
                              nullptr, context));
    EXPECT_TRUE(other.first().content.contains("<diary_grep")) << "result = " << other.first().content;
}

TEST(ToolsDedupTest, SleepAllowsReadingANewRevisionUnderTheSameNoteId) {
    const auto args = R"({"note":"digest-L2-0001"})";
    auto session = contextWith(callIn("old-read", "diary_read", args),
        "<digest id=\"digest-L2-0001\">\nThe digest awaits rebuild.\n</digest>");
    EXPECT_TRUE(context_dedup::sameCallInContext(session, "diary_read", AJson::fromString(args)));
    EXPECT_TRUE(context_dedup::openedNotes(session).contains("digest-l2-0001"));

    const auto wake = contextWith(callIn("night", "sleep", "{}"),
        AString("Success.\n") + context_dedup::DIARY_VIEWS_REFRESHED);
    for (const auto& message : wake) {
        session << message;
    }

    EXPECT_FALSE(context_dedup::sameCallInContext(session, "diary_read", AJson::fromString(args)));
    EXPECT_TRUE(context_dedup::openedNotes(session).empty());
}

TEST(ToolsDedupTest, TwoIdenticalCallsInOneBatchSecondIsAStub) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("tools_dedup_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});
    saveDedupFixture(diary);

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    OpenAITools tools { tools::diaryGrep(diary) };

    const auto argsJson = R"({"pattern": "полк", "max_results": null})";

    {
        ToolsDedupGuard on(true);
        const auto results = util::await_synchronously(tools.handleToolCalls(
            { callIn("call_1", "diary_grep", argsJson), callIn("call_2", "diary_grep", argsJson) }));
        ASSERT_EQ(results.size(), 2);
        // the first runs, the second is the stub - no second listing
        EXPECT_TRUE(results[0].content.contains("<diary_grep")) << "result = " << results[0].content;
        EXPECT_TRUE(results[1].content.contains("not repeated")) << "result = " << results[1].content;
        EXPECT_FALSE(results[1].content.contains("<diary_grep")) << "result = " << results[1].content;
    }
    {
        // knob off: both run
        ToolsDedupGuard off(false);
        const auto results = util::await_synchronously(tools.handleToolCalls(
            { callIn("call_1", "diary_grep", argsJson), callIn("call_2", "diary_grep", argsJson) }));
        ASSERT_EQ(results.size(), 2);
        EXPECT_TRUE(results[0].content.contains("<diary_grep")) << "result = " << results[0].content;
        EXPECT_TRUE(results[1].content.contains("<diary_grep")) << "result = " << results[1].content;
    }
}

// =====================================================================
// The proxy's conversation arrives as requestJson["messages"]: fields Kuni's Message does not know must not
// break the conversion the dedup guards read.
// =====================================================================

TEST(ToolsDedupTest, ContextFromMessagesWithForeignFieldsStillDedups) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("tools_dedup_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});
    saveDedupFixture(diary);

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    OpenAITools tools { tools::diaryGrep(diary) };

    // a client request as an IDE sends it: multimodal content parts, unknown keys, an index field
    static constexpr auto MESSAGES = R"([
        {"role": "system", "content": "You are a coding assistant.", "cache_control": {"type": "ephemeral"}},
        {"role": "user", "content": [{"type": "text", "text": "что на полке?"}], "metadata": {"request_id": 42}},
        {"role": "assistant", "content": "", "name": "kuni_proxy",
         "tool_calls": [{"id": "call_9", "type": "function", "index": 0,
                         "function": {"name": "diary_grep", "arguments": "{\"pattern\": \"полк\", \"max_results\": null}"}}]},
        {"role": "tool", "tool_call_id": "call_9",
         "content": "<diary_grep pattern=\"полк\" notes_matched=\"2\" shown=\"2\">\n## [[1000]]\n\n**Полка** для специй у окна.\n\n</diary_grep>"}
    ])";
    const auto context = aui::from_json<IOpenAIChat::Session>(AJson::fromString(MESSAGES));

    ToolsDedupGuard on(true);
    const auto repeated = util::await_synchronously(
        tools.handleToolCalls({ callIn("call_10", "diary_grep", R"({"pattern": "полк", "max_results": null})") },
                              nullptr, context));
    EXPECT_TRUE(repeated.first().content.contains("not repeated")) << "result = " << repeated.first().content;
    EXPECT_FALSE(repeated.first().content.contains("<diary_grep")) << "result = " << repeated.first().content;
}

// =====================================================================
// The flag: set on the diary readers and the two searches, on nothing else, and not serialised.
// =====================================================================

TEST(ToolsDedupTest, FlagIsSetOnReadersAndSearchesOnly) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("tools_dedup_diary"), .openAI = openAI});

    auto tools = tools::proxyToolSet(diary, std::nullopt);

    for (const char* name : { "diary_read", "diary_grep", "diary_search" }) {
        EXPECT_TRUE(tools.handlers().at(name).dedupWhenRepeated) << name << " must carry the dedup flag";
    }
    for (const char* name : { "diary_find_pages", "diary_overview" }) {
        EXPECT_FALSE(tools.handlers().at(name).dedupWhenRepeated) << name << " must not carry the dedup flag";
    }

    // the flag is not serialised: the schema of no tool changed
    const auto asJson = tools.asJson();
    for (const auto& entry : asJson.asArray()) {
        ASSERT_TRUE(entry["function"].isObject());
        EXPECT_FALSE(entry["function"].contains("dedupWhenRepeated"))
            << entry["function"]["name"].asString() << " serialised the dedup flag";
    }
    // diary_read's serialised schema carries exactly the fields it had before the flag existed
    const auto readJson = [&] {
        for (const auto& entry : asJson.asArray()) {
            if (entry["function"]["name"].asString() == "diary_read") {
                return entry["function"];
            }
        }
        return AJson();
    }();
    for (const char* key : { "type", "name", "description", "parameters", "strict" }) {
        EXPECT_TRUE(readJson.contains(key)) << "diary_read lost the " << key << " field";
    }
    EXPECT_FALSE(readJson.contains("dedupWhenRepeated"));
}

TEST(ToolsDedupTest, SearchExcerptDedupPreservesDifferentPassages) {
    IOpenAIChat::Session context;
    context << IOpenAIChat::Message {
      .role = IOpenAIChat::Message::Role::TOOL,
      .content = "<diary_search shown=\"1\">\n## [[Project note]]\n\nid=123 relatedness=1.0\nThe **project** was released.\n\n</diary_search>",
    };
    const auto excerpts = entry_tools::skimmedExcerpts(context);
    EXPECT_TRUE(entry_tools::alreadySkimmed(excerpts, "Project note", "The project was **released**."));
    EXPECT_FALSE(entry_tools::alreadySkimmed(excerpts, "Project note", "The project received reviews."));
    EXPECT_FALSE(entry_tools::alreadySkimmed(excerpts, "Another note", "The project was released."));
}
