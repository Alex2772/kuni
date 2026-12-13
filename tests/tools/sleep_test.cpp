//
// Tests for the sleep tool (tools/sleep): the handler takes the account offline once, draws a night of 120-360
// minutes, runs the consolidator next to the sleep under the night's journal session and returns the wake-up
// message. Offline: a fake sleeper completes on the test's command, the journal goes to a scratch file.
//

#include "tools/sleep.h"

#include "../OpenAIMock.h"
#include "../common.h"
#include "util/await_synchronously.h"

#include <AUI/Thread/AEventLoop.h>
#include <AUI/Thread/AThread.h>

#include <gtest/gtest.h>

using namespace std::chrono_literals;

namespace {

APath makeSleepToolDiaryDir(AStringView name) {
    auto dir = APath("test_data") / AString(name);
    if (dir.isDirectoryExists()) {
        dir.removeDirContentsRecursive();
    } else {
        dir.makeDirs();
    }
    return dir;
}

/**
 * @brief A future the test completes by hand: the resolver is grabbed at creation, the resume of the awaiting
 *       coroutine is delivered through the message queue (see SleepConsolidationUnitTest).
 */
struct ManualSleeperGate {
    AFuture<void> future = nullptr;
    AOptional<AFuture<void>::Resolver> mResolver;

    ManualSleeperGate() {
        future = AFuture<void>::create([this](AFuture<void>::Resolver resolver) { mResolver = std::move(resolver); });
    }

    void complete() { mResolver->supplyValue(); }
};

/**
 * @brief Runs the event loop until `until` is satisfied; the check comes first, a settled night must not be
 *       pumped at all.
 */
void pumpUntil(AEventLoop& loop, const std::function<bool()>& until, int maxIterations = 1000) {
    for (int i = 0; i < maxIterations && !until(); ++i) {
        loop.iteration();
        AThread::processMessages();
    }
}

/**
 * @brief The parsed journal lines of the night, `session.begin` skipped.
 */
AVector<AJson> journalOf(const MaintenanceJournalGuard& guard) {
    AVector<AJson> lines;
    for (const auto& line : readMaintenanceJournal(guard.file)) {
        if (line["event"].asString() == "session.begin") {
            continue;
        }
        lines << line;
    }
    return lines;
}

OpenAITools::Ctx ctxFor(OpenAITools& tools) {
    return OpenAITools::Ctx {
      .tools = tools,
      .args = {},
      .temporaryContext = {},
      .allToolCalls = {},
    };
}

}   // namespace

TEST(SleepToolTest, TakesAccountOfflineAndSleepsTheDrawnNight) {
    MaintenanceJournalGuard guard("maintenance_log/sleep_tool.jsonl");
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeSleepToolDiaryDir("sleep_tool_diary"), .openAI = openAI});

    AEventLoop loop;
    IEventLoop::Handle loopHandle { &loop };
    ManualSleeperGate sleeperGate;

    int onOfflineCalls = 0;
    std::chrono::minutes drawn { 0 };
    int consolidatorCalls = 0;
    AString consolidatorSessionId;

    auto tool = tools::sleep(
      [&] { ++onOfflineCalls; },
      [&](const maintenance_log::Session& session) -> AFuture<sleep_consolidation::Outcome> {
          ++consolidatorCalls;
          consolidatorSessionId = session.id;
          return AFuture<sleep_consolidation::Outcome>::fromValue(
            sleep_consolidation::Outcome { .journalOutcome = "done" });
      },
      [&](std::chrono::minutes time) -> AFuture<> {
          drawn = time;
          return sleeperGate.future;
      });
    OpenAITools tools { tool };

    auto handler = tool.handler(ctxFor(tools));

    // the handler took the account offline and drew a night of 120-360 minutes before awaiting the sleeper
    EXPECT_EQ(onOfflineCalls, 1);
    EXPECT_GE(drawn, 120min);
    EXPECT_LE(drawn, 360min);
    EXPECT_EQ(consolidatorCalls, 1);
    EXPECT_FALSE(consolidatorSessionId.empty());
    EXPECT_FALSE(handler.hasResult());

    // sleep.begin is already journaled: the night is running
    const auto running = journalOf(guard);
    ASSERT_GE(running.size(), 1u);
    EXPECT_EQ(running[0]["event"].asString(), "sleep.begin");
    EXPECT_EQ(running[0]["sleep_minutes"].asLongInt(), drawn.count());

    sleeperGate.complete();
    pumpUntil(loop, [&] { return handler.hasResult(); });
    const auto message = *handler;
    EXPECT_TRUE(message.contains("You have been sleeping for {} minutes."_format(drawn.count()))) << message;

    const auto events = journalOf(guard);
    ASSERT_EQ(events.size(), 3u);   // sleep.begin + sleep.end + session.end
    EXPECT_EQ(events[1]["event"].asString(), "sleep.end");
    EXPECT_EQ(events[1]["slept_minutes"].asLongInt(), drawn.count());
    EXPECT_EQ(events[1]["extended_minutes"].asLongInt(), 0);
    EXPECT_EQ(events[2]["event"].asString(), "session.end");
    EXPECT_EQ(events[2]["outcome"].asString(), "done");
}
