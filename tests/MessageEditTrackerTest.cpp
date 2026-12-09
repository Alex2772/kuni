#include "telegram/MessageEditTracker.h"
#include <gtest/gtest.h>

TEST(MessageEditTracker, LatestRevisionKeepsOriginalTextAcrossRapidEdits) {
    MessageEditTracker tracker;
    tracker.remember({ 1, 2 }, "original");
    const auto first = tracker.schedule({ 1, 2 });
    const auto second = tracker.schedule({ 1, 2 });
    tracker.remember({ 1, 2 }, "intermediate history read");
    EXPECT_FALSE(tracker.isCurrent({ 1, 2 }, first));
    EXPECT_FALSE(tracker.accept({ 1, 2 }, first, "obsolete").changed);
    const auto result = tracker.accept({ 1, 2 }, second, "final text");
    ASSERT_TRUE(result.changed);
    ASSERT_TRUE(result.previous);
    EXPECT_EQ(*result.previous, "original");
    EXPECT_FALSE(tracker.accept({ 1, 2 }, tracker.schedule({ 1, 2 }), "final text").changed);
}

TEST(MessageEditTracker, BoundsMemoryAndInvalidatesEvictedWork) {
    MessageEditTracker tracker(2);
    const auto revision = tracker.schedule({ 1, 1 });
    tracker.remember({ 1, 2 }, "second");
    tracker.remember({ 2, 2 }, "third");
    EXPECT_EQ(tracker.size(), 2u);
    EXPECT_FALSE(tracker.isCurrent({ 1, 1 }, revision));
    const auto replacement = tracker.schedule({ 1, 1 });
    EXPECT_NE(replacement, revision);
    EXPECT_FALSE(tracker.accept({ 1, 1 }, revision, "obsolete").changed);
}

TEST(MessageEditTracker, UnknownPreviousTextIsExplicitAndChatsAreIndependent) {
    MessageEditTracker tracker;
    tracker.remember({ 1, 2 }, "first chat");
    const auto result = tracker.accept({ 2, 2 }, tracker.schedule({ 2, 2 }), "second chat");
    EXPECT_TRUE(result.changed);
    EXPECT_FALSE(result.previous);
    const auto first = tracker.accept({ 1, 2 }, tracker.schedule({ 1, 2 }), "changed");
    ASSERT_TRUE(first.previous);
    EXPECT_EQ(*first.previous, "first chat");
}
