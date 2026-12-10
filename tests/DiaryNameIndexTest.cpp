//
// DiaryNameIndex: entryByNoteName answers from the name index of the cached listing (exact note name first, then
// the folded form for the tolerant lookup, the way Obsidian resolves [[links]]). The perf test measures what the
// index saves the digest tools on a synthetic diary: one digest_overview over 50 digests with 8 links each, and
// one entry_search, over ~30k entries.
//

#include "tools/digest_overview.h"
#include "tools/entry_search.h"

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
