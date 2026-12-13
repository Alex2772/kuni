//
// DiaryNameIndex: entryByNoteName answers from the name index of the cached listing (exact note name first, then
// the folded form for the tolerant lookup, the way Obsidian resolves [[links]]). The perf test measures what the
// index saves the digest tools on a synthetic diary: one digest_overview over 50 digests with 8 links each, and
// one entry_search, over ~30k entries.
//

#include "tools/digest_overview.h"
#include "tools/entry_search.h"
#include "tools/page_common.h"

#include <Diary.h>

#include "OpenAIMock.h"
#include "common.h"
#include "util/await_synchronously.h"

#include "AUI/IO/AFileOutputStream.h"
#include "AUI/Thread/AAsyncHolder.h"
#include "AUI/Thread/AEventLoop.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <iostream>

using namespace testing;

namespace {

APath makeIndexedDiaryDir(AStringView name) {
    auto dir = APath("test_data") / AString(name);
    if (dir.isDirectoryExists()) {
        dir.removeDirContentsRecursive();
    } else {
        dir.makeDirs();
    }
    return dir;
}

AString noteNameOf(Diary& diary, AStringView id) {
    for (const auto& entry : diary.list()) {
        if (entry.id == id) {
            return entry.fileStemOrId();
        }
    }
    return {};
}

OpenAITools::Ctx ctxFor(OpenAITools& tools, AJson args) {
    return OpenAITools::Ctx {
      .tools = tools,
      .args = std::move(args),
      .temporaryContext = {},
      .allToolCalls = {},
    };
}

}   // namespace

TEST(DiaryNameIndex, AnswersExactFoldedAndRebuildsAfterReload) {
    auto openAI = _new<OpenAIMock>();
    auto dir = makeIndexedDiaryDir("name_index_diary");
    Diary diary({.diaryDir = dir, .openAI = openAI});

    diary.save(Diary::EntryEx { .id = "1776310404", .freeformBody = "Anna moved to Prague." });
    diary.save(Diary::EntryEx { .id = "1776314326", .freeformBody = "Anna visited the gym." });
    diary.reload();

    const auto moved = noteNameOf(diary, "1776310404");
    ASSERT_FALSE(moved.empty());

    // the exact note name
    ASSERT_NE(diary.entryByNoteName(moved), nullptr);
    EXPECT_EQ(diary.entryByNoteName(moved)->id, "1776310404");
    // the tolerant lookup: another case and doubled spaces resolve to the same entry (the way Obsidian resolves
    // [[links]])
    EXPECT_EQ(diary.entryByNoteName(moved.uppercase())->id, "1776310404");
    EXPECT_EQ(diary.entryByNoteName(moved.replacedAll(" ", "  "))->id, "1776310404");
    // a name that names no entry
    EXPECT_EQ(diary.entryByNoteName("no such note"), nullptr);

    // the index is invalidated together with the entry cache and rebuilt on the next use
    diary.reload();
    ASSERT_NE(diary.entryByNoteName(moved), nullptr);
    EXPECT_EQ(diary.entryByNoteName(moved)->id, "1776310404");
    EXPECT_EQ(diary.entryByNoteName(moved.uppercase())->id, "1776310404");
}

namespace {

constexpr std::size_t PERF_ENTRY_COUNT = 30'000;
constexpr int PERF_DIGEST_COUNT = 50;
// per digest: 3 entry sources + 1 digest source of the Sources section, 4 entity links of the text - the
// production mix, where most links resolve to nothing and pay the full lookup
constexpr int PERF_LINKS_PER_DIGEST = 8;

void writePerfDigest(const APath& diaryDir, int index, const AStringVector& entryNotes) {
    auto digestsDir = diaryDir / "digests";
    digestsDir.makeDirs();
    AString text = "# Slice {}\n"
                   "Anna and Lara spent the day in [[Prague]]; they saw the [[Zoo]], walked along the [[River]] "
                   "and ended in a [[Cafe]].\n"
                   "## Sources\n"_format(index);
    for (int k = 0; k < 3; ++k) {
        text += "- [[{}]]\n"_format(entryNotes[(index * 3 + k) % int(entryNotes.size())]);
    }
    const auto next = (index + 1) % PERF_DIGEST_COUNT;
    text += "- [[digest-L1-{:04} Slice {}]]\n"_format(next, next);
    AFileOutputStream(digestsDir / "digest-L1-{:04} Slice {}.md"_format(index, index)) << text;
}

}   // namespace

TEST(DiaryNameIndexPerf, OverviewAndSearchOnSyntheticDiary) {
    auto openAI = _new<OpenAIMock>();
    auto dir = makeIndexedDiaryDir("name_index_perf_diary");
    // one and the same vector for every embedding: the query, the entries and the digests all score relatedness 1
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](IOpenAIChat::Params, AString) {
        return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 1.0, 0.0 });
    }));

    Diary diary({.diaryDir = dir, .openAI = openAI});
    for (int i = 0; i < int(PERF_ENTRY_COUNT); ++i) {
        // a save writes the file only; the listing is parsed once, after the whole directory is in place
        diary.save(Diary::EntryEx { .id = "{}"_format(1'700'000'000 + i),
                                    .freeformBody = "Entry number {}: Anna and Lara walked in Prague."_format(i) });
    }
    diary.reload();

    AStringVector entryNotes;
    entryNotes.reserve(PERF_ENTRY_COUNT);
    for (const auto& entry : diary.list()) {
        entryNotes << entry.fileStemOrId();
    }
    ASSERT_EQ(entryNotes.size(), PERF_ENTRY_COUNT);

    for (int i = 0; i < PERF_DIGEST_COUNT; ++i) {
        writePerfDigest(dir, i, entryNotes);
    }

    OpenAITools tools {};
    auto overviewTool = tools::digestOverview(diary);
    const auto overviewBegin = std::chrono::steady_clock::now();
    auto overview = util::await_synchronously(overviewTool.handler(ctxFor(tools, AJson::Object {})));
    const auto overviewMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - overviewBegin).count();

    // the honest source count holds on the synthetic diary as well: 3 entry sources + 1 digest source per digest,
    // the entity links of the text are no sources
    EXPECT_TRUE(overview.contains("<memory_digests level=\"1\" total=\"50\" shown=\"50\">")) << overview;
    EXPECT_TRUE(overview.contains("sources=4")) << overview;

    auto searchTool = tools::entrySearch(diary);
    const auto searchBegin = std::chrono::steady_clock::now();
    auto search = util::await_synchronously(searchTool.handler(ctxFor(tools, AJson::Object {
                                                                          {"query", "Anna Prague"},
                                                                          {"max_results", AJson()},
                                                                        })));
    const auto searchMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - searchBegin).count();

    EXPECT_TRUE(search.contains("<diary_search shown=\"10\">")) << search;
    EXPECT_TRUE(search.contains("<memory_digests shown=\"3\">")) << search;

    std::cout << "[perf] digest_overview: " << overviewMs << " ms (" << PERF_DIGEST_COUNT << " digests x "
              << PERF_LINKS_PER_DIGEST << " links over " << PERF_ENTRY_COUNT << " entries); entry_search: "
              << searchMs << " ms" << std::endl;
}

// The search-engine ordering: a page ranks by the notes that link to it. The index over the entries is built
// once per listing (reset with the name index) and inboundLinkCounts answers per query on top of it.
TEST(SearchRank, CountsRebuildAfterReload) {
    auto openAI = _new<OpenAIMock>();
    auto dir = makeIndexedDiaryDir("link_index_diary");
    Diary diary({.diaryDir = dir, .openAI = openAI});
    diary.save(Diary::EntryEx { .id = "1776310404",
                                .freeformBody =
                                  "Anna moved to Prague. [[Prague Notes]] twice — [[Prague Notes|home]]." });
    diary.pages().save(Pages::Page { .title = "Prague Notes", .note = "Everything about the move." });

    // one note linking three times through two spellings counts once
    EXPECT_EQ(page_tools::inboundLinkCounts(diary)["Prague Notes"], 1);
    EXPECT_EQ(page_tools::inboundLinkCounts(diary)["Gym"], 0);

    diary.reload();
    EXPECT_EQ(page_tools::inboundLinkCounts(diary)["Prague Notes"], 1);
}

TEST(SearchRankPerf, IndexBuildAndOrderedSearchOnSyntheticDiary) {
    // the same synthetic diary as DiaryNameIndexPerf, plus two pages the query names: the chat page that a
    // third of the entries link to and the person page that the other two thirds link to
    auto openAI = _new<OpenAIMock>();
    auto dir = makeIndexedDiaryDir("search_rank_perf_diary");
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](IOpenAIChat::Params, AString) {
        return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 1.0, 0.0 });
    }));

    Diary diary({.diaryDir = dir, .openAI = openAI});
    for (int i = 0; i < int(PERF_ENTRY_COUNT); ++i) {
        const bool chat = i % 3 == 0;
        diary.save(Diary::EntryEx {
          .id = "{}"_format(1'700'000'000 + i),
          .freeformBody = "Entry number {}: Anna and Lara walked in Prague. "_format(i) +
                          (chat ? "[[Лиса Хитрюга]] was there." : "[[Лиса]] said hi.") });
    }
    diary.reload();
    diary.pages().save(Pages::Page { .title = "Лиса", .note = "Соседка сверху." });
    diary.pages().save(Pages::Page { .title = "Лиса Хитрюга", .note = "Чат, где она шалит." });

    OpenAITools tools {};
    auto searchTool = tools::entrySearch(diary);

    // the link index over the vault's notes, built in isolation: one pass over the listing's bodies
    const auto indexBegin = std::chrono::steady_clock::now();
    const auto& entryCounts = diary.noteLinkCounts();
    const auto indexMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - indexBegin).count();
    EXPECT_EQ(entryCounts.at(util::foldCase("Лиса Хитрюга")), PERF_ENTRY_COUNT / 3);

    const auto searchBegin = std::chrono::steady_clock::now();
    auto search = util::await_synchronously(searchTool.handler(ctxFor(tools, AJson::Object {
                                                                          {"query", "лис"},
                                                                          {"max_results", AJson()},
                                                                        })));
    const auto firstSearchMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - searchBegin).count();

    // the counts, with the link index already built
    const auto countsBegin = std::chrono::steady_clock::now();
    const auto counts = page_tools::inboundLinkCounts(diary);
    const auto countsMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - countsBegin).count();

    // the steady-state search: the index is in memory, nothing but the counts is added to the query
    const auto secondBegin = std::chrono::steady_clock::now();
    search = util::await_synchronously(searchTool.handler(ctxFor(tools, AJson::Object {
                                                                     {"query", "лис"},
                                                                     {"max_results", AJson()},
                                                                   })));
    const auto secondSearchMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - secondBegin).count();

    // the person page: two thirds of the entries link to it, so it outranks the chat page despite the tie-ish
    // spelling; the counts answer for every note exactly once
    EXPECT_EQ(counts["Лиса Хитрюга"], PERF_ENTRY_COUNT / 3);
    EXPECT_EQ(counts["Лиса"], PERF_ENTRY_COUNT - PERF_ENTRY_COUNT / 3);
    EXPECT_TRUE(search.contains("<page title=\"Лиса Хитрюга\"")) << search;
    EXPECT_TRUE(search.contains("<page title=\"Лиса\"")) << search;
    EXPECT_LT(search.find("<page title=\"Лиса\""), search.find("<page title=\"Лиса Хитрюга\"")) << search;

    std::cout << "[perf] search_rank: link index over " << PERF_ENTRY_COUNT << " entries: " << indexMs << " ms; "
              << "inboundLinkCounts (cached index): " << countsMs << " ms; entry_search with ordering: "
              << firstSearchMs << " ms; steady-state entry_search: " << secondSearchMs << " ms" << std::endl;
}

// The all-notes link index (Diary::noteLinkCounts) extends the entries-only counts the page ranking always
// answered from with the digests' pre-parsed links and the pages' notes. Its build must stay in the order of
// what SearchRankPerf has always measured for the entries alone: one pass over the listing, no per-note lookup.
TEST(SearchRankPerf, AllNotesIndexBuildStaysWithinOrderOfEntryScan) {
    // the same synthetic diary as SearchRankPerf: 30k entries, 50 digests over them, two pages
    auto openAI = _new<OpenAIMock>();
    auto dir = makeIndexedDiaryDir("all_notes_index_perf_diary");

    Diary diary({.diaryDir = dir, .openAI = openAI});
    for (int i = 0; i < int(PERF_ENTRY_COUNT); ++i) {
        const bool chat = i % 3 == 0;
        diary.save(Diary::EntryEx {
          .id = "{}"_format(1'700'000'000 + i),
          .freeformBody = "Entry number {}: Anna and Lara walked in Prague. "_format(i) +
                          (chat ? "[[Лиса Хитрюга]] was there." : "[[Лиса]] said hi.") });
    }
    diary.reload();

    AStringVector entryNotes;
    entryNotes.reserve(PERF_ENTRY_COUNT);
    for (const auto& entry : diary.list()) {
        entryNotes << entry.fileStemOrId();
    }
    ASSERT_EQ(entryNotes.size(), PERF_ENTRY_COUNT);
    for (int i = 0; i < PERF_DIGEST_COUNT; ++i) {
        writePerfDigest(dir, i, entryNotes);
    }
    diary.pages().save(Pages::Page { .title = "Лиса", .note = "Соседка сверху." });
    diary.pages().save(Pages::Page { .title = "Лиса Хитрюга", .note = "Чат, где она шалит." });

    // the baseline: what the entries-only build (the old buildEntryLinkCounts) did - one pass over the bodies
    const auto baselineBegin = std::chrono::steady_clock::now();
    AMap<AString, int> baseline;
    for (const auto& entry : diary.list()) {
        for (const auto& target : Diary::foldedLinkTargets(entry.freeformBody)) {
            ++baseline[target];
        }
    }
    const auto baselineMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - baselineBegin).count();

    // the full all-notes build, first use (the baseline pass above touches the listing only)
    const auto indexBegin = std::chrono::steady_clock::now();
    const auto& allNotes = diary.noteLinkCounts();
    const auto indexMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - indexBegin).count();

    // the entries' counts are the same counts the page ranking answered from before the extension
    EXPECT_EQ(baseline.at(util::foldCase("Лиса")), PERF_ENTRY_COUNT - PERF_ENTRY_COUNT / 3);
    EXPECT_EQ(allNotes.at(util::foldCase("Лиса")), PERF_ENTRY_COUNT - PERF_ENTRY_COUNT / 3);
    EXPECT_EQ(allNotes.at(util::foldCase("Лиса Хитрюга")), PERF_ENTRY_COUNT / 3);

    // the digests came in: every digest of the fixture carries 4 sources (3 entries + 1 digest), and a digest is
    // linked by each of its sources - the reverse direction of the rule (its forward inbound link lands on the
    // file name spelling, a different key: [[digest-L1-0049 Slice 49]] targets the full note name)
    EXPECT_EQ(allNotes.at(util::foldCase("digest-L1-0000")), 4);
    // the pages came in: their notes carry no links. The digests' entity links stay raw targets - every digest
    // links [[Prague]] once, so the target carries one distinct source per digest even though no page claims it
    EXPECT_EQ(allNotes.at(util::foldCase("prague")), PERF_DIGEST_COUNT);

    // the pin: within an order of magnitude of the entries-only scan (10x + slack, both are single passes)
    EXPECT_LE(indexMs, baselineMs * 10 + 100)
        << "baseline (entries only) = " << baselineMs << " ms, all-notes build = " << indexMs << " ms";

    std::cout << "[perf] all_notes_index: entries-only scan " << baselineMs << " ms, all-notes build "
              << indexMs << " ms over " << PERF_ENTRY_COUNT << " entries, " << PERF_DIGEST_COUNT
              << " digests, 2 pages" << std::endl;
}
