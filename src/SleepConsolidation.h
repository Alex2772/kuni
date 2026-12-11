#pragma once

#include "MaintenanceLog.h"

#include <AUI/Common/AString.h>
#include <AUI/Thread/AFuture.h>

#include <chrono>
#include <functional>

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
 * @brief How the consolidator ended: `done` / `aborted` / `failed`, plus the message of a failure.
 */
struct Outcome {
    AString journalOutcome;
    AString error;
};

struct SleepParams {
    /**
     * @brief The minutes the tool drew; the sleep is never shortened below them.
     */
    std::chrono::minutes duration;

    /**
     * @brief Puts the caller to sleep without blocking the thread: `AThread::asyncSleep` in production, a fake in
     *       tests.
     */
    std::function<AFuture<>(std::chrono::minutes)> sleeper;
};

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

}   // namespace sleep_consolidation
