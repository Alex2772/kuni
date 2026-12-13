//
// The real-run harness: the entry_grep and entry_read tool code paths over a generated scratch vault -
// synthetic entries, hand-written digest notes with sources, two pages. There is no CLI path that invokes a
// tool directly, so this test prints the tools' output verbatim (the report quotes it).
//

#include "tools/entry_grep.h"
#include "tools/entry_read.h"
#include "../OpenAIMock.h"
#include "../common.h"
#include "AUI/Thread/AAsyncHolder.h"
#include "AUI/Thread/AEventLoop.h"
#include "util/await_synchronously.h"

#include <AUI/IO/AFileOutputStream.h>

#include <gmock/gmock.h>

namespace {

APath makeScratchDiaryDir(AStringView name) {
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
      .temporaryContext = {},
      .allToolCalls = {},
    };
}
}   // namespace

TEST(SearchAllRealRun, GrepWithAllOfAndEntryReadOnScratchVault) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeScratchDiaryDir("search_all_real_run");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    // the entries: the fictional cast of the tests
    diary.save(Diary::EntryEx {
      .id = "1700000001",
      .freeformBody = "Белка опять кормила хорька в парке. Хорёк съел всё и притворился голодным.",
    });
    diary.save(Diary::EntryEx {
      .id = "1700000002",
      .freeformBody = "Хорёк сбежал к Лисе. Белка искала его до самого вечера.",
    });
    diary.save(Diary::EntryEx {
      .id = "1700000003",
      .freeformBody = "Лиса принесла фотографии парка и показывала их всем.",
    });
    diary.save(Diary::EntryEx {
      .id = "1700000004",
      .freeformBody = "Лиса смеялась: у хорька опять вороватая морда.",
    });

    // the digests, written by hand the way the pyramid builder writes them: text, then the sources
    writeDigest(diaryDir, "digest-L1-0001 Неделя в парке",
                "# Неделя в парке\n"
                "Белка кормила хорька всю неделю; хорёк притворялся голодным, а потом сбежал к Лисе.\n"
                "## Sources\n"
                "- [[1700000001]]\n"
                "- [[1700000002]]\n");
    writeDigest(diaryDir, "digest-L1-0002 Лиса и фотографии",
                "# Лиса и фотографии\n"
                "Лиса принесла фотографии парка и смеялась над хорьком.\n"
                "## Sources\n"
                "- [[1700000003]]\n"
                "- [[1700000004]]\n");
    writeDigest(diaryDir, "digest-L2-0001 Декабрь",
                "# Декабрь\n"
                "Декабрь прошёл вокруг парка: Белка с хорьком, Лиса с фотографиями.\n"
                "## Sources\n"
                "- [[digest-L1-0001 Неделя в парке]]\n"
                "- [[digest-L1-0002 Лиса и фотографии]]\n");

    // the pages
    diary.pages().save(Pages::Page { .title = "Белка", .note = "Соседка сверху, у неё хорёк." });
    diary.pages().save(Pages::Page { .title = "Лиса", .note = "Подружка с фотографиями." });

    // the tools' code path never consults the embedding endpoint
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    OpenAITools tools {};
    auto grepTool = tools::entryGrep(diary);
    auto readTool = tools::entryRead(diary);

    // a two-word all_of query over every note of the vault
    const AJson grepArgs = AJson::Object {
      {"pattern", AJson()},
      {"all_of", AJson::Array { "Белка", "хорёк" }},
      {"max_results", AJson()},
    };
    const auto grep = util::await_synchronously(grepTool.handler(ctxFor(tools, grepArgs)));
    std::cout << "===== entry_grep all_of=\"Белка, хорёк\" =====\n" << grep.toStdString() << "\n" << std::endl;

    // a cited entry: the output ends with the digest citing it
    const AJson readArgs = AJson::Object { {"id", "1700000001"} };
    const auto read = util::await_synchronously(readTool.handler(ctxFor(tools, readArgs)));
    std::cout << "===== entry_read 1700000001 =====\n" << read.toStdString() << "\n" << std::endl;

    EXPECT_TRUE(grep.contains("notes_matched=")) << "result = " << grep;
    EXPECT_TRUE(grep.contains("digest id=")) << "result = " << grep;
    EXPECT_TRUE(grep.contains("entry id=1700000001")) << "result = " << grep;
    EXPECT_TRUE(read.contains("часть дайджеста: [[digest-L1-0001 Неделя в парке]]")) << "result = " << read;
}
