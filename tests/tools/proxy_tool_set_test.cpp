//
// Tests for the proxy tool set (proxy_tool_set): one of each diary reader, and `sleep` only when the
// caller passes it - the Telegram-on factory passes none (a proxy client or a prompt injection through one must
// not put the live account to sleep), the proxy-only instance passes it wired to its own diary.
//

#include "tools/proxy_tool_set.h"

#include "tools/sleep.h"

#include "../OpenAIMock.h"
#include "../common.h"

#include <gtest/gtest.h>

namespace {

APath makeToolSetDiaryDir(AStringView name) {
    auto dir = APath("test_data") / AString(name);
    if (dir.isDirectoryExists()) {
        dir.removeDirContentsRecursive();
    } else {
        dir.makeDirs();
    }
    return dir;
}

// a consolidator the membership tests never invoke: the handler of `sleep` is not called here
sleep_consolidation::Consolidator noopConsolidator() {
    return [](const maintenance_log::Session&) {
        return AFuture<sleep_consolidation::Outcome>::fromValue(
          sleep_consolidation::Outcome { .journalOutcome = "done" });
    };
}

void expectReadersPresent(const OpenAITools& tools) {
    for (const char* oldReader : { "entry_read", "page_read", "digest_read", "ask" }) {
        EXPECT_FALSE(tools.handlers().contains(oldReader));
    }
    for (const char* name : { "diary_search", "diary_read", "diary_grep", "diary_find_pages", "diary_overview" }) {
        EXPECT_TRUE(tools.handlers().contains(name)) << name << " is missing from the proxy tool set";
    }
}

}   // namespace

TEST(ProxyToolSetTest, TelegramOnSetHasNoSleep) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeToolSetDiaryDir("proxy_tool_set_diary"), .openAI = openAI});

    auto tools = tools::proxyToolSet(diary, std::nullopt);

    EXPECT_FALSE(tools.handlers().contains("sleep"));
    expectReadersPresent(tools);
    EXPECT_EQ(tools.handlers().size(), 5u);
}

TEST(ProxyToolSetTest, StandaloneSetContainsSleep) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeToolSetDiaryDir("proxy_tool_set_diary"), .openAI = openAI});

    auto tools = tools::proxyToolSet(diary, tools::sleep([] {}, noopConsolidator()));

    EXPECT_TRUE(tools.handlers().contains("sleep"));
    expectReadersPresent(tools);
    EXPECT_EQ(tools.handlers().size(), 6u);
}
