#include "tools/web_search.h"
#include "tools/web_fetch.h"

#include "../common.h"
#include "config.h"
#include "util/await_synchronously.h"

#include <gtest/gtest.h>

namespace {
class WebToolsTest : public testing::Test {
protected:
    void SetUp() override { mPrevious = config().capabilityWebSearch; }

    void TearDown() override { const_cast<Config&>(config()).capabilityWebSearch = mPrevious; }

    AString call(const OpenAITools::Tool& tool, AJson args) {
        OpenAITools tools {};
        return util::await_synchronously(tool.handler({
          .tools = tools,
          .args = std::move(args),
          .temporaryContext = context,
          .allToolCalls = calls,
        }));
    }

    bool mPrevious = false;
    IOpenAIChat::Session context;
    AVector<IOpenAIChat::Message::ToolCall> calls;
};
}   // namespace

TEST_F(WebToolsTest, DisabledCapabilityBlocksBothTools) {
    const_cast<Config&>(config()).capabilityWebSearch = false;
    EXPECT_EQ(call(tools::webSearch(), AJson::Object { { "query", "weather" } }), "Web search is disabled.");
    EXPECT_EQ(call(tools::webFetch(), AJson::Object { { "url", "https://example.com" } }), "Web search is disabled.");
}

TEST_F(WebToolsTest, EmptyArgumentsAreRejected) {
    const_cast<Config&>(config()).capabilityWebSearch = true;
    EXPECT_EQ(call(tools::webSearch(), AJson::Object { { "query", " " } }), "Provide a non-empty search query.");
    EXPECT_EQ(call(tools::webFetch(), AJson::Object { { "url", " " } }), "Provide a non-empty public URL.");
}
