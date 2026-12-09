#include "util/OpenAIEventDecoder.h"
#include "util/RetryPolicy.h"
#include <gtest/gtest.h>

TEST(OpenAIEventDecoder, EverySplitOfCrLfEventParsesOnce) {
    const std::string event = "event: message\r\ndata: {\"value\": 42}\r\n\r\ndata: [DONE]\r\n\r\n";
    for (size_t split = 0; split <= event.size(); ++split) {
        int count = 0;
        util::OpenAIEventDecoder decoder([&](AJson json) {
            ++count;
            EXPECT_EQ(json["value"].asInt(), 42);
        });
        decoder.feed(std::string_view(event).substr(0, split));
        decoder.feed(std::string_view(event).substr(split));
        decoder.finish();
        EXPECT_EQ(count, 1) << "split=" << split;
    }
}

TEST(OpenAIEventDecoder, MultilineDataAndCommentsAreHandled) {
    int count = 0;
    util::OpenAIEventDecoder decoder([&](AJson json) {
        ++count;
        EXPECT_EQ(json["value"].asInt(), 7);
    });
    decoder.feed(": ping\n\ndata: {\ndata: \"value\": 7}\n\n");
    decoder.finish();
    EXPECT_EQ(count, 1);
}

TEST(OpenAIEventDecoder, RejectsMalformedCompleteJson) {
    util::OpenAIEventDecoder decoder([](AJson) {});
    EXPECT_THROW(decoder.feed("data: {invalid}\n\n"), AException);
}

TEST(RetryPolicy, BackoffSaturatesAtConfiguredMaximum) {
    Config cfg;
    cfg.llmRetryInitialDelay = std::chrono::seconds(2);
    cfg.llmRetryMaxDelay = std::chrono::seconds(5);
    cfg.llmRetryMultiplier = 2;
    util::RetryPolicy retry(cfg);
    EXPECT_EQ(retry.delay.count(), 2);
    retry.advance();
    EXPECT_EQ(retry.delay.count(), 4);
    retry.advance();
    EXPECT_EQ(retry.delay.count(), 5);
    retry.advance();
    EXPECT_EQ(retry.delay.count(), 5);
    EXPECT_TRUE(util::RetryPolicy::retryStatus(429));
    EXPECT_TRUE(util::RetryPolicy::retryStatus(503));
    EXPECT_FALSE(util::RetryPolicy::retryStatus(401));
    EXPECT_FALSE(util::RetryPolicy::retryStatus(200));
}
