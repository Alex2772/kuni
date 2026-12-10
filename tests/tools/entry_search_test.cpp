//
// Tests for the entry_search tool: semantic search over the diary returning compact cards.
//

#include "tools/entry_search.h"
#include <Pages.h>
#include "../OpenAIMock.h"
#include "../common.h"
#include "AUI/Common/AByteBuffer.h"
#include "AUI/IO/AFileOutputStream.h"
#include "AUI/Thread/AAsyncHolder.h"
#include "AUI/Thread/AEventLoop.h"
#include "util/await_synchronously.h"

#include <gmock/gmock.h>

using namespace testing;

namespace {

APath makeDiaryDir(AStringView name) {
    auto dir = APath("test_data") / AString(name);
    if (dir.isDirectoryExists()) {
        dir.removeDirContentsRecursive();
    } else {
        dir.makeDirs();
    }
    return dir;
}

void saveEntry(Diary& diary, AString id, AString body, std::valarray<double> embedding = {}) {
    diary.save(Diary::EntryEx {
      .id = std::move(id),
      .metadata = {
        .embedding = std::move(embedding),
      },
      .freeformBody = std::move(body),
    });
}

/**
 * @brief The note name (the file name without `.md`) a digest cites a saved entry by.
 */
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

int countOccurrences(AStringView haystack, AStringView needle) {
    int count = 0;
    for (auto pos = haystack.find(needle); pos != AString::NPOS; pos = haystack.find(needle, pos + needle.length())) {
        ++count;
    }
    return count;
}
}   // namespace

TEST(EntrySearchTest, ToolMetadata) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_search_diary"), .openAI = openAI});
    auto tool = tools::entrySearch(diary);

    EXPECT_EQ(tool.name, "entry_search");
    EXPECT_FALSE(tool.description.empty());
    EXPECT_TRUE(tool.parameters.required.contains("query"));
    EXPECT_TRUE(tool.parameters.required.contains("max_results"));
    ASSERT_TRUE(tool.parameters.properties.contains("max_results"));
    EXPECT_TRUE(tool.parameters.properties.at("max_results").nullable);
}

TEST(EntrySearchTest, ReturnsCardsWithIdRelatednessAndReadStats) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1738000001", "Anna went to the gym with Lara", std::valarray<double> { 1.0, 0.0, 0.0 });
    saveEntry(diary, "1738000002", "Anna likes the park near the gym", std::valarray<double> { 0.0, 1.0, 0.0 });
    saveEntry(diary, "1738000003", "Kuni wrote a song about Anna and the gym", std::valarray<double> { 0.0, 0.0, 1.0 });

    // the embedding of the lookup text; entries already carry size-3 embeddings, so no embedding
    // is generated for them.
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"query", "Anna gym"},
                                                                            {"max_results", AJson() /* null = default */},
                                                                          })));

    EXPECT_TRUE(result.contains("<diary_search shown=\"3\">")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=1738000001")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=1738000002")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=1738000003")) << "result = " << result;
    EXPECT_TRUE(result.contains("relatedness=")) << "result = " << result;
    EXPECT_TRUE(result.contains("never read")) << "result = " << result;
    // excerpt of the body start.
    EXPECT_TRUE(result.contains("Anna went to the gym")) << "result = " << result;
    // the closest entry (embedding {1,0,0} + all query keywords) goes first.
    EXPECT_LT(result.find("id=1738000001"), result.find("id=1738000002")) << "result = " << result;

    // search must not touch usage counters.
    Diary verify({.diaryDir = diaryDir, .openAI = openAI});
    for (const auto& entry : verify.list()) {
        EXPECT_EQ(entry.metadata.usageCount, 0) << "entry " << entry.id;
    }
}

TEST(EntrySearchTest, PageNamedByTheQueryComesFirst) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1738000001", "Anna went to the gym with Lara", std::valarray<double> { 1.0, 0.0, 0.0 });
    diary.pages().save(Pages::Page { .title = "Anna", .note = "Gym buddy, Tuesdays." });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    // the query names the page: the page comes before the cards
    const auto withPage = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
        {"query", "Anna gym"},
        {"max_results", AJson() /* null = default */},
    })));
    EXPECT_TRUE(withPage.startsWith("<page title=\"Anna\"")) << withPage;
    EXPECT_TRUE(withPage.contains("Gym buddy, Tuesdays.")) << withPage;
    EXPECT_LT(withPage.find("</page>"), withPage.find("<diary_search")) << withPage;

    // the query names nobody: cards only
    const auto withoutPage = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
        {"query", "салатик"},
        {"max_results", AJson() /* null = default */},
    })));
    EXPECT_FALSE(withoutPage.contains("<page")) << withoutPage;
}

TEST(EntrySearchTest, PassesMaxResultsThroughAndClamps) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    for (int i = 0; i < 3; ++i) {
        saveEntry(diary, "173800001{}_test"_format(i), "Anna went to the gym with Lara", std::valarray<double> { 1.0, 0.0, 0.0 });
    }

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto run = [&](AJson maxResults) {
        return util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                 {"query", "Anna gym"},
                                                                 {"max_results", maxResults},
                                                               })));
    };

    auto maxResults1 = run(AJson(1));
    EXPECT_TRUE(maxResults1.contains("shown=\"1\"")) << "result = " << maxResults1;
    EXPECT_EQ(countOccurrences(maxResults1, "id=173800001"), 1) << "result = " << maxResults1;

    // 0 clamps to 1.
    auto zeroClamped = run(AJson(0));
    EXPECT_TRUE(zeroClamped.contains("shown=\"1\"")) << "result = " << zeroClamped;

    // 100 clamps to 30; all 3 entries are returned.
    auto hugeClamped = run(AJson(100));
    EXPECT_TRUE(hugeClamped.contains("shown=\"3\"")) << "result = " << hugeClamped;
}

TEST(EntrySearchTest, EmptyResultMessage) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_search_diary"), .openAI = openAI});

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"query", "totally unknown topic"},
                                                                            {"max_results", AJson()},
                                                                          })));
    EXPECT_TRUE(result.contains("No diary entries")) << "result = " << result;
}

// =====================================================================
// Digests: the pyramid's brief view, between the page and the cards
// =====================================================================

namespace {

void writeDigest(const APath& diaryDir, AStringView fileStem, AStringView text) {
    auto digestsDir = diaryDir / "digests";
    digestsDir.makeDirs();
    AFileOutputStream(digestsDir / "{}.md"_format(AString(fileStem))) << AString(text);
}

}   // namespace

TEST(EntrySearchTest, DigestsBetweenPageAndCards) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_digests_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1738000001", "Anna went to the gym with Lara", std::valarray<double> { 1.0, 0.0, 0.0 });
    saveEntry(diary, "1738000002", "Anna likes the park near the gym", std::valarray<double> { 0.0, 1.0, 0.0 });
    diary.pages().save(Pages::Page { .title = "Anna", .note = "Gym buddy, Tuesdays." });
    // the second source does not resolve to a returned card, so the digest adds something
    writeDigest(diaryDir, "digest-L1-0001 Anna summary",
                "# Anna summary\nAnna was training hard this month.\n"
                "## Sources\n- [[{}]]\n- [[2025-06-01 00-00-00 Deleted]]\n"_format(noteNameOf(diary, "1738000001")));

    // the query text is embedded once and the same vector drives both the entry scoring and the digest section.
    // The digest note itself is embedded lazily on its first use.
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](IOpenAIChat::Params, AString input) {
        if (input.contains("summary")) {
            return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
        }
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    }));

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"query", "Anna gym"},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.contains("<memory_digests shown=\"1\">")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=digest-L1-0001")) << "result = " << result;
    EXPECT_TRUE(result.contains("(open with #digest_read)")) << "result = " << result;

    // page -> digests -> cards. The page block ends with </entries_attached> when the page has
    // attached entries (both entries mention Anna), otherwise with </page>.
    const auto pageEnd =
        result.contains("</entries_attached>") ? result.find("</entries_attached>") : result.find("</page>");
    EXPECT_LT(pageEnd, result.find("<memory_digests")) << "result = " << result;
    EXPECT_LT(result.find("<memory_digests"), result.find("<diary_search")) << "result = " << result;
}

TEST(EntrySearchTest, DigestCoveredByCardsIsSkipped) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_digests_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1738000001", "Anna went to the gym with Lara", std::valarray<double> { 1.0, 0.0, 0.0 });
    saveEntry(diary, "1738000002", "Anna likes the park near the gym", std::valarray<double> { 1.0, 0.0, 0.0 });
    // every source is among the returned cards: the digest would add nothing
    writeDigest(diaryDir, "digest-L1-0001 Anna summary",
                "# Anna summary\nAnna was training hard this month.\n"
                "## Sources\n- [[{}]]\n- [[{}]]\n"_format(noteNameOf(diary, "1738000001"),
                                                          noteNameOf(diary, "1738000002")));

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](IOpenAIChat::Params, AString input) {
        if (input.contains("summary")) {
            return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
        }
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    }));

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"query", "Anna gym"},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_FALSE(result.contains("<memory_digests")) << "result = " << result;
    EXPECT_FALSE(result.contains("digest-L1-0001")) << "result = " << result;
    // the cards are still there
    EXPECT_TRUE(result.contains("id=1738000001")) << "result = " << result;
}

TEST(EntrySearchTest, DigestCoveredThroughLooseSourceNamesIsSkipped) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_digests_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1738000001", "Anna went to the gym with Lara", std::valarray<double> { 1.0, 0.0, 0.0 });
    saveEntry(diary, "1738000002", "Anna likes the park near the gym", std::valarray<double> { 1.0, 0.0, 0.0 });
    // the same sources cited in another case and with doubled spaces (the note names still resolve to the same
    // entries), plus an entity link in the text: neither blocks the digest from being covered
    writeDigest(diaryDir, "digest-L1-0001 Anna summary",
                "# Anna summary\nAnna was training hard in [[Prague]] this month.\n"
                "## Sources\n- [[{}]]\n- [[{}]]\n"_format(noteNameOf(diary, "1738000001").uppercase(),
                                                          noteNameOf(diary, "1738000002").replacedAll(" ", "  ")));

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](IOpenAIChat::Params, AString input) {
        if (input.contains("summary")) {
            return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
        }
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    }));

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"query", "Anna gym"},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_FALSE(result.contains("<memory_digests")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=1738000001")) << "result = " << result;
}

TEST(EntrySearchTest, DigestCardCountsSourcesWithoutEntityLinks) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_digests_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1738000001", "Anna went to the gym with Lara", std::valarray<double> { 1.0, 0.0, 0.0 });
    saveEntry(diary, "1738000002", "Anna likes the park near the gym", std::valarray<double> { 1.0, 0.0, 0.0 });
    // two entry sources and five entity links ([[Anna]], [[Prague]], [[Lara]], [[Annochka]] of the text,
    // [[Zoo]] of the Sources section; [[Prague]] repeats and stays one link): the card counts the sources only.
    // One card is requested, so the second cited entry is not among the returned cards and the digest is not
    // covered - it is listed
    writeDigest(diaryDir, "digest-L1-0001 Anna summary",
                "# Anna summary\n"
                "[[Anna]] trained in [[Prague]]; [[Lara]] told [[Annochka]].\n"
                "## Sources\n"
                "- [[{}]]\n"
                "- [[{}]]\n"
                "- [[Prague]]\n"
                "- [[Zoo]]\n"_format(noteNameOf(diary, "1738000001"), noteNameOf(diary, "1738000002")));

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](IOpenAIChat::Params, AString) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    }));

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"query", "Anna gym"},
                                                                            {"max_results", 1},
                                                                          })));

    EXPECT_TRUE(result.contains("<memory_digests shown=\"1\">")) << "result = " << result;
    EXPECT_TRUE(result.contains("sources=2")) << "result = " << result;
    EXPECT_FALSE(result.contains("sources=7")) << "result = " << result;
}

TEST(EntrySearchTest, UnrelatedDigestIsNotShown) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_digests_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1738000001", "Anna went to the gym with Lara", std::valarray<double> { 1.0, 0.0, 0.0 });
    // an embedding far from the query: the digest is below the same relatedness bar as the entries
    writeDigest(diaryDir, "digest-L1-0001 Unrelated summary",
                "# Unrelated\nSomething else entirely.\n## Sources\n- [[2025-06-01 00-00-00 Deleted]]\n");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](IOpenAIChat::Params, AString input) {
        if (input.contains("Something else")) {
            return AFuture<std::valarray<double>>(std::valarray<double> { 0.0, 0.0, 1.0 });
        }
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    }));

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"query", "Anna gym"},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_FALSE(result.contains("<memory_digests")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=1738000001")) << "result = " << result;
}

TEST(EntrySearchTest, QueryIsEmbeddedExactlyOncePerSearch) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_single_embed_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1738000001", "Anna went to the gym with Lara", std::valarray<double> { 1.0, 0.0, 0.0 });
    writeDigest(diaryDir, "digest-L1-0001 Anna summary",
                "# Anna summary\nAnna was training hard this month.\n## Sources\n- [[2025-06-01 00-00-00 Deleted]]\n");

    int queryEmbeds = 0;
    int digestEmbeds = 0;
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .WillRepeatedly(Invoke([&](IOpenAIChat::Params, AString input) {
            if (input.contains("summary")) {
                ++digestEmbeds;
            } else {
                ++queryEmbeds;
            }
            return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 1.0, 0.0, 0.0 });
        }));

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto run = [&] {
        return util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                         {"query", "Anna gym"},
                                                                         {"max_results", AJson()},
                                                                       })));
    };

    // the first search: the query is embedded once, the digest is embedded lazily once
    auto first = run();
    EXPECT_TRUE(first.contains("<memory_digests shown=\"1\">")) << "result = " << first;
    EXPECT_EQ(queryEmbeds, 1);
    EXPECT_EQ(digestEmbeds, 1);

    // the second search over the unchanged folder: the query again, and nothing else - the digest vector and the
    // listing are in the cache
    auto second = run();
    EXPECT_TRUE(second.contains("<memory_digests shown=\"1\">")) << "result = " << second;
    EXPECT_EQ(queryEmbeds, 2);
    EXPECT_EQ(digestEmbeds, 1);
}
