//
// Tests for the diary_find_pages and diary_read tools.
//

#include "tools/diary_find_pages.h"
#include "tools/diary_read.h"
#include "tools/diary_grep.h"
#include "tools/page_common.h"

#include "OpenAIMock.h"
#include "../common.h"
#include "config.h"
#include "util/await_synchronously.h"

#include <AUI/IO/AFileOutputStream.h>

#include <gmock/gmock.h>
#include <chrono>
#include <valarray>

namespace {

APath makePageToolsDiaryDir(AStringView name) {
    auto dir = APath("test_data") / AString(name);
    if (dir.isDirectoryExists()) {
        dir.removeDirContentsRecursive();
    } else {
        dir.makeDirs();
    }
    return dir;
}

void writeDigest(const APath& diaryDir, AStringView fileStem, AStringView text) {
    auto digestsDir = diaryDir / "digests";
    digestsDir.makeDirs();
    AFileOutputStream(digestsDir / "{}.md"_format(AString(fileStem))) << AString(text);
}

OpenAITools::Ctx ctxFor(OpenAITools& tools, AJson args) {
    return OpenAITools::Ctx {
      .tools = tools,
      .args = std::move(args),
      .temporaryContext = emptySession(),
      .allToolCalls = noToolCalls(),
    };
}

/**
 * @brief Sets misc.tools_dedup for the scope of the object: config() is a process-wide singleton shared by all
 *        suites, so the previous value is restored when the guard dies.
 */
struct ToolsDedupGuard {
    explicit ToolsDedupGuard(bool value) : saved(config().toolsDedup) {
        const_cast<Config&>(config()).toolsDedup = value;
    }
    ~ToolsDedupGuard() { const_cast<Config&>(config()).toolsDedup = saved; }
    bool saved;
};

struct Fixture {
    APath diaryDir = makePageToolsDiaryDir("page_tools_diary");
    _<OpenAIMock> openAI = _new<OpenAIMock>();
    Diary diary { Diary::Init { .diaryDir = diaryDir, .openAI = openAI } };
    OpenAITools tools {};

    void savePage(const Pages::Page& page) { diary.pages().save(page); }

    void saveEntry(AString id, AString body, AVector<std::int64_t> users = {}) {
        diary.save(Diary::EntryEx {
          .id = std::move(id),
          .users = std::move(users),
          .freeformBody = std::move(body),
        });
    }

    AString run(const OpenAITools::Tool& tool, AJson args) {
        return util::await_synchronously(tool.handler(ctxFor(tools, std::move(args))));
    }
};

}   // namespace

TEST(PageToolsTest, RecentEvidenceForNumericPageRequiresValidatedId) {
    Fixture f;
    f.savePage(
        { .title = "Project member", .aliases = { "Member" }, .properties = { { .key = "id", .value = "200" } }, .note = "Project member profile." });
    const auto page = f.diary.pages().byId(200);
    ASSERT_TRUE(page.hasValue());

    const auto now =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const auto legacyId = "{}"_format(now - 3);
    const auto conflictingId = "{}"_format(now - 2);
    const auto validatedId = "{}"_format(now - 1);
    const std::valarray<double> query { 1.0, 0.0, 0.0 };
    f.diary.save(Diary::EntryEx {
      .id = legacyId, .metadata = { .embedding = query }, .freeformBody = "[[Project member]] worked on a design." });
    f.diary.save(Diary::EntryEx {
      .id = conflictingId,
      .metadata = { .embedding = query },
      .users = { 300 },
      .freeformBody = "[[Project member|Member]] worked on a design." });
    f.diary.save(Diary::EntryEx {
      .id = validatedId, .metadata = { .embedding = { 0.8, 0.6, 0.0 } }, .users = { 200 }, .freeformBody = "We worked on a design." });

    const auto recent = util::await_synchronously(page_tools::recentLinkedEntries(f.diary, *page, query));
    ASSERT_EQ(recent.size(), 1u);
    EXPECT_EQ(recent.front().entry->id, validatedId);
}

TEST(DiaryFindPagesTest, ToolMetadata) {
    Fixture f;
    auto tool = tools::diaryFindPages(f.diary);
    EXPECT_EQ(tool.name, "diary_find_pages");
    EXPECT_FALSE(tool.description.empty());
    EXPECT_TRUE(tool.parameters.required.contains("query"));
    EXPECT_TRUE(tool.parameters.properties.contains("query"));
}

TEST(DiaryFindPagesTest, SubstringOverTitlesAndAliasesCaseInsensitive) {
    Fixture f;
    f.savePage({ .title = "Лиса", .aliases = AStringVector { "Пётр Смирнов", "FoxRunner" }, .properties = { Pages::Property { .key = "id", .value = "123456789" } },
                 .note = "Соседка сверху, любит кошек." });
    f.savePage({ .title = "Курсы английского", .note = "Ходить по вторникам после работы." });

    auto tool = tools::diaryFindPages(f.diary);

    // Cyrillic case-insensitive substring over the title
    auto byTitle = f.run(tool, AJson::Object { { "query", "лиса" } });
    EXPECT_TRUE(byTitle.contains("Соседка сверху")) << byTitle;

    // over an alias
    auto byAlias = f.run(tool, AJson::Object { { "query", "смирнов" } });
    EXPECT_TRUE(byAlias.contains("Соседка сверху")) << byAlias;

    // no match
    auto none = f.run(tool, AJson::Object { { "query", "барсик" } });
    EXPECT_TRUE(none.contains("No page found")) << none;
}

TEST(DiaryFindPagesTest, WordsOfTheTitleAndAnAliasInsideAQuestion) {
    Fixture f;
    f.savePage({ .title = "Лиса Хитрюга", .aliases = AStringVector { "LISA-HITRYUGA", "@lisa_hit" }, .properties = { Pages::Property { .key = "id", .value = "200" } },
                 .note = "Жена, кризисы." });
    f.savePage({ .title = "Белка", .aliases = AStringVector { "сестра Белки" }, .note = "Старшая сестра." });
    f.savePage({ .title = "Курсы английского", .note = "Ходить по вторникам." });
    auto tool = tools::diaryFindPages(f.diary);

    // the words of the title, spelled with a dash instead of a space
    auto dashed = f.run(tool, AJson::Object { { "query", "лиса-хитрюга" } });
    EXPECT_TRUE(dashed.contains("Жена, кризисы.")) << dashed;

    // an alias inside a whole question
    auto question = f.run(tool, AJson::Object { { "query", "кто такая сестра Белки?" } });
    EXPECT_TRUE(question.contains("Старшая сестра.")) << question;
}

TEST(DiaryFindPagesTest, NumericQueryMatchesIds) {
    Fixture f;
    f.savePage({ .title = "Лиса", .properties = { Pages::Property { .key = "id", .value = "123456789" } }, .note = "Соседка сверху, любит кошек." });

    auto tool = tools::diaryFindPages(f.diary);
    auto result = f.run(tool, AJson::Object { { "query", "345678" } });
    EXPECT_TRUE(result.contains("Лиса")) << result;

    auto wholeId = f.run(tool, AJson::Object { { "query", "123456789" } });
    EXPECT_TRUE(wholeId.contains("Соседка сверху")) << wholeId;
}

TEST(DiaryFindPagesTest, SingleMatchReturnsPageInFull) {
    Fixture f;
    f.savePage({ .title = "Лиса", .aliases = AStringVector { "Пётр Смирнов" }, .properties = { Pages::Property { .key = "id", .value = "123456789" } },
                 .note = "Соседка сверху. См. [[Курсы английского]]." });
    f.savePage({ .title = "Курсы английского", .note = "Ходить по вторникам после работы." });
    f.saveEntry("1739000001", "Лиса опять кормит хорька соседей");

    auto tool = tools::diaryFindPages(f.diary);
    auto result = f.run(tool, AJson::Object { { "query", "лиса" } });

    // the same output as diary_read: page block, links and attached entries
    EXPECT_TRUE(result.contains("<page title=\"Лиса\" id=\"123456789\"")) << result;
    EXPECT_TRUE(result.contains("Соседка сверху. См. [[Курсы английского]].")) << result;
    EXPECT_TRUE(result.contains("page \"Курсы английского\"")) << result;
    EXPECT_TRUE(result.contains("id=1739000001")) << result;
}

TEST(DiaryFindPagesTest, MultipleMatchesListedAsCards) {
    Fixture f;
    f.savePage({ .title = "Лиса", .properties = { Pages::Property { .key = "id", .value = "111" } }, .note = "Соседка сверху." });
    f.savePage({ .title = "Лисичка-норушка", .note = "Героиня сказок." });

    auto tool = tools::diaryFindPages(f.diary);
    auto result = f.run(tool, AJson::Object { { "query", "лис" } });

    EXPECT_TRUE(result.contains("<pages found=\"2\" shown=\"2\">")) << result;
    EXPECT_TRUE(result.contains("title=\"Лиса\" id=111")) << result;
    EXPECT_TRUE(result.contains("title=\"Лисичка-норушка\"")) << result;
}

TEST(PageReadTest, ToolMetadata) {
    Fixture f;
    auto tool = tools::diaryRead(f.diary);
    EXPECT_EQ(tool.name, "diary_read");
    EXPECT_FALSE(tool.description.empty());
    EXPECT_TRUE(tool.parameters.required.contains("note"));
    EXPECT_TRUE(tool.parameters.properties.contains("note"));
}

TEST(PageReadTest, OpensPageInFullWithLinksAndAttachedEntries) {
    // misc.tools_dedup on: rule 2 collects the page's names before the render - the path that used to move the
    // aliases out of the page (AVector::insertAll's forwarding overload). Pinned so the test fails on the old
    // code whatever the working directory's config.toml says.
    const ToolsDedupGuard dedupOn(true);
    Fixture f;
    f.savePage({ .title = "Лиса", .aliases = AStringVector { "Пётр Смирнов" }, .properties = { Pages::Property { .key = "id", .value = "123456789" } },
                 .note = "Соседка сверху. См. [[Курсы английского]] и [[Барсик]]." });
    f.savePage({ .title = "Курсы английского", .note = "Ходить по вторникам после работы." });

    // attached by id (users), by mention, and not attached at all; the ids are ordered newest first
    f.saveEntry("1739000001", "Запись не про ту компанию вовсе", { 999 });
    f.saveEntry("1739000003", "Пётр Смирнов попросил передать ключи", { 123456789 });
    f.saveEntry("1739000002", "ЛИСА опять кормила хорька соседей");
    f.saveEntry("1739000000", "Совершенно посторонняя запись про погоду");

    auto tool = tools::diaryRead(f.diary);
    auto result = f.run(tool, AJson::Object { { "note", "Лиса" } });

    EXPECT_TRUE(result.contains("<page title=\"Лиса\" id=\"123456789\" aliases=\"Пётр Смирнов\" revision=\"")) << result;
    EXPECT_TRUE(result.contains("Соседка сверху. См. [[Курсы английского]] и [[Барсик]].")) << result;

    // links: one resolved to the existing page, one marked as a stub
    EXPECT_TRUE(result.contains("[[Курсы английского]] -> page \"Курсы английского\"")) << result;
    EXPECT_TRUE(result.contains("[[Барсик]] -> stub")) << result;

    // attached entries: by id first (users), then by mention; newest first inside each group
    EXPECT_TRUE(result.contains("<entries_attached total=\"2\" shown=\"2\"")) << result;
    auto idLinePos = result.find("id=1739000003 users");
    auto mentionLinePos = result.find("id=1739000002 mention");
    ASSERT_NE(idLinePos, AString::NPOS) << result;
    ASSERT_NE(mentionLinePos, AString::NPOS) << result;
    EXPECT_LT(idLinePos, mentionLinePos) << result;

    // the unattached entries are not shown
    EXPECT_FALSE(result.contains("id=1739000001")) << result;
    EXPECT_FALSE(result.contains("id=1739000000")) << result;
    EXPECT_FALSE(result.contains("more: use diary_search")) << result;
}

TEST(PageReadTest, AttachedEntriesAreLimitedToFiveNames) {
    Fixture f;
    f.savePage({ .title = "Лиса", .properties = { Pages::Property { .key = "id", .value = "123456789" } }, .note = "Соседка сверху." });
    for (int i = 0; i < 35; ++i) {
        f.saveEntry("{}"_format(1739000000 + i), "Запись номер {} про соседку сверху и её хорька"_format(i), { 123456789 });
    }

    auto tool = tools::diaryRead(f.diary);
    auto result = f.run(tool, AJson::Object { { "note", "Лиса" } });

    EXPECT_TRUE(result.contains("<entries_attached total=\"35\" shown=\"5\"")) << result;
    EXPECT_TRUE(result.contains("30 more: use diary_search / diary_grep")) << result;
}

TEST(PageReadTest, UnknownTitleSuggestsExistingPages) {
    Fixture f;
    f.savePage({ .title = "Лиса", .note = "Соседка сверху." });

    auto tool = tools::diaryRead(f.diary);
    auto result = f.run(tool, AJson::Object { { "note", "Незнакомец" } });

    EXPECT_TRUE(result.contains("not found")) << result;
    EXPECT_TRUE(result.contains("Лиса")) << result;
}

TEST(PageReadTest, OpensByAliasAndFileName) {
    Fixture f;
    f.savePage({ .title = "Лиса", .aliases = AStringVector { "Пётр Смирнов" }, .properties = { Pages::Property { .key = "id", .value = "123456789" } },
                 .note = "Соседка сверху, любит кошек." });

    auto tool = tools::diaryRead(f.diary);

    auto byAlias = f.run(tool, AJson::Object { { "note", "пётр смирнов" } });
    EXPECT_TRUE(byAlias.contains("<page title=\"Лиса\"")) << byAlias;

    auto byFileName = f.run(tool, AJson::Object { { "note", "Лиса.md" } });
    EXPECT_FALSE(byFileName.contains("not found")) << byFileName;
}

// =====================================================================
// The search-engine ordering: a page ranks by the notes that link to it
// =====================================================================

TEST(InboundLinkCountsTest, EntriesDigestsAndPagesCountOncePerNote) {
    Fixture f;
    f.savePage({ .title = "Лиса",
                 .aliases = AStringVector { "FoxRunner" },
                 .properties = { Pages::Property { .key = "id", .value = "123456789" } },
                 .note = "Соседка сверху." });
    // her own note links [[Лиса]]? no — it links other pages; a self-link would not count anyway
    f.savePage({ .title = "Белка", .note = "Старшая сестра. См. [[Лиса]] и [[Белка]]." });

    // one note, three spellings of the same page: counts once
    f.saveEntry("1739000001", "[[Лиса]] опять кормит хорька, [[Лиса|x]] снова, [[лиса]] в третий раз");
    // a link through an alias counts for the page the alias names
    f.saveEntry("1739000002", "[[FoxRunner]] вывесила объявление о ремонте");
    // a digest linking to the page counts as a note of its own
    writeDigest(f.diaryDir, "digest-L1-0001 Лиса и хорёк",
                "# Лиса и хорёк\n[[Лиса]] кормит хорька.\n## Sources\n- [[2025-06-01 00-00-00 Deleted]]\n");

    const auto counts = page_tools::inboundLinkCounts(f.diary);
    const auto countOf = [&](const AString& title) {
        auto it = counts.find(title);
        return it == counts.end() ? 0 : it->second;
    };
    EXPECT_EQ(countOf("Лиса"), 4) << "entry + alias entry + digest + Белка's note";
    EXPECT_EQ(countOf("Белка"), 0) << "the [[Белка]] of Белка's own note does not count for Белка";
}

TEST(PageReadTest, StatesInboundCount) {
    Fixture f;
    f.savePage({ .title = "Лиса",
                 .aliases = AStringVector { "FoxRunner" },
                 .properties = { Pages::Property { .key = "id", .value = "123456789" } },
                 .note = "Соседка сверху." });
    f.saveEntry("1739000001", "[[Лиса]] опять кормит хорька, [[Лиса|x]] снова, [[лиса]] в третий раз");
    f.saveEntry("1739000002", "[[FoxRunner]] вывесила объявление о ремонте");
    writeDigest(f.diaryDir, "digest-L1-0001 Лиса и хорёк",
                "# Лиса и хорёк\n[[Лиса]] кормит хорька.\n## Sources\n- [[2025-06-01 00-00-00 Deleted]]\n");
    f.savePage({ .title = "Белка", .note = "Старшая сестра. См. [[Лиса]]." });

    auto tool = tools::diaryRead(f.diary);
    auto result = f.run(tool, AJson::Object { { "note", "Лиса" } });

    EXPECT_TRUE(result.contains("4 notes link to this page: #diary_grep \"[[Лиса]]\" finds them.")) << result;

    // nobody links to Белка: the count line is not printed at all
    auto belka = f.run(tool, AJson::Object { { "note", "Белка" } });
    EXPECT_FALSE(belka.contains("notes link to this page")) << belka;
}

TEST(DiaryFindPagesTest, PageFindOrdersByInboundLinks) {
    Fixture f;
    // the listing is sorted by title: «Лиса» stands before «Лиса Хитрюга»; the chat page has the most notes
    // linking to it and must come first
    f.savePage({ .title = "Лиса",
                 .properties = { Pages::Property { .key = "id", .value = "123456789" } },
                 .note = "Соседка сверху." });
    f.savePage({ .title = "Лиса Хитрюга", .note = "Чат, где она шалит." });
    f.saveEntry("1739000001", "[[Лиса Хитрюга]] и ещё кто-то болтали до утра");
    f.saveEntry("1739000002", "[[Лиса Хитрюга]] опять всех разыграла");

    auto tool = tools::diaryFindPages(f.diary);
    auto result = f.run(tool, AJson::Object { { "query", "лис" } });

    ASSERT_NE(result.find("title=\"Лиса Хитрюга\""), AString::NPOS) << result;
    ASSERT_NE(result.find("title=\"Лиса\""), AString::NPOS) << result;
    EXPECT_LT(result.find("title=\"Лиса Хитрюга\""), result.find("title=\"Лиса\"")) << result;
}

TEST(DiaryFindPagesTest, TieKeepsTheListingOrder) {
    Fixture f;
    f.savePage({ .title = "Лиса",
                 .properties = { Pages::Property { .key = "id", .value = "111" } },
                 .note = "Соседка сверху." });
    f.savePage({ .title = "Лиса Хитрюга", .note = "Чат, где она шалит." });
    // nobody links anywhere: both counts are zero, the order of the pages folder stands
    auto tool = tools::diaryFindPages(f.diary);
    auto result = f.run(tool, AJson::Object { { "query", "лис" } });

    EXPECT_TRUE(result.contains("<pages found=\"2\" shown=\"2\">")) << result;
    ASSERT_NE(result.find("title=\"Лиса\""), AString::NPOS) << result;
    ASSERT_NE(result.find("title=\"Лиса Хитрюга\""), AString::NPOS) << result;
    EXPECT_LT(result.find("title=\"Лиса\""), result.find("title=\"Лиса Хитрюга\"")) << result;
}

// =====================================================================
// A name is found however it is spelled: the compact form
// =====================================================================

TEST(CompactMatchTest, RunTogetherSpellingFindsThePage) {
    Fixture f;
    f.savePage({ .title = "Лиса Хитрюга", .note = "Чат, где она шалит." });

    auto tool = tools::diaryFindPages(f.diary);
    // the folded paths cannot match ("лисахитрюга" contains neither "лиса хитрюга" nor shares its words);
    // the compact form is the only way in
    auto result = f.run(tool, AJson::Object { { "query", "лисахитрюга" } });

    EXPECT_FALSE(result.contains("No page found")) << result;
    EXPECT_TRUE(result.contains("<page title=\"Лиса Хитрюга\"")) << result;
}

TEST(CompactMatchTest, AliasCompactFormMatches) {
    const Pages::Page page { .title = "Лиса", .aliases = AStringVector { "Пётр Смирнов", "FoxRunner" } };
    EXPECT_TRUE(page_tools::matchesByQuery(page, "пётрсмирнов"));
    // the control: nothing about the cast matches this
    EXPECT_FALSE(page_tools::matchesByQuery(page, "барсик"));
}

TEST(CompactMatchTest, ShortCompactFormMatchesNothing) {
    Fixture f;
    f.savePage({ .title = "Проект Куни", .aliases = AStringVector { "куня-проект", "KP" }, .note = "Наш проект." });
    f.savePage({ .title = "Лиса Хитрюга", .note = "Чат, где она шалит." });

    // "K.P." compacts to two letters: the compact path is closed for it, and no other path matches it either —
    // otherwise an abbreviation would sit inside half of the dictionary
    auto tool = tools::diaryFindPages(f.diary);
    auto result = f.run(tool, AJson::Object { { "query", "K.P." } });
    EXPECT_TRUE(result.contains("No page found")) << result;
}

TEST(CompactMatchTest, NameCompactingUnderThreeLettersMatchesNothing) {
    const Pages::Page page { .title = "Белка", .aliases = AStringVector { "БК" } };
    // the alias compacts to two letters: a query that would contain the compact form (only the dots separate
    // it from the alias) does not match through the compact path, and the folded paths cannot bridge the dots
    EXPECT_FALSE(page_tools::matchesByQuery(page, "кто такая б.к.ашница"));
    // the compact form of the query itself is under three letters: compact matching is closed for the query
    EXPECT_FALSE(page_tools::matchesByQuery(page, "Б-К"));
}

// =====================================================================
// linkifyPageTitles: every occurrence of an existing page's title becomes a link, in code
// (aliases only when the caller asks for them)
// =====================================================================

namespace {

AVector<Pages::Page> castOfPages() {
    // the tree's fictional cast
    return {
      Pages::Page { .title = "Лиса", .aliases = AStringVector { "Пётр Смирнов", "FoxRunner" }, .properties = { Pages::Property { .key = "id", .value = "123456789" } } },
      Pages::Page { .title = "Белка Хитрюга", .aliases = AStringVector { "белка" } },
      Pages::Page { .title = "Проект Куни", .aliases = AStringVector { "куня-проект", "KP" } },
    };
}

}   // namespace

TEST(LinkifyPageTitlesTest, TitlesByDefaultAliasesUntouched) {
    // the default: titles only. Aliases are for resolving, not for wrapping — pages carry role words and lowercase
    // spellings as aliases, and wrapping them links wrong (a lowercase alias can be a common word)
    auto text = page_tools::linkifyPageTitles(
      "Лиса гуляла, Пётр Смирнов зашёл, FoxRunner писал, а белка мурлыкала.", castOfPages());
    EXPECT_EQ(text, "[[Лиса]] гуляла, Пётр Смирнов зашёл, FoxRunner писал, а белка мурлыкала.") << text;
}

TEST(LinkifyPageTitlesTest, AliasesWrappedOnlyWhenRequested) {
    const AString note = "Лиса гуляла, Пётр Смирнов зашёл, FoxRunner писал, а белка мурлыкала.";
    auto text = page_tools::linkifyPageTitles(note, castOfPages(), true);
    EXPECT_EQ(text,
              "[[Лиса]] гуляла, [[Лиса|Пётр Смирнов]] зашёл, [[Лиса|FoxRunner]] писал, "
              "а [[Белка Хитрюга|белка]] мурлыкала.")
      << text;
}

TEST(LinkifyPageTitlesTest, TitleAndAliasWrapped) {
    auto text = page_tools::linkifyPageTitles(
      "Лиса гуляла, а Пётр Смирнов заходил в чат и FoxRunner писал в личку.", castOfPages(), true);
    EXPECT_EQ(text, "[[Лиса]] гуляла, а [[Лиса|Пётр Смирнов]] заходил в чат и [[Лиса|FoxRunner]] писал в личку.")
      << text;
}

TEST(LinkifyPageTitlesTest, WordBoundaries) {
    // a title inside a longer word is not a mention: neither Cyrillic inflection nor Latin compounds
    auto text = page_tools::linkifyPageTitles("Лисаведение изучает лису; FoxRunner2024 — ник.", castOfPages(), true);
    EXPECT_EQ(text, "Лисаведение изучает лису; FoxRunner2024 — ник.") << text;
}

TEST(LinkifyPageTitlesTest, LongestCandidateWins) {
    // "Белка" alone is no candidate, but even if it were one, the multi-word title would win
    auto text = page_tools::linkifyPageTitles("Белка Хитрюга опять утащила корм.", castOfPages(), true);
    EXPECT_EQ(text, "[[Белка Хитрюга]] опять утащила корм.") << text;
}

TEST(LinkifyPageTitlesTest, AtSignIsPartOfAWord) {
    AVector<Pages::Page> pages { Pages::Page { .title = "Незнакомец", .aliases = AStringVector { "FoxRunner" } } };
    // an @handle is not a mention of the alias behind it
    auto text = page_tools::linkifyPageTitles("писал @FoxRunner и FoxRunner лично", pages, true);
    EXPECT_EQ(text, "писал @FoxRunner и [[Незнакомец|FoxRunner]] лично") << text;
}

TEST(LinkifyPageTitlesTest, AmbiguousAliasSkipped) {
    AVector<Pages::Page> pages {
      Pages::Page { .title = "Лиса", .aliases = AStringVector { "Хитрюга" } },
      Pages::Page { .title = "Белка", .aliases = AStringVector { "Хитрюга" } },
    };
    // two pages claim the alias: linking it would choose for the reader
    auto text = page_tools::linkifyPageTitles("Хитрюга опять без обеда.", pages, true);
    EXPECT_EQ(text, "Хитрюга опять без обеда.") << text;
}

TEST(LinkifyPageTitlesTest, ExistingLinksUntouched) {
    // bare and pipe form, plus a link to a note that names no page at all
    auto text = page_tools::linkifyPageTitles("[[Лиса]] и [[Лиса|Пётр Смирнов]] и [[2026-04-16 12-00-00 Старая запись]]",
                                              castOfPages());
    EXPECT_EQ(text, "[[Лиса]] и [[Лиса|Пётр Смирнов]] и [[2026-04-16 12-00-00 Старая запись]]") << text;
}

TEST(LinkifyPageTitlesTest, SpeakerStyleBracketsBecomeTheLink) {
    // the model's speaker style `[Лиса]`: the whole bracketed form becomes the link and the model's own brackets
    // are consumed - a title replaced between them would leave a stray bracket behind (`[[Лиса]]]`)
    auto text = page_tools::linkifyPageTitles("[Лиса] принесла посылку.", castOfPages());
    EXPECT_EQ(text, "[[Лиса]] принесла посылку.") << text;
    // idempotent: a second run changes nothing, and an existing `[[Лиса]]` stays as it is
    EXPECT_EQ(page_tools::linkifyPageTitles(text, castOfPages()), text) << text;
    EXPECT_EQ(page_tools::linkifyPageTitles("[[Лиса]] уже ссылка.", castOfPages()), "[[Лиса]] уже ссылка.");
}

TEST(LinkifyPageTitlesTest, SpeakerStyleAliasBecomesThePipeLink) {
    // the alias exactly as the page carries it (the match is exact-spelling); the visible word stays as written
    AVector<Pages::Page> pages { Pages::Page { .title = "Лиса", .aliases = AStringVector { "лисичка" } } };
    auto text = page_tools::linkifyPageTitles("[лисичка] рисует акварелью.", pages, true);
    EXPECT_EQ(text, "[[Лиса|лисичка]] рисует акварелью.") << text;
    EXPECT_EQ(page_tools::linkifyPageTitles(text, pages, true), text) << text;   // idempotent
}

TEST(LinkifyPageTitlesTest, SpeakerStyleWithoutTheClosingBracketIsPlain) {
    // `[Лиса` without the closing bracket right after the title: the bracket is a plain character and the title
    // still linkifies the plain way
    auto text = page_tools::linkifyPageTitles("[Лиса пряталась за шкафом.", castOfPages());
    EXPECT_EQ(text, "[[[Лиса]] пряталась за шкафом.") << text;
}

TEST(LinkifyPageTitlesTest, Idempotent) {
    const AString once =
      page_tools::linkifyPageTitles("Лиса и Белка Хитрюга снова вместе.", castOfPages());
    const AString twice = page_tools::linkifyPageTitles(once, castOfPages());
    EXPECT_EQ(once, "[[Лиса]] и [[Белка Хитрюга]] снова вместе.") << once;
    EXPECT_EQ(twice, once) << twice;
}

TEST(LinkifyPageTitlesTest, ShortTitleSkipped) {
    AVector<Pages::Page> pages { Pages::Page { .title = "Ян" } };
    // a title shorter than 3 codepoints would link half of the dictionary
    auto text = page_tools::linkifyPageTitles("Ян и Январь провели вместе.", pages);
    EXPECT_EQ(text, "Ян и Январь провели вместе.") << text;
}

// =====================================================================
// A page write and the link index
// =====================================================================

// A page the harness writes (a rebuild of refreshPages, kuni pages-rebuild, a Page: piece of a dump) changes the
// links of the vault: the pages' notes are part of the all-notes link index (Diary::noteLinkCounts), and the
// index built before the write answers for the pages as they were then. The write drops the index, so the next
// search ranks by the new links.
TEST(SearchRank, SeesTheLinksOfARebuiltPage) {
    Fixture f;
    f.saveEntry("1776310404", "Anna moved to Prague.");
    f.savePage({ .title = "Prague Notes", .note = "Everything about the move." });

    // the index is warm: the page does not link the entry yet
    EXPECT_EQ(page_tools::inboundLinkCounts(f.diary)["Prague Notes"], 0);
    EXPECT_EQ(entry_tools::inboundLinkCount(f.diary.noteLinkCounts(), AVector<AStringView> { "1776310404" }), 0);

    // the harness rebuilds the page over the pyramid: the new body links the entry's note
    auto rebuilt = f.diary.pages().list().front();
    rebuilt.note = "Everything about the move. The day itself: [[1776310404]]";
    f.savePage(rebuilt);

    // the next search ranks by the new link: the index was dropped with the write and rebuilt over the pages
    // as they are now
    EXPECT_EQ(entry_tools::inboundLinkCount(f.diary.noteLinkCounts(), AVector<AStringView> { "1776310404" }), 1);

    auto grepTool = tools::diaryGrep(f.diary);
    auto grep = f.run(grepTool, AJson::Object { { "pattern", "Prague" } });
    // the hit is the link the open tool takes: the entry opens by its note name
    EXPECT_TRUE(grep.contains("## [[2026-04-16 03-33-24 Anna moved to Prague]]")) << "result = " << grep;
}

namespace {

// =====================================================================
// misc.tools_dedup, rule 2 for #diary_read: a read of a page whose complete content the context already holds
// answers with a one-line reference instead of the content. The ToolsDedupGuard is the one shared with the
// whole file (declared next to the Fixture above).
// =====================================================================

/**
 * @brief An assistant reader call and its result - the shape one read sits in the context in.
 */
IOpenAIChat::Session contextWithRead(const AString& argsJson, const AString& result) {
    IOpenAIChat::Session session;
    session << IOpenAIChat::Message {
            .role = IOpenAIChat::Message::Role::ASSISTANT,
            .content = {},
            .tool_calls = {
                IOpenAIChat::Message::ToolCall {
                  .id = "call_1",
                  .type = "function",
                  .function = { .name = "diary_read", .arguments = argsJson },
                },
            },
        };
    session << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::TOOL,
        .content = result,
        .tool_call_id = "call_1",
    };
    return session;
}

    AString runIn(const OpenAITools::Tool& tool, OpenAITools& tools, AJson args, const IOpenAIChat::Session& context) {
        return util::await_synchronously(tool.handler(OpenAITools::Ctx {
          .tools = tools,
          .args = std::move(args),
          .temporaryContext = context,
          .allToolCalls = noToolCalls(),
        }));
    }

    TEST(PageReadTest, DedupOnStubsAReadOfAPageAlreadyInContext) {
        Fixture f;
        f.savePage({ .title = "Лиса", .aliases = AStringVector { "Пётр Смирнов" }, .note = "Соседка сверху. См. [[Курсы английского]]." });
        f.savePage({ .title = "Курсы английского", .note = "Ходить по вторникам после работы." });

        // the stub path resolves the page from the listing, it never embeds anything
        EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).Times(0);

        // the context holds the page opened by its alias; the new call uses the title - other arguments, the same page
        const auto context = contextWithRead(
            R"({"note": "Пётр Смирнов"})", "<page title=\"Лиса\">\nСоседка сверху. См. [[Курсы английского]].\n</page>");

        auto tool = tools::diaryRead(f.diary);
        ToolsDedupGuard on(true);

        auto byTitle = runIn(tool, f.tools, AJson::Object { { "note", "Лиса" } }, context);
        EXPECT_EQ(byTitle, "[[Лиса]] is already in the context above (opened with #diary_read); not repeated.")
            << "result = " << byTitle;
        EXPECT_FALSE(byTitle.contains("Соседка сверху")) << "result = " << byTitle;

        // the page that is not in the context reads normally
        auto other = runIn(tool, f.tools, AJson::Object { { "note", "Курсы английского" } }, context);
        EXPECT_TRUE(other.contains("<page title=\"Курсы английского\" revision=\"")) << "result = " << other;
        EXPECT_TRUE(other.contains("Ходить по вторникам после работы.")) << "result = " << other;
    }

}   // namespace
