#include "ConfigEnvironment.h"
#include <gtest/gtest.h>

TEST(ConfigEnvironment, OverlayDoesNotChangeOriginalOrUnrelatedSettings) {
    const Config original;
    auto cfg = original;
    const util::Environment env({ { "KUNI_LLM_KEY", "private-fixture" }, { "KUNI_LLM_MODEL", "fixture" },
                                 { "KUNI_TELEGRAM_API_ID", "100" }, { "KUNI_TELEGRAM_API_HASH", "private-hash" },
                                 { "KUNI_TELEGRAM_INTERACTIVE_AUTH", "false" } }, [](auto) { return std::nullopt; });
    applyEnvironment(cfg, env);
    EXPECT_EQ(cfg.llm.endpoint.bearerKey, "private-fixture");
    EXPECT_EQ(cfg.llm.model, "fixture");
    EXPECT_TRUE(original.llm.endpoint.bearerKey.empty());
    EXPECT_EQ(cfg.embedding.model, original.embedding.model);
    EXPECT_EQ(cfg.telegramApiId, 100);
    EXPECT_FALSE(cfg.telegramInteractiveAuth);
    EXPECT_NO_THROW(validateConfig(cfg));
}

TEST(ConfigEnvironment, InvalidConfigurationCannotReachNetworkClients) {
    Config cfg;
    cfg.telegramEnabled = false;
    EXPECT_NO_THROW(validateConfig(cfg));
    cfg.proxyPort = 0;
    EXPECT_THROW(validateConfig(cfg), AException);
    cfg = Config {};
    cfg.tuiMode = "unknown";
    EXPECT_THROW(validateConfig(cfg, false), AException);
    cfg = Config {};
    cfg.telegramApiId = int64_t(1) << 32;
    cfg.telegramApiHash = "private-hash";
    EXPECT_THROW(validateConfig(cfg), AException);
    cfg = Config {};
    cfg.llm.endpoint.bearerKey = "private\r\nInjected: header";
    EXPECT_THROW(validateConfig(cfg, false), AException);
    cfg = Config {};
    cfg.llm.endpoint.apiFormat = "guess";
    EXPECT_THROW(validateConfig(cfg, false), AException);
    cfg = Config {};
    cfg.workerCount = 0;
    EXPECT_THROW(validateConfig(cfg, false), AException);
}
