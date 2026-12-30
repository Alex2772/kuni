#pragma once

#include "MaintenanceLog.h"

#include <AUI/Common/AString.h>
#include <AUI/Common/AMap.h>
#include <AUI/Common/AStringVector.h>
#include <AUI/Thread/AFuture.h>

#include <chrono>
#include <functional>

class Diary;
class IOpenAIChat;

/**
 * @brief The `sleep` tool's night: the drawn sleep runs and, next to it, the maintenance work consolidates what
 *       the day brought (see PyramidBuild.h). The sleep is never shortened; when the consolidator is still working
 *       when the drawn minutes are over, the sleep is extended until it is done — journaled as `sleep.extended`.
 * @details
 * The journal session belongs to the night: `sleep.begin`, `sleep.extended` and `sleep.end` go out with the
 * pyramid events of the same session, one session per sleep. An exception inside the consolidator becomes a
 * `failed` outcome — never an unhandled exception in the tool handler; Kuni wakes up either way.
 */
namespace sleep_consolidation {

/**
 * @brief Only notes published during this consolidation, grouped by the work that produced them.
 */
struct MemoryIndex {
    AStringVector createdPages;
    AStringVector rebuiltPages;
    AMap<int, AStringVector> writtenDigests;

    [[nodiscard]] bool empty() const {
        return createdPages.empty() && rebuiltPages.empty() && writtenDigests.empty();
    }
};

/** How the consolidator ended, including the files reported by its stages. */
struct Outcome {
    AString journalOutcome;
    AString error;
    MemoryIndex memory;
    AOptional<AString> organizerStoppedBy;
    bool organizerCompleted = true;
};

/**
 * @brief Puts the caller to sleep without blocking the thread: `AThread::asyncSleep` in production ({@link
 *       asyncSleeper}), a fake in tests.
 */
using Sleeper = std::function<AFuture<>(std::chrono::minutes)>;

struct SleepParams {
    /**
     * @brief The planned minutes (drawn by the tool, or zero with `--skip-synthetic-sleep`); the sleep is never
     *       shortened below them.
     */
    std::chrono::minutes duration;

    /**
     * @brief Puts the caller to sleep without blocking the thread: {@link asyncSleeper} in production, a fake in
     *       tests.
     */
    Sleeper sleeper;

    /** Receives the private index after waking, or an empty string when the night published no notes. */
    std::function<void(AStringView)> onWake;
};

/**
 * @brief The production sleeper: `AThread::asyncSleep` over the planned minutes.
 */
AFuture<> asyncSleeper(std::chrono::minutes time);

/**
 * @brief The work that runs next to the sleep. It receives the night's journal session, so its events land in the
 *       same session as the sleep's (`BuildOptions::session` of the pyramid build).
 */
using Consolidator = std::function<AFuture<Outcome>(const maintenance_log::Session&)>;

/**
 * @brief Sleeps for the planned minutes, runs the consolidator next to it, extends the sleep until the
 *       consolidator is done, and returns the wake-up message with the actual minutes slept.
 */
AFuture<AString> sleep(SleepParams params, Consolidator consolidator);

/**
 * @brief The work of one sleep, running next to it without a time budget of its own: the stages compose here, the
 *       outcome tells the sleep how the night ended.
 * @details
 * The page pass goes first: the digests written the same night link the pages created that night. It runs to the
 * end (no time budget; only five failed requests in a row or a per-entry give-up stop it early) and is journaled
 * through the sleep's session; a pass that stopped on failures does not prevent the pyramid. Then
 * `pyramid::buildIncremental` over the diary, which stops on three digests failed in a row (an endpoint that went
 * away must not burn the whole night); whatever it does not finish waits for the next sleep. Last the
 * harness-owned pages are refreshed over the pyramid the same night wrote: a page whose digests changed is
 * rebuilt, keeping its file name and frontmatter. No time limit: a sleep that ends early is extended until this
 * returns (see SleepConsolidation.h).
 *
 * Lives here rather than in App: the proxy-only instance (no Telegram) consolidates by itself through the same
 * stages, and App contributes nothing Telegram-specific to them.
 *
 * The session is taken by value: this is a coroutine, and a reference parameter outlives no caller — the caller's
 * temporary (or a caller's own frame that the coroutine reads across suspensions) may be gone by the first resume,
 * and every later `session` read answers with dead stack bytes.
 */
AFuture<Outcome> consolidateDiary(Diary& diary, _<IOpenAIChat> openAI, maintenance_log::Session session);

}   // namespace sleep_consolidation
