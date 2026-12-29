//
// Tests for the page view builder (PageView): a page is a list of verbatim units of the top digest
// layers that name the subject, level by level (4, 3, 2), within a codepoint budget, each unit linked
// to the digest it came from; `## See also` lists the level below, or the entries; the pages named in
// the body follow; the counts line closes the body. Offline, no model, fictional cast only.
//

#include <PageView.h>

#include <range/v3/view/take.hpp>

#include <gtest/gtest.h>

namespace {

page_view::Subject subject(const AString& title, const AStringVector& aliases = {}) {
    return { .title = title, .aliases = aliases };
}

page_view::Source digest(int level, const AString& note, const AString& text) {
    return { .note = note, .level = level, .text = text };
}

page_view::Source entry(const AString& note, const AString& text) { return { .note = note, .level = 0, .text = text }; }

}   // namespace

TEST(PageViewUnit, UnitsAreTakenTopLevelFirst) {
    // the same subject named at three levels: the body is L4's unit, then L3's, then L2's
    page_view::Digests digests;
    digests.digests << digest(2, "digest-L2-0001 Низ", "- Лиса снова убежала с балкона");
    digests.digests << digest(3, "digest-L3-0001 Середина", "- Лиса рисует акварелью");
    digests.digests << digest(4, "digest-L4-0001 Верх", "- Лиса — соседка сверху");

    const auto body = page_view::build(subject("Лиса"), {}, digests);

    auto l4 = body.find("[[digest-L4-0001 Верх]]");
    auto l3 = body.find("[[digest-L3-0001 Середина]]");
    auto l2 = body.find("[[digest-L2-0001 Низ]]");
    ASSERT_NE(l4, AString::NPOS);
    ASSERT_NE(l3, AString::NPOS);
    ASSERT_NE(l2, AString::NPOS);
    EXPECT_LT(l4, l3);
    EXPECT_LT(l3, l2);
    EXPECT_TRUE(body.startsWith("- Лиса — соседка сверху ([[digest-L4-0001 Верх]])"));
}

TEST(PageViewUnit, BudgetCutsBetweenUnits) {
    // the L4 unit alone nearly fills the cap: the level loop stops there, the L3 unit is dropped whole
    AString long_unit = "- Лиса гуляет; ";
    for (int i = 0; i < 68; ++i) {
        long_unit += "Лиса смотрела на пруд и на прохожих, и Лиса ждала вечера; ";
    }   // ~3985 codepoints with the link: fits the budget, and leaves no room for the next unit
    page_view::Digests digests;
    digests.digests << digest(4, "digest-L4-0001 Верх", long_unit);
    digests.digests << digest(3, "digest-L3-0001 Середина", "- Лиса рисует акварелью и любит кошек");

    const auto body = page_view::build(subject("Лиса"), {}, digests);

    // the budget governs the units part, not the whole returned page (See also rides on top)
    const auto units_part = AString(AStringView(body).split("\n## See also").first());
    const auto body_cp = page_tools::lengthInCodepoints(units_part);
    EXPECT_LE(body_cp, page_view::PAGE_VIEW_BODY_CODEPOINTS);   // within the budget
    EXPECT_GE(body_cp, std::size_t { 3'900 });                  // and nearly full
    EXPECT_NE(body.find("([[digest-L4-0001 Верх]])"), AString::NPOS);
    // the L3 unit is out of the body; its note may still stand in `## See also`, without the parens
    EXPECT_EQ(body.find("([[digest-L3-0001 Середина]])"), AString::NPOS);
    EXPECT_EQ(body.find("Лиса рисует акварелью"), AString::NPOS);
}

TEST(PageViewUnit, UnitsLinkTheirDigestByNoteName) {
    page_view::Digests digests;
    digests.digests << digest(4, "digest-L4-0002 Верх за декабрь", "- Лиса — соседка сверху");

    const auto body = page_view::build(subject("Лиса"), {}, digests);

    EXPECT_TRUE(body.contains("- Лиса — соседка сверху ([[digest-L4-0002 Верх за декабрь]])"));
}

TEST(PageViewUnit, ProseDigestIsSplitIntoSentences) {
    page_view::Digests digests;
    digests.digests << digest(
        4,
        "digest-L4-0003 Верх",
        "Лиса — соседка сверху. Лиса рисует акварелью. "
        "Лиса любит кошек.");

    const auto body = page_view::build(subject("Лиса"), {}, digests);

    EXPECT_NE(body.find("- Лиса — соседка сверху."), AString::NPOS);
    EXPECT_NE(body.find("- Лиса рисует акварелью."), AString::NPOS);
    EXPECT_NE(body.find("- Лиса любит кошек."), AString::NPOS);
    EXPECT_EQ(body.find("Лиса любит кошек. Лиса"), AString::NPOS);   // split, not one blob
}

// The text after the last sentence-ending punctuation is a unit of its own. The line is longer than the
// small-string limit on purpose: a view into the temporary AString the sentence was trimmed from would surface
// as foreign bytes instead of the words.
TEST(PageViewUnit, ProseTailWithoutFinalDotIsAUnitOfItsOwn) {
    page_view::Digests digests;
    digests.digests << digest(
        4,
        "digest-L4-0003 Верх",
        "Лиса рисует акварелью. Лиса по вечерам смотрит на город из окна");

    const auto body = page_view::build(subject("Лиса"), {}, digests);

    EXPECT_NE(body.find("- Лиса по вечерам смотрит на город из окна"), AString::NPOS) << "body = " << body;
}

TEST(PageViewUnit, AliasNamesTheSubject) {
    // the unit names only the alias FoxRunner: it belongs to the subject all the same
    page_view::Digests digests;
    digests.digests << digest(4, "digest-L4-0004 Верх", "- FoxRunner прислала фото полки");

    const auto body = page_view::build(subject("Лиса", { "FoxRunner" }), {}, digests);

    EXPECT_NE(body.find("- FoxRunner прислала фото полки"), AString::NPOS);
}

TEST(PageViewUnit, ForeignUnitsAreLeftOut) {
    // a unit naming Белка (a different page's subject) never enters Лиса's page
    page_view::Digests digests;
    digests.digests << digest(4, "digest-L4-0005 Верх", "- Лиса — соседка сверху");
    digests.digests << digest(4, "digest-L4-0006 Чужое", "- Белка воровала корм с балкона");

    const auto body = page_view::build(subject("Лиса"), {}, digests);

    EXPECT_NE(body.find("Лиса — соседка сверху"), AString::NPOS);
    EXPECT_EQ(body.find("Белка"), AString::NPOS);
}

TEST(PageViewUnit, SeeAlsoListsTheLevelBelow) {
    // the body stops at L4 (the budget): the see-also level is L3, the most mentions first
    AString long_unit = "- Лиса гуляет; ";
    for (int i = 0; i < 68; ++i) {
        long_unit += "Лиса смотрела на пруд и на прохожих, и Лиса ждала вечера; ";
    }   // ~3961 codepoints with the link: fits the budget, and leaves no room for the next unit
    page_view::Digests digests;
    digests.digests << digest(4, "digest-L4-0010 Верх", long_unit);
    digests.digests << digest(3, "digest-L3-0010 Середина одна", "- Лиса рисует. Лиса рисует.");
    digests.digests << digest(3, "digest-L3-0011 Середина две", "- Лиса гуляет");
    digests.digests << digest(3, "digest-L3-0012 Середина три", "- Лиса спит. Лиса ест. Лиса играет.");

    const auto body = page_view::build(subject("Лиса"), {}, digests);

    auto i_one = body.find("[[digest-L3-0010 Середина одна]]");
    auto i_two = body.find("[[digest-L3-0011 Середина две]]");
    auto i_three = body.find("[[digest-L3-0012 Середина три]]");
    ASSERT_NE(i_one, AString::NPOS);
    ASSERT_NE(i_two, AString::NPOS);
    ASSERT_NE(i_three, AString::NPOS);
    EXPECT_LT(i_three, i_one);   // three mentions first
    EXPECT_LT(i_one, i_two);
    EXPECT_TRUE(body.contains("## See also"));
    EXPECT_TRUE(body.contains("L4 1, L3 3"));   // the counts line: digests naming the subject per level
}

TEST(PageViewUnit, EntriesWhenNoDigestNamesTheSubject) {
    // Nothing in the digests names Лиса: an original entry supplies the introduction.
    page_view::Digests digests;
    digests.digests << digest(4, "digest-L4-0020 Верх", "- Белка воровала корм");
    digests.entries << entry("2026-12-11 09-00-00 Лиса у окна", "Лиса сидела у окна весь день");
    digests.entries << entry("2026-12-11 10-00-00 Лиса у ветеринара", "Лиса была у ветеринара");

    const auto body = page_view::build(subject("Лиса"), {}, digests);

    EXPECT_TRUE(body.startsWith("Лиса сидела у окна весь день"));
    EXPECT_NE(body.find("[[2026-12-11 09-00-00 Лиса у окна]]"), AString::NPOS);
    EXPECT_NE(body.find("[[2026-12-11 10-00-00 Лиса у ветеринара]]"), AString::NPOS);
    EXPECT_TRUE(body.contains("записей: 2"));
}

TEST(PageViewUnit, UsesLowerDigestTextAndSkipsReferenceOnlyUnits) {
    page_view::Digests sources;
    sources.digests << digest(4, "digest-L4-0020 Ссылки", "- [[Лиса]]");
    EXPECT_TRUE(page_view::build(subject("Лиса"), {}, sources).empty());

    sources.digests << digest(1, "digest-L1-0001 Мастерская", "- [[Лиса]] ремонтирует телескопы в мастерской.");
    const auto body = page_view::build(subject("Лиса"), {}, sources);
    EXPECT_TRUE(body.startsWith("[[Лиса]] ремонтирует телескопы в мастерской. ([[digest-L1-0001 Мастерская]])"));
}

TEST(PageViewUnit, SeeAlsoIsCappedAtFifteen) {
    // the body stops at L4 (the budget): the see-also level is L3 with twenty digests naming the
    // subject - at most fifteen are listed
    AString long_unit = "- Лиса гуляет; ";
    for (int i = 0; i < 68; ++i) {
        long_unit += "Лиса смотрела на пруд и на прохожих, и Лиса ждала вечера; ";
    }
    page_view::Digests digests;
    digests.digests << digest(4, "digest-L4-0030 Верх", long_unit);
    for (int i = 0; i < 20; ++i) {
        digests.digests << digest(
            3, AString("digest-L3-1%02d Низ %d").format(i, i), AString("- Лиса %d раз сама по себе").format(i));
    }

    const auto body = page_view::build(subject("Лиса"), {}, digests);

    const auto n = AStringView(body).split("[[digest-L3-").size() - 1;
    EXPECT_EQ(n, page_view::PAGE_VIEW_SEE_ALSO_DIGESTS_MAX);
}

TEST(PageViewUnit, UnitsAreCopiedVerbatimWithTheirLinks) {
    // digests are already linkified: a unit carries its [[links]] as stored, byte for byte - the builder
    // adds no links inside a unit, only its own trailing ([[digest note]]). A link to a thing that has no
    // note of its own (a project, a bare nickname) stays as it is; nothing counts or resolves it here.
    page_view::Digests digests;
    digests.digests << digest(
        4, "digest-L4-0050 Верх", "- [[Белка]] воровала корм, пока [[Мефодий]] играл в [[Точка|Точке]]");

    const auto body = page_view::build(subject("Белка"), {}, digests);

    EXPECT_NE(
        body.find("- [[Белка]] воровала корм, пока [[Мефодий]] играл в [[Точка|Точке]] "
                  "([[digest-L4-0050 Верх]])"),
        AString::NPOS);
}

TEST(PageViewUnit, PagesNamedInTheBodyAreListedOnce) {
    page_view::Digests digests;
    digests.digests << digest(4, "digest-L4-0040 Верх", "- Лиса — соседка сверху. Белка воровала корм у всех соседей.");
    AVector<Pages::Page> pages = {
        Pages::Page { .title = "Белка", .note = "сестра" },
        Pages::Page { .title = "Лиса", .note = "сама страница" },   // itself: never linked
        Pages::Page { .title = "Незнакомец", .note = "не назван в тексте" },
    };

    const auto body = page_view::build(subject("Лиса"), pages, digests);

    EXPECT_NE(body.find("- [[Белка]]"), AString::NPOS);
    EXPECT_EQ(body.find("- [[Лиса]]"), AString::NPOS);                 // a page does not link itself
    EXPECT_EQ(body.find("- [[Незнакомец]]"), AString::NPOS);           // not named in the body
    EXPECT_EQ(body.find("- [[Белка]]\n- [[Белка]]"), AString::NPOS);   // each once
}
