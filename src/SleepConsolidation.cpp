//
// SleepConsolidation: the sleep tool's night — the drawn sleep and, next to it, the maintenance work. The sleep is
// never shortened; a consolidator that is still working when the drawn minutes are over extends it, and that is
// journaled. See SleepConsolidation.h.
//

#include "SleepConsolidation.h"

#include "Diary.h"
#include "IOpenAIChat.h"
#include "PageLifecycle.h"
#include "PyramidBuild.h"
#include "util/context_dedup.h"

#include <AUI/Logging/ALogger.h>
#include <AUI/Thread/AThread.h>

static constexpr auto LOG_TAG = "Sleep";

namespace sleep_consolidation {

AFuture<> asyncSleeper(std::chrono::minutes time) {
    co_await AThread::asyncSleep(time);
}

AFuture<AString> sleep(SleepParams params, Consolidator consolidator) {
    const auto startedAt = std::chrono::steady_clock::now();
    const auto session = maintenance_log::begin("sleep");
    const auto planned = params.duration;
    maintenance_log::log(session, "sleep.begin", { .sleepMinutes = static_cast<int>(planned.count()) });
    ALogger::info(LOG_TAG) << "Sleeping for {} minutes; the consolidation runs next to it"_format(planned.count());

    // a consolidator that throws before it even returns a future must not escape either
    AFuture<Outcome> consolidation = [&]() -> AFuture<Outcome> {
        try {
            return consolidator(session);
        } catch (const AException& e) {
            ALogger::warn(LOG_TAG) << "the consolidator failed to start: " << e.getMessage();
            return AFuture<Outcome>::fromValue(Outcome { .journalOutcome = "failed", .error = e.getMessage() });
        }
    }();

    co_await params.sleeper(planned);
    const bool extended = !consolidation.hasResult();
    const auto extensionStartedAt = std::chrono::steady_clock::now();
    if (extended) {
        // the drawn minutes are over and the consolidation is still going: she sleeps on until it is done
        maintenance_log::log(session, "sleep.extended", { .waitedMinutes = static_cast<int>(planned.count()) });
        ALogger::info(LOG_TAG) << "The consolidation is still running; extending the sleep";
    }

    Outcome outcome;
    try {
        outcome = co_await consolidation;
    } catch (const AException& e) {
        outcome = Outcome { .journalOutcome = "failed", .error = e.getMessage() };
    }

    // the extension is measured in whole minutes; without one she slept exactly the planned time
    const auto extendedMinutes =
      extended ? std::chrono::duration_cast<std::chrono::minutes>(std::chrono::steady_clock::now() -
                                                                  extensionStartedAt)
               : std::chrono::minutes { 0 };
    const auto slept = planned + extendedMinutes;
    maintenance_log::log(session, "sleep.end", { .sleepMinutes = static_cast<int>(planned.count()),
                                                 .sleptMinutes = static_cast<int>(slept.count()),
                                                 .extendedMinutes = static_cast<int>(extendedMinutes.count()) });
    maintenance_log::end(session, { .outcome = outcome.journalOutcome,
                                    .error = outcome.error.empty() ? AOptional<AString> {}
                                                                   : AOptional<AString> { outcome.error },
                                    .seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                                             startedAt)
                                               .count() });
    ALogger::info(LOG_TAG) << "Woke up after {} minutes (extended by {}); consolidation: {}"_format(
      slept.count(), extendedMinutes.count(), outcome.journalOutcome);
    co_return "Success.\n\nYou have been sleeping for {} minutes. Current time: {} UTC\n{}"_format(
      slept.count(), std::chrono::system_clock::now(), context_dedup::DIARY_VIEWS_REFRESHED);
}

AFuture<Outcome> consolidateDiary(Diary& diary, _<IOpenAIChat> openAI, maintenance_log::Session session) {
    // Alex2772 (13 Dec 2026): the pyramid's diaryDir used to be the literal "data/diary" in App while the page
    // stages take diary().directory(). AppBase builds the diary at <workingDir>/diary with workingDir "data"
    // (App::App), so the two spellings are one and the same path - the directory comes from the diary now, to
    // keep the single source of the path and to let the tests run the night against a scratch diary.
    // Alex2772 (14 Dec 2026): the session used to be a `const Session&` parameter. A coroutine parameter that is
    // a reference dangles the way a reference member of a lambda does: the eager start copies nothing, and the
    // caller's temporary (the tests passed `maintenance_log::Session { ... }` inline) dies before the first
    // resume. Every post-suspension read of it - `.session = session` into BuildOptions, into RefreshOptions,
    // the maintenance.error catch - then answers from dead stack bytes: GCC's frame layout happened to keep the
    // temporary intact (all 664 tests passed), CI's Clang 22 read garbage that turned into std::bad_alloc, and
    // the local Clang 22 crashed on the same copy. The session is owned by this frame now.
    const auto diaryDir = diary.directory();
    try {
        co_await page_lifecycle::runPass(
          page_lifecycle::PassOptions { .diaryDir = diaryDir, .openAI = openAI, .session = session }, diary);
    } catch (const AException& e) {
        maintenance_log::log(session, "maintenance.error", { .stage = "pages.pass", .what = e.getMessage() });
    }

    auto options = pyramid::BuildOptions {
      .diaryDir = diaryDir,
      .openAI = openAI,
      .abortAfter = 3,
      .session = session,
    };
    try {
        const auto result = co_await pyramid::buildIncremental(std::move(options), diary);
        // Alex2772 (13 Dec 2026): the pyramid wrote digest notes overnight: their links are part of the
        // all-notes link index the search ranks by, and the index built before the sleep answers for the
        // pyramid as it was then. The page refresh below drops the index again through every page write.
        diary.invalidateLinkIndex();
        // Alex2772 (13 Dec 2026): the refresh runs after the pyramid, over the digests this night wrote; a
        // refresh that fails does not fail the sleep.
        try {
            co_await page_lifecycle::refreshPages(
              page_lifecycle::RefreshOptions { .diaryDir = diaryDir,
                                               .apply = true,
                                               .all = true,
                                               .session = session },
              diary);
        } catch (const AException& e) {
            maintenance_log::log(session, "maintenance.error",
                                 { .stage = "pages.refresh", .what = e.getMessage() });
        }
        co_return Outcome {
          .journalOutcome = result.abortedAfterFailures > 0 ? AString("aborted")
                            : result.pendingUpdates > 0 ? AString("pending") : AString("done"),
        };
    } catch (const AException& e) {
        co_return Outcome { .journalOutcome = "failed", .error = e.getMessage() };
    }
}

}   // namespace sleep_consolidation
