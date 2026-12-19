//
// Unit tests for the card lifetime helpers of the mandatory diary injection: prependCards() and
// stripCards() are the exact inverse pair that keeps "cards go in front of a message's content" in
// one place. The Worker keeps the exact text it prepended and strips it back out before the next
// injection and before every dump; see WorkerDiaryInjectionTest for the behaviour end to end.
//

#include <gtest/gtest.h>

#include "util/diary_injection.h"

namespace {

// a card as DiaryInjection::build() formats it: the format itself does not matter here, the exact
// text round-trip does
constexpr auto CARD = "<diary_entry id=1700000001 rel=1.00>\nsalad\n"
                      "entry_read(1700000001) opens the full entry; entry_search searches more\n"
                      "</diary_entry>\n";

constexpr auto REMINDER = "\n<system_reminder>Have you called #ask yet this turn?</system_reminder>";

}   // namespace

TEST(DiaryInjectionCards, PrependStripRoundTrip) {
    EXPECT_EQ(DiaryInjection::stripCards(CARD, DiaryInjection::prependCards(CARD, "hello")), "hello");
}

TEST(DiaryInjectionCards, StripIsIdempotent) {
    const auto stripped = DiaryInjection::stripCards(CARD, DiaryInjection::prependCards(CARD, "hello"));
    EXPECT_EQ(DiaryInjection::stripCards(CARD, stripped), stripped);
}

TEST(DiaryInjectionCards, StripIsExactPrefixOnly) {
    // anything in front of the cards (or cards in the middle) is not what we injected: untouched
    const auto lookalike = AString("look: ") + CARD;
    EXPECT_EQ(DiaryInjection::stripCards(CARD, lookalike), lookalike);
    EXPECT_EQ(DiaryInjection::stripCards(CARD, "hello"), "hello");
}

TEST(DiaryInjectionCards, StripPreservesAppendedContent) {
    // the Worker appends <system_reminder> to the same message after the injection
    const auto content = DiaryInjection::prependCards(CARD, "hello") + REMINDER;
    EXPECT_EQ(DiaryInjection::stripCards(CARD, content), AString("hello") + REMINDER);
}

TEST(DiaryInjectionCards, StripOfCardOnlyMessage) {
    // the message is nothing but the cards: stripping leaves it empty
    EXPECT_EQ(DiaryInjection::stripCards(CARD, CARD), "");
}

TEST(DiaryInjectionCards, StripWithoutInjectedCards) {
    // nothing was injected: the message is untouched, whatever it looks like
    const auto pastedCard = AString(CARD) + "hello";
    EXPECT_EQ(DiaryInjection::stripCards("", pastedCard), pastedCard);
    EXPECT_EQ(DiaryInjection::stripCards("", "hello"), "hello");
}
