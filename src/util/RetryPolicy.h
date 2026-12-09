#pragma once
#include "config.h"
#include <algorithm>
#include <cmath>

namespace util {
class RetryPolicy {
public:
    explicit RetryPolicy(const Config& cfg)
      : attempts(std::max(size_t(1), cfg.llmRetryMaxAttempts))
      , delay(std::max(std::chrono::seconds::zero(), std::min(cfg.llmRetryInitialDelay, cfg.llmRetryMaxDelay)))
      , maxDelay(std::max(std::chrono::seconds::zero(), cfg.llmRetryMaxDelay))
      , multiplier(std::isfinite(cfg.llmRetryMultiplier) ? std::max(1.f, cfg.llmRetryMultiplier) : 1.f) {}

    const size_t attempts;
    std::chrono::seconds delay;

    void advance() {
        const auto next = static_cast<long double>(delay.count()) * multiplier;
        delay =
            next >= static_cast<long double>(maxDelay.count()) ? maxDelay : std::chrono::seconds(static_cast<std::chrono::seconds::rep>(next));
    }

    static bool retryStatus(int status) { return status == 429 || (status >= 500 && status < 600); }

private:
    std::chrono::seconds maxDelay;
    float multiplier;
};
}   // namespace util
