#include "util/Environment.h"

#include <gtest/gtest.h>
#include <sstream>

namespace {
util::Environment from(std::string_view text) {
    std::istringstream stream { std::string(text) };
    return util::Environment(util::Environment::parse(stream), [](auto) { return std::nullopt; });
}
}

TEST(Environment, ParsesCrLfQuotesCommentsAndEmptyValues) {
    const auto env = from("# comment\r\nexport KUNI_KEY = 'a # b' # ok\r\nKUNI_URL=https://example.test/#anchor\n"
                          "KUNI_EMPTY=\nKUNI_TEXT=hello world # ignored\nKUNI_DOUBLE=\"literal $() ${HOME} `cmd`\"\n");
    EXPECT_EQ(env.get("KUNI_KEY"), "a # b");
    EXPECT_EQ(env.get("KUNI_URL"), "https://example.test/#anchor");
    EXPECT_EQ(env.get("KUNI_EMPTY"), "");
    EXPECT_EQ(env.get("KUNI_TEXT"), "hello world");
    EXPECT_EQ(env.get("KUNI_DOUBLE"), "literal $() ${HOME} `cmd`");
    EXPECT_FALSE(env.get("KUNI_MISSING"));
}

TEST(Environment, ProcessValuesOverrideFileEvenWhenEmpty) {
    util::Environment env({ { "KUNI_KEY", "file" } }, [](auto key) -> std::optional<std::string> {
        if (key == "KUNI_KEY") return "";
        return std::nullopt;
    });
    EXPECT_EQ(env.get("KUNI_KEY"), "");
}

TEST(Environment, RejectsAmbiguousOrNonKuniEntriesWithoutDisclosingValues) {
    for (const auto* text : { "TOKEN=private-secret", "KUNI_KEY='private-secret", "KUNI_KEY=\"private-secret\" extra",
                             "KUNI_KEY=private-secret\nKUNI_KEY=another", "KUNI_ =private-secret" }) {
        try {
            (void)from(text);
            FAIL() << "Malformed environment accepted";
        } catch (const std::runtime_error& error) {
            EXPECT_EQ(std::string(error.what()).find("private-secret"), std::string::npos);
            EXPECT_NE(std::string(error.what()).find("line"), std::string::npos);
        }
    }
    EXPECT_THROW(from(std::string("KUNI_KEY=x\0y", 12)), std::runtime_error);
    EXPECT_THROW(from("KUNI_KEY=" + std::string(65537, 'x')), std::runtime_error);
}

TEST(Environment, FlagsAndIntegersAreExplicitAndRangeChecked) {
    EXPECT_TRUE(from("KUNI_GATE=1").enabled("KUNI_GATE"));
    EXPECT_TRUE(from("KUNI_GATE=true").enabled("KUNI_GATE"));
    EXPECT_FALSE(from("KUNI_GATE=0").enabled("KUNI_GATE"));
    EXPECT_FALSE(from("").enabled("KUNI_GATE"));
    EXPECT_THROW((void)from("KUNI_GATE=yes").enabled("KUNI_GATE"), std::runtime_error);
    EXPECT_EQ(from("KUNI_ID=123").integer<int>("KUNI_ID"), 123);
    EXPECT_FALSE(from("").integer<int>("KUNI_ID"));
    for (const auto* text : { "KUNI_ID=", "KUNI_ID=-1", "KUNI_ID=12x", "KUNI_ID=18446744073709551616" })
        EXPECT_THROW((void)from(text).integer<unsigned>("KUNI_ID"), std::runtime_error);
}
