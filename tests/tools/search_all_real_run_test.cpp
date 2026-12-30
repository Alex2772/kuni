//
// The real-run harness: the diary_grep and diary_read tool code paths over a generated scratch vault -
// synthetic entries, hand-written digest notes with sources, two pages. There is no CLI path that invokes a
// tool directly, so this test prints the tools' output verbatim (the report quotes it).
//

#include "tools/entry_common.h"
#include "tools/diary_grep.h"
#include "tools/diary_read.h"
#include <Digests.h>

#include "../OpenAIMock.h"
#include "../common.h"
#include "AUI/Thread/AAsyncHolder.h"
#include "AUI/Thread/AEventLoop.h"
#include "util/await_synchronously.h"
#include "util/diary_injection.h"

#include <AUI/IO/AFileInputStream.h>
#include <AUI/IO/AFileOutputStream.h>

#include <chrono>
#include <cstdlib>
#include <iostream>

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
      .temporaryContext = emptySession(),
      .allToolCalls = noToolCalls(),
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
    auto grepTool = tools::diaryGrep(diary);
    auto readTool = tools::diaryRead(diary);

    // a two-word all_of query over every note of the vault
    const AJson grepArgs = AJson::Object {
      {"pattern", AJson()},
      {"all_of", AJson::Array { "Белка", "хорёк" }},
      {"max_results", AJson()},
    };
    const auto grep = util::await_synchronously(grepTool.handler(ctxFor(tools, grepArgs)));
    std::cout << "===== diary_grep all_of=\"Белка, хорёк\" =====\n" << grep.toStdString() << "\n" << std::endl;

    // a cited entry: the output ends with the digest citing it
    const AJson readArgs = AJson::Object { { "note", "1700000001" } };
    const auto read = util::await_synchronously(readTool.handler(ctxFor(tools, readArgs)));
    std::cout << "===== diary_read 1700000001 =====\n" << read.toStdString() << "\n" << std::endl;

    EXPECT_TRUE(grep.contains("notes_matched=")) << "result = " << grep;
    EXPECT_TRUE(grep.contains("## [[digest-L1-0001 Неделя в парке]]")) << "result = " << grep;
    EXPECT_TRUE(grep.contains("## [[2023-11-14 22-13-21")) << "result = " << grep;
    EXPECT_TRUE(read.contains("часть дайджеста: [[digest-L1-0001 Неделя в парке]]")) << "result = " << read;
}

// The same harness over a prepared runtime vault: KUNI_REAL_RUN_DIARY names the diary directory of a scratch
// runtime (a working directory with its own config.toml and data/, none of them in a source checkout); the test
// skips when the variable is unset. Nothing is written but what the tools themselves write: the usage stats of
// the entry diary_read opens. Prints the tools' output verbatim; the whole tool call is timed.
TEST(SearchAllRealRun, OnTheRuntimeVault) {
    const auto diaryDir = []() -> APath {
        if (const auto* dir = std::getenv("KUNI_REAL_RUN_DIARY"); dir && *dir) {
            return APath(dir);
        }
        return {};
    }();
    if (diaryDir.empty()) {
        GTEST_SKIP() << "KUNI_REAL_RUN_DIARY is not set";
    }
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    // the tools' code path never consults the embedding endpoint: the scratch data needs no network
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    OpenAITools tools {};
    auto grepTool = tools::diaryGrep(diary);
    auto readTool = tools::diaryRead(diary);

    // the query's terms come from the vault itself: the fixture names of the scratch test occur in no real
    // diary. Two distinct words of one page: whatever the vault is, that page contains every term of the
    // query, so the result carries a header and at least one hit
    const AStringVector terms = [&] {
        const auto wordsOf = [](AStringView text) {
            AStringVector words;
            AString current;
            const auto flush = [&] {
                if (entry_tools::codepointLength(current) >= 3 && !words.contains(current)) {
                    words << current;
                }
                current.clear();
            };
            for (AChar c : AUtf8View(text.bytes())) {
                if (entry_tools::isWordCodepoint(c.codepoint())) {
                    current += AChar(c.codepoint());
                } else {
                    flush();
                }
            }
            flush();
            return words;
        };
        for (const auto& page : diary.pages().list()) {
            if (auto words = wordsOf(page.title + " " + page.note); words.size() >= 2) {
                return AStringVector { words[0], words[1] };
            }
        }
        return AStringVector {};
    }();
    if (terms.size() < 2) {
        GTEST_SKIP() << "the runtime vault has no page with two distinct words to derive the query from";
    }

    // a two-word all_of query over every note of the vault
    const AJson grepArgs = AJson::Object {
      {"pattern", AJson()},
      {"all_of", AJson::Array { terms[0], terms[1] }},
      {"max_results", AJson()},
    };
    const auto grepBegin = std::chrono::steady_clock::now();
    const auto grep = util::await_synchronously(grepTool.handler(ctxFor(tools, grepArgs)));
    const auto grepMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - grepBegin).count();
    std::cout << "===== diary_grep all_of=\"" << terms[0].toStdString() << ", " << terms[1].toStdString()
              << "\" (" << grepMs << " ms whole tool call) =====\n"
              << grep.toStdString() << "\n"
              << std::endl;

    // an entry a digest cites, opened by id
    AString citedId;
    {
        const auto digests = diary.digests().list();
        for (const auto& digest : digests) {
            for (const auto& source : Digests::classifySources(diary, digests, digest)) {
                if (source.kind == Digests::Source::Kind::ENTRY) {
                    citedId = source.id;
                    break;
                }
            }
            if (!citedId.empty()) {
                break;
            }
        }
    }
    ASSERT_FALSE(citedId.empty()) << "the runtime vault has no digest citing an entry";
    const AJson readArgs = AJson::Object { { "note", citedId } };
    const auto readBegin = std::chrono::steady_clock::now();
    const auto read = util::await_synchronously(readTool.handler(ctxFor(tools, readArgs)));
    const auto readMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - readBegin).count();
    std::cout
        << "===== diary_read " << citedId.toStdString() << " (" << readMs << " ms whole tool call) =====\n"
        << read.toStdString() << "\n"
        << std::endl;

    EXPECT_TRUE(grep.contains("notes_matched=")) << "result = " << grep;
    EXPECT_TRUE(read.contains("часть дайджеста:")) << "result = " << read;

    // the same two terms standing in different lines of one entry of the runtime vault: the passage covers them
    // over its lines
    const auto grepBegin2 = std::chrono::steady_clock::now();
    const auto grep2 = util::await_synchronously(grepTool.handler(ctxFor(tools, grepArgs)));
    const auto grep2Ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - grepBegin2).count();
    std::cout << "===== diary_grep all_of=\"" << terms[0].toStdString() << ", " << terms[1].toStdString()
              << "\" (the terms in different lines of one entry; " << grep2Ms << " ms whole tool call) =====\n"
              << grep2.toStdString() << "\n"
              << std::endl;
    EXPECT_TRUE(grep2.contains("notes_matched=")) << "result = " << grep2;
}

TEST(SearchAllRealRun, RecallExperimentBaseline) {
    const auto* vault = std::getenv("KUNI_RECALL_SNAPSHOT");
    const auto* input = std::getenv("KUNI_RECALL_MESSAGES");
    if (!vault || !input) {
        GTEST_SKIP() << "Set KUNI_RECALL_SNAPSHOT and KUNI_RECALL_MESSAGES to use the copied vault";
    }
    const auto read = [](const APath& path) {
        return AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(path)));
    };
    const auto messages = AJson::fromString(read(input));
    const auto workingMemoryPath = APath("working_memory.md");
    AString system;
    if (workingMemoryPath.isRegularFileExists()) {
        system = "<things_to_remember>\n" + read(workingMemoryPath) + "\n</things_to_remember>";
    }

    auto openAI = _new<OpenAIChatImpl>();
    Diary diary({ .diaryDir = APath(vault), .openAI = openAI });
    AJson::Array result;
    for (const auto& text : messages.asArray()) {
        DiaryInjection injection({ .diary = diary, .openAI = *openAI });
        IOpenAIChat::Session session { { .role = IOpenAIChat::Message::Role::USER, .content = text.asString() } };
        const auto cards = util::await_synchronously(injection.build(session, system));
        result << AJson(AJson::Object { { "message", text }, { "cards", cards } });
    }
    AFileOutputStream("native_cards.json") << AJson::toString(result);
}
