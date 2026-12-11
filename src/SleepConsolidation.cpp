//
// SleepConsolidation: the sleep tool's night — the drawn sleep and, next to it, the maintenance work. The sleep is
// never shortened; a consolidator that is still working when the drawn minutes are over extends it, and that is
// journaled. See SleepConsolidation.h.
//

#include "SleepConsolidation.h"

#include <AUI/Logging/ALogger.h>
#include <AUI/Thread/AThread.h>

static constexpr auto LOG_TAG = "Sleep";

namespace sleep_consolidation {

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
    co_return "Success.\n\nYou have been sleeping for {} minutes. Current time: {} UTC"_format(slept.count(),
                                                                                              std::chrono::system_clock::now());
}

}   // namespace sleep_consolidation
