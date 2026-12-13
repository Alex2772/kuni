//
// sleep: puts the account offline, draws the night's length and consolidates the diary next to the sleep. The
// tool exists only where a tool call cannot put a live Telegram account to sleep: the character's own tool set
// and the proxy-only instance (see tools/sleep.h). The consolidator is the caller's - App runs its Telegram
// wiring around it, the proxy-only branch runs sleep_consolidation::consolidateDiary over its own diary.
//

#include "sleep.h"

#include <AUI/Logging/ALogger.h>
#include <AUI/Thread/AThread.h>

#include <random>

extern std::default_random_engine gRandomEngine;

namespace {
constexpr auto LOG_TAG = "sleep";
}

OpenAITools::Tool tools::sleep(std::function<void()> onOffline, sleep_consolidation::Consolidator consolidator,
                               sleep_consolidation::Sleeper sleeper) {
    return {
        .name = "sleep",
        .description = "Use this if you want to sleep. Use after you have wished a good night.",
        .handler = [onOffline = std::move(onOffline), consolidator = std::move(consolidator),
                    sleeper = std::move(sleeper)](OpenAITools::Ctx) -> AFuture<AString> {
            onOffline();
            const auto duration = std::chrono::minutes(std::uniform_int_distribution(120, 360)(gRandomEngine));
            ALogger::info(LOG_TAG) << "Deepsleep: " << "{:%R}"_format(duration);
            co_return co_await sleep_consolidation::sleep(
              sleep_consolidation::SleepParams {
                .duration = duration,
                .sleeper = std::move(sleeper),
              },
              std::move(consolidator));
        },
    };
}
