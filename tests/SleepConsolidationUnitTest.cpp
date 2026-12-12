//
// Tests for the sleep tool's night (SleepConsolidation): the sleep is never shortened and the message carries the
// planned minutes when the consolidator is faster; a consolidator that is still working when the drawn minutes
// are over extends the sleep, and that is journaled; a throwing consolidator ends as failed and Kuni still wakes
// up. Offline: a fake sleeper, manual futures, no Telegram.
//

#include <SleepConsolidation.h>

#include "common.h"

#include <AUI/Thread/AEventLoop.h>
#include <AUI/Thread/AThread.h>

#include <gtest/gtest.h>

using namespace std::chrono_literals;

namespace {

/**
 * @brief Runs the event loop until `until` is satisfied. The check comes first: `AEventLoop::iteration` blocks
 *       when no event is pending, and a resolver resume is delivered through the message queue, so a settled
 *       night must not be pumped at all.
 */
void pumpUntil(AEventLoop& loop, const std::function<bool()>& until, int maxIterations = 1000) {
    for (int i = 0; i < maxIterations && !until(); ++i) {
        loop.iteration();
        AThread::processMessages();
    }
}

/**
 * @brief A future the test completes by hand: the resolver is grabbed at creation (AFuture::create runs its body
 *       on the calling thread) and fired when the test says so.
 */
struct ManualSleeperGate {
    // nullptr: AFuture has no default constructor; the real future is assigned in the constructor body, after
    // mResolver is constructed (a default member initializer would run before it)
    AFuture<void> future = nullptr;
    AOptional<AFuture<void>::Resolver> mResolver;

    // the resolver is grabbed in the constructor body: a default member initializer would run before mResolver
    // is constructed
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
        future = AFuture<sleep_consolidation::Outcome>::create([this](AFuture<sleep_consolidation::Outcome>::Resolver
                                                                        resolver) {
            mResolver = std::move(resolver);
        });
    }

    void complete(sleep_consolidation::Outcome value) { mResolver->supplyValue(std::move(value)); }
};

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

const AJson* findEvent(const AVector<AJson>& lines, AStringView name) {
    for (const auto& line : lines) {
        if (line["event"].asString() == name) {
            return &line;
        }
    }
    return nullptr;
}

/**
 * @brief One night: the fake sleeper completes on the test's command, the consolidator runs next to it and gets
 *       the night's journal session.
 */
struct Night {
    explicit Night(AStringView journalName) : guard(journalName) {}

    MaintenanceJournalGuard guard;
    AEventLoop loop;
    IEventLoop::Handle loopHandle { &loop };
    ManualSleeperGate sleeper;                 // fired when the drawn minutes are over
    ManualOutcomeGate consolidation;
    bool consolidatorReady = true;             // the consolidator's future is pre-completed
    bool sleeperCalled = false;
    std::chrono::minutes gotDuration { 0 };
    AString consolidatorSessionId;

    AFuture<AString> start(sleep_consolidation::Outcome ready = { .journalOutcome = "done" }) {
        return sleep_consolidation::sleep(
          sleep_consolidation::SleepParams {
            .duration = 120min,
            .sleeper = [this](std::chrono::minutes time) -> AFuture<> {
                gotDuration = time;
                sleeperCalled = true;
                return sleeper.future;
            },
          },
          [this, ready](const maintenance_log::Session& session) -> AFuture<sleep_consolidation::Outcome> {
              // the session of the night reaches the consolidator: its pyramid events land in the same session
              consolidatorSessionId = session.id;
              if (consolidatorReady) {
                  return AFuture<sleep_consolidation::Outcome>::fromValue(ready);
              }
              return consolidation.future;
          });
    }

    /**
     * @brief The drawn minutes pass; the resolver resumes the awaiting coroutine on the calling thread.
     */
    void sleeperDone() { sleeper.complete(); }
};

}   // namespace

// A consolidator that finishes at once: the handler still waits the full planned time (the sleeper is awaited
// first), the message carries the planned minutes, and the journal has no sleep.extended.
TEST(SleepConsolidationTest, FastConsolidatorSleepsFullPlannedTime) {
    Night night("maintenance_log/sleep_fast.jsonl");
    auto handler = night.start();

    // the consolidator started next to the sleep and got the night's session; the handler waits on the sleeper
    ASSERT_TRUE(night.sleeperCalled);
    EXPECT_EQ(night.gotDuration, 120min);
    EXPECT_FALSE(night.consolidatorSessionId.empty());
    EXPECT_FALSE(handler.hasResult());

    night.sleeperDone();
    pumpUntil(night.loop, [&] { return handler.hasResult(); });
    const auto message = *handler;

    EXPECT_TRUE(message.contains("You have been sleeping for 120 minutes.")) << message;
    EXPECT_TRUE(message.contains("Current time:")) << message;

    const auto events = journalOf(night.guard);
    ASSERT_EQ(events.size(), 3u);   // sleep.begin + sleep.end + session.end, no sleep.extended
    EXPECT_EQ(events[0]["event"].asString(), "sleep.begin");
    EXPECT_EQ(events[0]["sleep_minutes"].asLongInt(), 120);
    EXPECT_EQ(events[1]["event"].asString(), "sleep.end");
    EXPECT_EQ(events[1]["sleep_minutes"].asLongInt(), 120);
    EXPECT_EQ(events[1]["slept_minutes"].asLongInt(), 120);
    EXPECT_EQ(events[1]["extended_minutes"].asLongInt(), 0);
    EXPECT_EQ(events[2]["event"].asString(), "session.end");
    EXPECT_EQ(events[2]["outcome"].asString(), "done");
}

// A consolidator that is released only after the sleeper returned: the handler returns after the release, the
// sleep is extended, and sleep.extended / sleep.end are journaled with the extended minutes.
TEST(SleepConsolidationTest, StillRunningConsolidatorExtendsTheSleep) {
    Night night("maintenance_log/sleep_extended.jsonl");
    night.consolidatorReady = false;   // the consolidation does not finish inside the drawn minutes
    auto handler = night.start();

    night.sleeperDone();
    // the resume is delivered through the message queue: let the handler reach the extension decision (the
    // sleep.extended line) before the consolidator is released, or the decision would see the release already done
    pumpUntil(night.loop,
              [&] { return findEvent(journalOf(night.guard), "sleep.extended") != nullptr; });
    // the consolidation is still running: the handler does not wake with the drawn minutes
    EXPECT_FALSE(handler.hasResult());

    night.consolidation.complete(sleep_consolidation::Outcome { .journalOutcome = "done" });
    pumpUntil(night.loop, [&] { return handler.hasResult(); });
    const auto message = *handler;

    const auto events = journalOf(night.guard);
    ASSERT_EQ(events.size(), 4u);   // sleep.begin + sleep.extended + sleep.end + session.end
    EXPECT_EQ(events[1]["event"].asString(), "sleep.extended");
    EXPECT_EQ(events[1]["waited_minutes"].asLongInt(), 120);
    EXPECT_EQ(events[2]["event"].asString(), "sleep.end");
    EXPECT_EQ(events[2]["sleep_minutes"].asLongInt(), 120);
    EXPECT_EQ(events[2]["extended_minutes"].asLongInt() + 120, events[2]["slept_minutes"].asLongInt());
    const auto sleptLine = "You have been sleeping for {} minutes."_format(events[2]["slept_minutes"].asLongInt());
    EXPECT_TRUE(message.contains(sleptLine)) << message;
    EXPECT_EQ(events[3]["outcome"].asString(), "done");
}

// A consolidator that throws: the outcome is failed, and the message is still returned — Kuni wakes up.
TEST(SleepConsolidationTest, ThrowingConsolidatorFailsAndKuniStillWakes) {
    Night night("maintenance_log/sleep_throw.jsonl");
    auto handler = sleep_consolidation::sleep(
      sleep_consolidation::SleepParams {
        .duration = 200min,
        .sleeper = [&](auto) { return night.sleeper.future; },
      },
      [&](const maintenance_log::Session&) -> AFuture<sleep_consolidation::Outcome> {
          throw AException("the model endpoint is gone");
      });

    EXPECT_FALSE(night.sleeper.future.hasResult());
    night.sleeperDone();
    pumpUntil(night.loop, [&] { return handler.hasResult(); });

    const auto message = *handler;
    EXPECT_TRUE(message.contains("You have been sleeping for 200 minutes.")) << message;

    const auto events = journalOf(night.guard);
    const auto* sessionEnd = findEvent(events, "session.end");
    ASSERT_NE(sessionEnd, nullptr);
    EXPECT_EQ((*sessionEnd)["outcome"].asString(), "failed");
    EXPECT_TRUE((*sessionEnd)["error"].asString().contains("model endpoint is gone"));
    // sleep.end was journaled all the same
    EXPECT_NE(findEvent(events, "sleep.end"), nullptr);
}

// The consolidator's own outcome lands in the session: aborted, from the abort guard of the pyramid build.
TEST(SleepConsolidationTest, ConsolidatorOutcomeIsJournaled) {
    Night night("maintenance_log/sleep_aborted.jsonl");
    auto handler = night.start(sleep_consolidation::Outcome { .journalOutcome = "aborted" });

    night.sleeperDone();
    pumpUntil(night.loop, [&] { return handler.hasResult(); });

    const auto message = *handler;
    EXPECT_TRUE(message.contains("You have been sleeping for 120 minutes.")) << message;
    const auto events = journalOf(night.guard);
    ASSERT_EQ(events.size(), 3u);   // sleep.begin + sleep.end + session.end
    EXPECT_EQ(events[0]["event"].asString(), "sleep.begin");
    EXPECT_EQ(events[0]["sleep_minutes"].asLongInt(), 120);
    EXPECT_EQ(events[1]["event"].asString(), "sleep.end");
    const auto* sessionEnd = findEvent(events, "session.end");
    ASSERT_NE(sessionEnd, nullptr);
    EXPECT_EQ((*sessionEnd)["outcome"].asString(), "aborted");
}
