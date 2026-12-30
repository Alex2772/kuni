//
// Tests for the config loader tolerance to unknown keys.
//
// misc.diary_injection_max_length was replaced by the misc.diary_injection_* knobs; a live
// config.toml still carries the old key, and the loader must tolerate it both on startup and on
// hot reload (both go through the same load path).
//

#include <gtest/gtest.h>

#include "config.h"

TEST(ConfigTolerance, UnknownKeysAreIgnored) {
    auto cfg = configLoadFromString(R"(
[general]
telegram_enabled = false

[misc]
diary_injection_max_length = 999
totally_unknown_key = 1
diary_injection_max_entries = 2
)");

    // the new knobs are read as usual
    EXPECT_EQ(cfg.diaryInjectionMaxEntries, 2u);
    EXPECT_EQ(cfg.diaryInjectionCooldown, 20u);
    EXPECT_EQ(cfg.diaryInjectionMaxChars, 500u);
    EXPECT_FLOAT_EQ(cfg.diaryInjectionMinRelatedness, 0.7f);

    // the removed key maps to nothing: the new knobs keep their defaults
    EXPECT_NE(cfg.diaryInjectionMaxChars, 999u);
}

TEST(ConfigTolerance, MissingKeysFallBackToDefaults) {
    auto cfg = configLoadFromString("");
    EXPECT_EQ(cfg.diaryInjectionMaxEntries, 0u);
    EXPECT_EQ(cfg.diaryInjectionCooldown, 20u);
    EXPECT_EQ(cfg.diaryInjectionMaxChars, 500u);
    EXPECT_FLOAT_EQ(cfg.diaryInjectionMinRelatedness, 0.7f);
    // code-added links wrap titles only unless the config says otherwise
    EXPECT_FALSE(cfg.linkifyPageAliases);
}

// The defaults the owner pinned on 22 Dec 2026 ("Да, включай верхние четыре"): the page triggers and the
// two search/repeat rules are on out of the box; the entry cards and the reasoning probe stay off (the
// entry cards cut her own digging; the reasoning probe lost 58 : 40 pairwise). The semantic page trigger
// of 23 Dec also defaults on. A flipped default here must be a deliberate decision.
TEST(ConfigTolerance, MeasuredSwitchesAreOnByDefault) {
    auto cfg = configLoadFromString("");
    EXPECT_TRUE(cfg.diaryInjectionNames);
    EXPECT_TRUE(cfg.diaryInjectionShortAliases);
    EXPECT_TRUE(cfg.diaryInjectionSemanticPages);
    EXPECT_TRUE(cfg.searchInflection);
    EXPECT_TRUE(cfg.toolsDedup);
}

TEST(ConfigTolerance, OffByDecisionSwitchesStayOffByDefault) {
    auto cfg = configLoadFromString("");
    // the entry cards cut her own digging (the owner's decision)
    EXPECT_EQ(cfg.diaryInjectionMaxEntries, 0u);
    // the reasoning probe lost 58 : 40 pairwise against no injection
    EXPECT_FALSE(cfg.diaryInjectionReasoning);
    EXPECT_FALSE(cfg.grepTruncationHint);
    EXPECT_EQ(cfg.grepColinesCap, 0);
    EXPECT_FALSE(cfg.linkifyPageAliases);
}

TEST(ConfigTolerance, LinkifyPageAliasesIsRead) {
    auto cfg = configLoadFromString("[misc]\nlinkify_page_aliases = true\n");
    EXPECT_TRUE(cfg.linkifyPageAliases);
}
