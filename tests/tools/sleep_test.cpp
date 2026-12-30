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
 * @brief The same for the consolidator's outcome.
 */
struct ManualOutcomeGate {
    AFuture<sleep_consolidation::Outcome> future = nullptr;
    AOptional<AFuture<sleep_consolidation::Outcome>::Resolver> mResolver;

    ManualOutcomeGate() {
        future = AFuture<sleep_consolidation::Outcome>::create([this](AFuture<sleep_consolidation::Outcome>::Resolver resolver) {
            mResolver = std::move(resolver);
        });
    }

    void complete(sleep_consolidation::Outcome value) { mResolver->supplyValue(std::move(value)); }
};

const AJson* findEvent(const AVector<AJson>& lines, AStringView name) {
    for (const auto& line : lines) {
        if (line["event"].asString() == name) {
            return &line;
        }
    }
    return nullptr;
}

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
      .temporaryContext = emptySession(),
      .allToolCalls = noToolCalls(),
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
    const auto hours = std::chrono::duration_cast<std::chrono::hours>(drawn).count();
    const auto minutes = (drawn % 1h).count();
    EXPECT_TRUE(message.startsWith("You slept for {} hours and {} minute{}."_format(hours, minutes, minutes == 1 ? "" : "s")))
        << message;

    const auto events = journalOf(guard);
    ASSERT_EQ(events.size(), 3u);   // sleep.begin + sleep.end + session.end
    EXPECT_EQ(events[1]["event"].asString(), "sleep.end");
    EXPECT_EQ(events[1]["slept_minutes"].asLongInt(), drawn.count());
    EXPECT_EQ(events[1]["extended_minutes"].asLongInt(), 0);
    EXPECT_EQ(events[2]["event"].asString(), "session.end");
    EXPECT_EQ(events[2]["outcome"].asString(), "done");
}

// With --skip-synthetic-sleep: no minutes are drawn, the sleeper is asked for 0 minutes, and the tool waits only
// for the consolidator (sleep.begin carries sleep_minutes=0, sleep.extended fires while the consolidator runs,
// sleep.end and the wake-up message report the minutes actually slept).
TEST(SleepToolTest, SkipSyntheticSleepSleepsZeroAndWaitsForConsolidator) {
    MaintenanceJournalGuard guard("maintenance_log/sleep_tool_skip.jsonl");
    AEventLoop loop;
    IEventLoop::Handle loopHandle { &loop };
    ManualOutcomeGate consolidatorGate;

    int onOfflineCalls = 0;
    bool sleeperCalled = false;
    auto requestedDuration = 999min;
    int consolidatorCalls = 0;

    auto tool = tools::sleep(
        [&] { ++onOfflineCalls; },
        [&](const maintenance_log::Session&) -> AFuture<sleep_consolidation::Outcome> {
            ++consolidatorCalls;
            return consolidatorGate.future;
        },
        [&](std::chrono::minutes time) -> AFuture<> {
            sleeperCalled = true;
            requestedDuration = time;
            return AFuture<>::fromValue();
        },
        { .skipSyntheticSleep = true });
    // the flag stays out of the model's reach: never exposed as a tool parameter
    EXPECT_TRUE(tool.parameters.properties.empty());

    OpenAITools tools { tool };
    auto handler = tool.handler(ctxFor(tools));

    EXPECT_EQ(onOfflineCalls, 1);
    EXPECT_EQ(consolidatorCalls, 1);
    ASSERT_TRUE(sleeperCalled);
    EXPECT_EQ(requestedDuration, 0min);

    // the zero-minute sleeper has already completed while the consolidator still runs: the night enters
    // sleep.extended and stays asleep until the consolidator finishes
    pumpUntil(loop, [&] { return findEvent(journalOf(guard), "sleep.extended") != nullptr; });
    EXPECT_FALSE(handler.hasResult());

    consolidatorGate.complete(sleep_consolidation::Outcome { .journalOutcome = "done" });
    pumpUntil(loop, [&] { return handler.hasResult(); });
    const auto message = *handler;

    const auto events = journalOf(guard);
    ASSERT_EQ(events.size(), 4u);   // sleep.begin + sleep.extended + sleep.end + session.end
    EXPECT_EQ(events[0]["event"].asString(), "sleep.begin");
    EXPECT_EQ(events[0]["sleep_minutes"].asLongInt(), 0);
    EXPECT_EQ(events[1]["event"].asString(), "sleep.extended");
    EXPECT_EQ(events[1]["waited_minutes"].asLongInt(), 0);
    EXPECT_EQ(events[2]["event"].asString(), "sleep.end");
    EXPECT_EQ(events[2]["sleep_minutes"].asLongInt(), 0);
    EXPECT_EQ(events[2]["slept_minutes"].asLongInt(), events[2]["extended_minutes"].asLongInt());
    EXPECT_EQ(events[3]["event"].asString(), "session.end");
    EXPECT_EQ(events[3]["outcome"].asString(), "done");
    const auto sleptMinutes = events[2]["slept_minutes"].asLongInt();
    const auto hours = sleptMinutes / 60;
    const auto minutes = sleptMinutes % 60;
    EXPECT_TRUE(message.startsWith("You slept for {} hour{} and {} minute{}."_format(
        hours, hours == 1 ? "" : "s", minutes, minutes == 1 ? "" : "s"))) << message;
}

// Without the flag (default off and explicit false): the sleeper is asked for a drawn night in 120..360 minutes.
TEST(SleepToolTest, WithoutSkipFlagDrawsBetween120And360Minutes) {
    MaintenanceJournalGuard guard("maintenance_log/sleep_tool_drawn.jsonl");
    AEventLoop loop;
    IEventLoop::Handle loopHandle { &loop };

    auto lastRequested = 0min;
    auto tool = tools::sleep(
        [] {},
        [](const maintenance_log::Session&) -> AFuture<sleep_consolidation::Outcome> {
            return AFuture<sleep_consolidation::Outcome>::fromValue(sleep_consolidation::Outcome {
              .journalOutcome = "done" });
        },
        [&](std::chrono::minutes time) -> AFuture<> {
            lastRequested = time;
            return AFuture<>::fromValue();
        },
        { .skipSyntheticSleep = false });
    EXPECT_TRUE(tool.parameters.properties.empty());

    OpenAITools tools { tool };
    for (int i = 0; i < 16; ++i) {
        lastRequested = 0min;
        auto handler = tool.handler(ctxFor(tools));
        pumpUntil(loop, [&] { return handler.hasResult(); });
        EXPECT_GE(lastRequested, 120min);
        EXPECT_LE(lastRequested, 360min);
    }
}
