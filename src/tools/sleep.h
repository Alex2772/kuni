#pragma once

#include <SleepConsolidation.h>

#include <OpenAITools.h>

#include <functional>

namespace tools {

/**
 * @brief The `sleep` tool: takes the account offline, draws the night's length (120-360 minutes) and runs the
 *       consolidator next to the sleep (see sleep_consolidation::sleep).
 * @details
 * Offered only where a tool call cannot put a live Telegram account to sleep: in App::updateTools (the
 * character's own tool set, where onOffline() closes the opened chat and goes offline) and in the proxy-only
 * branch (no account on the line, a no-op onOffline). With Telegram on, the proxy's tool set stays without it -
 * any proxy client or a prompt injection through one must not be able to send the account to sleep for hours.
 *
 * `sleeper` defaults to the production sleep_consolidation::asyncSleeper; tests pass a fake, the way
 * SleepConsolidationUnitTest does.
 */
OpenAITools::Tool sleep(std::function<void()> onOffline, sleep_consolidation::Consolidator consolidator,
                        sleep_consolidation::Sleeper sleeper = &sleep_consolidation::asyncSleeper);

}
