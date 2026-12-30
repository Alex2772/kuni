#include <PageEvidence.h>

#include <gtest/gtest.h>

namespace {

page_view::Source note(AString name, AString text, int level = 0) {
    return { .note = std::move(name), .level = level, .text = std::move(text) };
}

}   // namespace

TEST(PageEvidenceUnit, AmbiguousAliasesAndTitlesNeedAnExplicitCanonicalLink) {
    const Pages::Page subject {
        .title = "Лиса",
        .aliases = { "Друг", "@FoxRunner" },
        .properties = { { .key = "id", .value = "203476891" } },
        .fileName = "Лиса",
    };
    const AVector<Pages::Page> pages {
        subject,
        Pages::Page { .title = "Белка", .aliases = { "Лиса", "Друг" }, .fileName = "Белка" },
    };
    const page_view::Digests sources {
        .entries = {
            note("raw-1", "Лиса рисует акварелью. Друг принёс рисунок."),
            note("raw-2", "[[Лиса|Друг]] выложила рисунок."),
            note("raw-3", "Сегодня @FoxRunner принесла кисти.\n@FoxRunner2 сделал другое."),
            note("raw-4", "203476891 закрыл выставку. [[Белка|Лиса]] пошла домой."),
        },
    };

    const auto selected = page_evidence::select(subject, pages, sources);

    ASSERT_EQ(selected.size(), 2);
    EXPECT_EQ(selected[0].text, "[[Лиса|Друг]] выложила рисунок.");
    EXPECT_EQ(selected[1].text, "Сегодня @FoxRunner принесла кисти.");
}

TEST(PageEvidenceUnit, TopicsUseExactLinkTargetsAndVerbatimInformativeHeadings) {
    const Pages::Page subject {
        .title = "Клуб Лисы",
        .aliases = { "Лисий клуб" },
        .fileName = "Клуб Лисы (архив)",
    };
    const page_view::Digests sources {
        .digests = {
            note("digest-one",
                 "## Sources\n- [[Клуб Лисы]] — служебная ссылка.\n"
                 "### Навигация\nКлуб Лисы — ещё одна служебная ссылка.\n"
                 "## Клуб Лисы открыл сезон выставок\n"
                 "- [[Другая страница|Клуб Лисы]] отдала каталог.\n"
                 "- [[Клуб Лисы (архив)#История|Архив]] хранит раннюю афишу.\n"
                 "- [[Лисий клуб|Клуб]] — не каноническая ссылка.\n"
                 "- [[Клуб Лисы (архив)#История|Архив]]\n"
                 "```\nКлуб Лисы в фрагменте кода.\n```\n"
                 "Лисий клуб сделал новую афишу.",
                 1),
        },
        .entries = {
            note("raw", "---\nalias: Клуб Лисы — это текст метаданных.\n---\n"
                        "АнтиКлуб Лисы открыл другую выставку.\n"
                        "[[elsewhere/Клуб Лисы (архив)|Архив]] относится к другому месту."),
        },
    };

    const page_evidence::Index index(sources);
    const auto selected = index.select(subject, { subject });

    ASSERT_EQ(selected.size(), 3);
    EXPECT_EQ(selected[0].text, "[[Клуб Лисы (архив)#История|Архив]] хранит раннюю афишу.");
    EXPECT_EQ(selected[1].text, "Клуб Лисы открыл сезон выставок");
    EXPECT_EQ(selected[2].text, "Лисий клуб сделал новую афишу.");
    for (const auto& passage : selected) {
        EXPECT_EQ(passage.note, "digest-one");
        EXPECT_EQ(passage.level, 1);
    }
}

TEST(PageEvidenceUnit, PageReferencesGuideEvidenceAndLeaveRoomForRecentRecords) {
    const Pages::Page subject { .title = "Лиса", .note = "Лиса рисует афиши." };
    const AString rawText = "Лиса открыла мастерскую. В ней будут учить трафаретной печати.";
    page_view::Digests sources {
        .digests = {
            {
                .note = "digest-L2-0100 Выставки",
                .level = 2,
                .text = "Лиса организует выставки.",
                .links = { "digest-L1-1234", "unused" },
            },
            {
                .note = "digest-L1-1234 Открытие",
                .level = 1,
                .text = "Лиса выбрала помещение.",
                .links = { "raw-cited" },
            },
        },
        .entries = {
            note("raw-cited", rawText),
            note("unused", "Белка открыла мастерскую."),
        },
    };
    for (int i = 0; i < 50; ++i) {
        sources.entries << note("raw-recent-" + AString::number(i), "Лиса получила письмо " + AString::number(i) + ".");
    }

    const auto selected = page_evidence::select(
        subject, { subject }, sources, "## See also\n- [[digests/digest-L2-0100 Выставки.md#Выставки|Источник]]");

    ASSERT_EQ(selected.size(), 13);
    EXPECT_EQ(selected[0].note, "raw-cited");
    EXPECT_EQ(selected[0].text, rawText);
    EXPECT_EQ(selected[1].note, "raw-recent-49");
    EXPECT_TRUE(std::ranges::any_of(selected, [](const auto& passage) { return passage.level == 2; }));
    EXPECT_TRUE(std::ranges::any_of(selected, [](const auto& passage) { return passage.level == 1; }));
}

TEST(PageEvidenceUnit, LongLinesKeepConsecutiveSentencesWhenTheyFitTogether) {
    const Pages::Page subject { .title = "Лиса" };
    const AString episode = "Лиса открыла мастерскую. В ней будут учить трафаретной печати.";
    const page_view::Digests sources {
        .entries = {
            note("raw", AString(400, 'x') + ". " + episode),
        },
    };

    const auto selected = page_evidence::select(subject, { subject }, sources);

    ASSERT_EQ(selected.size(), 1);
    EXPECT_EQ(selected[0].text, episode);
}

TEST(PageEvidenceUnit, BudgetSamplesSourcesAcrossLevelsAndKeepsExactShortPassages) {
    const Pages::Page subject { .title = "Лиса" };
    const AString longPassage = AString("Лиса ") + AString(400, 'x');
    page_view::Digests sources {
        .digests = {
            note("L1", "Лиса вырезала новую фигурку.", 1),
            note("L2", "Лиса привезла фигуры на выставку.", 2),
            note("L3", "Лиса распродала несколько фигур.", 3),
            note("L4", "Лиса продолжает делать фигурки.", 4),
        },
        .entries = {
            note("raw-over-budget", longPassage + ". Лиса оставила билет."),
            note("raw-duplicates", "Лиса оставила билет.\nЛиса оставила билет."),
        },
    };
    for (int i = 0; i < 50; ++i) {
        sources.entries << note("raw-" + AString::number(i), "Лиса разложила билеты ряда " + AString::number(i) + ".");
    }
    const auto selected = page_evidence::select(subject, { subject }, sources);

    ASSERT_EQ(selected.size(), 36);
    ASet<AString> notes;
    ASet<AString> passages;
    for (const auto& passage : selected) {
        EXPECT_TRUE(notes.insert(passage.note).second);
        EXPECT_TRUE(passages.insert(passage.text).second);
        EXPECT_LE(page_tools::lengthInCodepoints(passage.text), 370);
    }
    EXPECT_TRUE(passages.contains("Лиса оставила билет."));
    EXPECT_FALSE(notes.contains("raw-duplicates"));
    EXPECT_FALSE(passages.contains(longPassage));
    for (const auto& source : sources.digests) {
        EXPECT_TRUE(notes.contains(source.note));
    }
}
