#include "telegram/AuthenticationInput.h"
#include <gtest/gtest.h>

TEST(AuthenticationInput, EnvironmentCredentialIsConsumedOnlyOnce) {
    const util::Environment env({ { "KUNI_TELEGRAM_CODE", "00000" } }, [](auto) { return std::nullopt; });
    AuthenticationInput input;
    const auto first = input.next("KUNI_TELEGRAM_CODE", false, env);
    EXPECT_EQ(first.action, AuthenticationInput::Action::Environment);
    EXPECT_EQ(first.value, "00000");
    const auto again = input.next("KUNI_TELEGRAM_CODE", false, env);
    EXPECT_EQ(again.action, AuthenticationInput::Action::Unavailable);
    EXPECT_TRUE(again.value.empty());
}

TEST(AuthenticationInput, MissingAndRejectedValuesRespectInteractivePolicy) {
    const util::Environment env({ { "KUNI_TELEGRAM_PASSWORD", "secret" } }, [](auto) { return std::nullopt; });
    AuthenticationInput input;
    EXPECT_EQ(input.next("KUNI_TELEGRAM_PHONE", false, env).action, AuthenticationInput::Action::Unavailable);
    EXPECT_EQ(input.next("KUNI_TELEGRAM_CODE", true, env).action, AuthenticationInput::Action::Interactive);
    EXPECT_EQ(input.next("KUNI_TELEGRAM_PASSWORD", true, env).action, AuthenticationInput::Action::Environment);
    EXPECT_EQ(input.next("KUNI_TELEGRAM_PASSWORD", true, env).action, AuthenticationInput::Action::Interactive);
}

TEST(AuthenticationInput, SeparateAuthorizationStepsHaveSeparateBudgets) {
    const util::Environment env({ { "KUNI_TELEGRAM_PHONE", "+10000000000" }, { "KUNI_TELEGRAM_CODE", "12345" } },
                                [](auto) { return std::nullopt; });
    AuthenticationInput input;
    EXPECT_EQ(input.next("KUNI_TELEGRAM_PHONE", false, env).action, AuthenticationInput::Action::Environment);
    EXPECT_EQ(input.next("KUNI_TELEGRAM_CODE", false, env).action, AuthenticationInput::Action::Environment);
    EXPECT_EQ(input.next("KUNI_TELEGRAM_PHONE", false, env).action, AuthenticationInput::Action::Unavailable);
}
