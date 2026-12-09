#pragma once

#include "ConfigEnvironment.h"
#include "AUI/Thread/AEventLoop.h"
#include <gtest/gtest.h>
#include <atomic>
#include <thread>

namespace live_tests {

inline const util::Environment& environment() {
    static const auto value = util::Environment::load();
    return value;
}

inline bool enabled(std::string_view name) { return environment().enabled(name); }

/** Defaults are restored even if SetUp fails. Never read private TOML files or enable request logging. */
class Configured : public testing::Test {
protected:
    Config previous;
    void configure() {
        auto& cfg = const_cast<Config&>(config());
        previous = cfg;
        mConfigured = true;
        applyEnvironment(cfg, environment());
        cfg.fileLogsEnabled = false;
        cfg.proxyLogsEnabled = false;
        cfg.tuiShowReasoning = false;
        cfg.llmRetryMaxAttempts = 1;
        cfg.requestTimeoutSecs = std::chrono::seconds(20);
    }
    void TearDown() override {
        if (mConfigured) const_cast<Config&>(config()) = previous;
    }
    void requireEndpoint(std::string_view prefix) {
        const auto url = environment().get(std::string(prefix) + "_URL");
        const auto model = environment().get(std::string(prefix) + "_MODEL");
        ASSERT_TRUE(url && !url->empty()) << "Enabled live tests require an explicit " << prefix << "_URL";
        ASSERT_TRUE(model && !model->empty()) << "Enabled live tests require an explicit " << prefix << "_MODEL";
    }
    void requireTelegramCredentials() {
        ASSERT_TRUE(config().telegramApiId > 0 && !config().telegramApiHash.empty())
            << "Enabled Telegram tests require KUNI_TELEGRAM_API_ID and KUNI_TELEGRAM_API_HASH";
    }
private:
    bool mConfigured = false;
};

class OpenAI : public Configured {
protected:
    void SetUp() override {
        if (!enabled("KUNI_TEST_OPENAI")) GTEST_SKIP() << "Opt in with KUNI_TEST_OPENAI=1 and an explicit endpoint/model";
        configure();
        requireEndpoint("KUNI_LLM");
    }
};

class StableDiffusion : public Configured {
protected:
    void SetUp() override {
        if (!enabled("KUNI_TEST_SD")) GTEST_SKIP() << "Opt in with KUNI_TEST_SD=1 and KUNI_SD_URL";
        configure();
        const auto url = environment().get("KUNI_SD_URL");
        ASSERT_TRUE(url && !url->empty()) << "Enabled SD tests require KUNI_SD_URL";
    }
};

class ImageGeneratorLive : public StableDiffusion {
protected:
    void SetUp() override {
        if (!enabled("KUNI_TEST_OPENAI")) GTEST_SKIP() << "Image generation requires KUNI_TEST_OPENAI=1 and KUNI_TEST_SD=1";
        StableDiffusion::SetUp();
        if (!testing::Test::IsSkipped() && !testing::Test::HasFatalFailure()) requireEndpoint("KUNI_VISION");
    }
};

class Web : public Configured {
protected:
    void SetUp() override {
        if (!enabled("KUNI_TEST_WEB")) GTEST_SKIP() << "Opt in with KUNI_TEST_WEB=1 and KUNI_WEB_KEY";
        configure();
        ASSERT_FALSE(config().webSearchOllamaKey.empty()) << "Enabled web tests require KUNI_WEB_KEY";
    }
};

class TelegramIntegration : public Configured {
protected:
    void SetUp() override {
        if (!enabled("KUNI_TEST_TELEGRAM"))
            GTEST_SKIP() << "Opt in with KUNI_TEST_TELEGRAM=1 and explicit Telegram credentials";
        configure();
        requireTelegramCredentials();
        ASSERT_TRUE(config().telegramEnabled) << "Telegram live tests require telegram.enabled=true";
    }
};

/** Bound every live TDLib operation while continuing to pump its owner event loop. */
template<typename T>
T await(const AFuture<T>& future, std::chrono::seconds timeout = std::chrono::seconds(30)) {
    AEventLoop loop;
    IEventLoop::Handle handle(&loop);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::atomic_bool finished = false;
    std::thread wakeup([&] {
        std::this_thread::sleep_until(deadline);
        if (!finished.load(std::memory_order_acquire)) loop.notifyProcessMessages();
    });
    while (!future.hasResult()) {
        loop.iteration();
        if (std::chrono::steady_clock::now() >= deadline) {
            finished.store(true, std::memory_order_release);
            wakeup.join();
            future.cancel();
            throw AException("Live operation exceeded its time limit (request details redacted)");
        }
    }
    finished.store(true, std::memory_order_release);
    loop.notifyProcessMessages();
    wakeup.join();
    return *future;
}
} // namespace live_tests
