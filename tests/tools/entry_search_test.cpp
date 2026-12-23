//
// Tests for the entry_search tool: semantic search over the diary returning search-engine hit cards - a
// `## [[name]]` heading, the attribute line and the passage of the entry that matches the query's words.
//

#include "tools/entry_common.h"
#include "tools/entry_search.h"
#include <Pages.h>
#include "../OpenAIMock.h"
#include "../common.h"
#include "config.h"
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

void saveEntry(Diary& diary,
               AString id,
               AString body,
               std::valarray<double> embedding = {},
               AVector<std::int64_t> users = {}) {
    diary.save(Diary::EntryEx {
      .id = std::move(id),
      .metadata = {
        .embedding = std::move(embedding),
      },
      .users = std::move(users),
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
      .temporaryContext = emptySession(),
      .allToolCalls = noToolCalls(),
    };
}

int countOccurrences(AStringView haystack, AStringView needle) {
    int count = 0;
    for (auto pos = haystack.find(needle); pos != AString::NPOS; pos = haystack.find(needle, pos + needle.length())) {
        ++count;
    }
    return count;
}

/**
 * @brief The whole line carrying `needle`, for per-card assertions.
 */
AString lineAround(AStringView haystack, AStringView needle) {
    auto pos = haystack.find(needle);
    EXPECT_NE(pos, AStringView::NPOS) << "no line carrying " << needle << " in:\n" << haystack;
    if (pos == AStringView::NPOS) {
        return {};
    }
    auto end = haystack.find('\n', pos);
    return AString(haystack.substr(pos, end - pos));
}

/**
 * @brief The passage of the card whose attribute line carries `id`: the lines between the attribute line and
 *        the blank line that closes the card.
 */
AString passageAfterAttrLine(AStringView result, AStringView id) {
    const auto needle = "id={}"_format(AString(id));
    const auto attrStart = result.find(needle);
    EXPECT_NE(attrStart, AStringView::NPOS) << "no card with " << needle << " in:\n" << result;
    if (attrStart == AStringView::NPOS) {
        return {};
    }
    const auto attrEnd = result.find('\n', attrStart);
    const auto passageEnd = result.find("\n\n", attrEnd);
    EXPECT_NE(passageEnd, AStringView::NPOS) << "no passage after " << needle << " in:\n" << result;
    if (passageEnd == AStringView::NPOS) {
        return {};
    }
    return AString(result.substr(attrEnd + 1, passageEnd - attrEnd - 1));
}

/**
 * @brief Sets misc.search_card_lines / misc.search_card_chars for the scope of the object: config() is a
 *        process-wide singleton shared by all suites, so the previous values are restored when the guard dies.
 */
struct CardBudgetGuard {
    CardBudgetGuard(int lines, int chars) : savedLines(config().searchCardLines), savedChars(config().searchCardChars) {
        auto& cfg = const_cast<Config&>(config());
        cfg.searchCardLines = lines;
        cfg.searchCardChars = chars;
    }
    ~CardBudgetGuard() {
        auto& cfg = const_cast<Config&>(config());
        cfg.searchCardLines = savedLines;
        cfg.searchCardChars = savedChars;
    }
    int savedLines;
    int savedChars;
};

/**
 * @brief Sets misc.search_page_head_chars for the scope of the object: config() is a process-wide singleton
 *        shared by all suites, so the previous value is restored when the guard dies.
 */
struct PageHeadCharsGuard {
    explicit PageHeadCharsGuard(int chars) : saved(config().searchPageHeadChars) {
        const_cast<Config&>(config()).searchPageHeadChars = chars;
    }
    ~PageHeadCharsGuard() { const_cast<Config&>(config()).searchPageHeadChars = saved; }
    int saved;
};

/**
 * @brief Sets misc.search_page_tail_cards for the scope of the object: config() is a process-wide singleton
 *        shared by all suites, so the previous value is restored when the guard dies.
 */
struct TailCardsGuard {
    explicit TailCardsGuard(int cards) : saved(config().searchPageTailCards) {
        const_cast<Config&>(config()).searchPageTailCards = cards;
    }
    ~TailCardsGuard() { const_cast<Config&>(config()).searchPageTailCards = saved; }
    int saved;
};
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
    // the passage around the query's words, the words in bold.
    EXPECT_TRUE(result.contains("**Anna** went to the **gym** with Lara")) << "result = " << result;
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
    EXPECT_TRUE(result.contains("(open with #diary_read)")) << "result = " << result;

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

// =====================================================================
// Pages: the query decides what is shown — the page head (note + links,
// no attached block), then annotated cards, then per page the rest.
// =====================================================================

TEST(EntrySearchTest, PageCardComesWithoutAttachedEntriesBlock) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_pages_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    // two entries a diary_read would print as attached (they mention the page title)
    saveEntry(diary, "1739000001", "Лиса опять кормила хорька соседей", std::valarray<double> { 1.0, 0.0, 0.0 });
    saveEntry(diary, "1739000002", "Лиса вывесила объявление о ремонте", std::valarray<double> { 1.0, 0.2, 0.0 });
    diary.pages().save(Pages::Page { .title = "Лиса", .properties = { Pages::Property { .key = "id", .value = "123456789" } }, .note = "Соседка сверху. См. [[Белка]]." });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"query", "Лиса"},
                                                                            {"max_results", AJson()},
                                                                          })));

    // the page head: the note and the resolved links
    EXPECT_TRUE(result.startsWith("<page title=\"Лиса\" id=\"123456789\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("Соседка сверху.")) << "result = " << result;
    EXPECT_TRUE(result.contains("[[Белка]] -> stub")) << "result = " << result;

    // the newest-first attached block belongs to #diary_read; entry_search does not print it
    EXPECT_FALSE(result.contains("<entries_attached")) << "result = " << result;
    EXPECT_LT(result.find("</page>"), result.find("<diary_search")) << "result = " << result;

    // the cards themselves are the answer to the query
    EXPECT_TRUE(result.contains("id=1739000001")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=1739000002")) << "result = " << result;
}

TEST(EntrySearchTest, CardsAreAnnotatedWithTheirPage) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_annotation_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    diary.pages().save(Pages::Page { .title = "Лиса",
                                     .aliases = AStringVector { "Пётр Смирнов", "FoxRunner" },
                                     .properties = { Pages::Property { .key = "id", .value = "123456789" } },
                                     .note = "Соседка сверху." });

    // attached by the validated users id, by an alias mention, and by the title mention
    saveEntry(diary, "1739000003", "Пётр Смирнов попросил передать ключи", std::valarray<double> { 1.0, 0.0, 0.0 },
              { 123456789 });
    saveEntry(diary, "1739000002", "FoxRunner опять кормила хорька соседей", std::valarray<double> { 1.0, 0.4, 0.0 });
    saveEntry(diary, "1739000001", "Лиса вывесила объявление о ремонте", std::valarray<double> { 1.0, 0.8, 0.0 });
    // attached to nobody: below the relatedness bar, out of the pool entirely
    saveEntry(diary, "1739000000", "Совершенно посторонняя запись про погоду", std::valarray<double> { 0.5, 1.0, 0.0 });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"query", "Лиса"},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(lineAround(result, "id=1739000003").contains("page=\"Лиса\"")) << "result = " << result;
    EXPECT_TRUE(lineAround(result, "id=1739000002").contains("page=\"Лиса\"")) << "result = " << result;
    EXPECT_TRUE(lineAround(result, "id=1739000001").contains("page=\"Лиса\"")) << "result = " << result;

    // the entry attached to nobody is not in the pool, so it is not printed at all
    EXPECT_FALSE(result.contains("id=1739000000")) << "result = " << result;

    // everything is already in the main list: no per-page section
    EXPECT_FALSE(result.contains("<page_entries")) << "result = " << result;
}

TEST(EntrySearchTest, CardAttachedToTwoPagesNamesBoth) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_two_pages_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    // the person and the chat she haunts: the query names both pages
    diary.pages().save(Pages::Page { .title = "Лиса",
                                     .aliases = AStringVector { "Пётр Смирнов", "FoxRunner" },
                                     .properties = { Pages::Property { .key = "id", .value = "123456789" } },
                                     .note = "Соседка сверху." });
    diary.pages().save(Pages::Page { .title = "Лиса Хитрюга", .properties = { Pages::Property { .key = "id", .value = "987654321" } }, .note = "Чат, где она шалит." });

    saveEntry(diary, "1739000001", "Пётр Смирнов закинул в чат стикерпак", std::valarray<double> { 1.0, 0.0, 0.0 },
              { 123456789, 987654321 });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"query", "Лиса"},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.contains("<page title=\"Лиса\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("<page title=\"Лиса Хитрюга\"")) << "result = " << result;

    const auto cardLine = lineAround(result, "id=1739000001");
    EXPECT_NE(cardLine.find("page=\"Лиса\""), AString::NPOS) << "result = " << result;
    EXPECT_NE(cardLine.find("page=\"Лиса Хитрюга\""), AString::NPOS) << "result = " << result;

    // the card is in the main list, so neither page has anything left for a per-page section
    EXPECT_FALSE(result.contains("<page_entries")) << "result = " << result;
}

TEST(EntrySearchTest, PerPageBlockListsTheRestByRelevanceCappedAtTen) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_per_page_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    diary.pages().save(Pages::Page { .title = "Лиса", .properties = { Pages::Property { .key = "id", .value = "123456789" } }, .note = "Соседка сверху." });

    // thirteen entries attached to the page, each strictly less related than the previous one
    for (int i = 0; i < 13; ++i) {
        saveEntry(diary, "{}"_format(1739000000 + i), "Запись про соседку номер {}"_format(i),
                  std::valarray<double> { 1.0, 0.05 * i, 0.0 }, { 123456789 });
    }

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    // max_results=2: the main list holds the two best, the per-page section draws from the pool beyond it
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"query", "Лиса"},
                                                                            {"max_results", 2},
                                                                          })));

    EXPECT_TRUE(result.contains("<diary_search shown=\"2\">")) << "result = " << result;
    EXPECT_TRUE(lineAround(result, "id=1739000000").contains("relatedness=")) << "result = " << result;
    EXPECT_LT(result.find("id=1739000000"), result.find("</diary_search>")) << "result = " << result;
    EXPECT_LT(result.find("id=1739000001"), result.find("</diary_search>")) << "result = " << result;

    // the section header: the page, how many entries are attached in total, and that #diary_read shows the newest
    EXPECT_TRUE(result.contains("<page_entries page=\"Лиса\" attached=\"13\" shown=\"10\">")) << "result = " << result;
    EXPECT_TRUE(result.contains("the newest ones with #diary_read")) << "result = " << result;

    // the rest by relevance: the next ten of the pool, best first, capped at ten
    EXPECT_LT(result.find("</diary_search>"), result.find("id=1739000002")) << "result = " << result;
    EXPECT_LT(result.find("id=1739000002"), result.find("id=1739000003")) << "result = " << result;
    EXPECT_LT(result.find("id=1739000003"), result.find("id=1739000004")) << "result = " << result;
    // the section's cards carry no page annotation: they sit under the page's header
    EXPECT_EQ(lineAround(result, "id=1739000002").find("page="), AString::NPOS) << "result = " << result;

    // two attached entries did not fit beyond the cap: i=2..11 are shown, i=12 is not
    EXPECT_EQ(countOccurrences(result, "id=17390000"), 12) << "result = " << result;
    EXPECT_FALSE(result.contains("id=1739000012")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=1739000011")) << "result = " << result;
}

TEST(EntrySearchTest, PageWithNothingBeyondTheMainListPrintsNoBlock) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_no_rest_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    // two pages the query names: one has its only attached entry in the main list, the other has none at all
    diary.pages().save(Pages::Page { .title = "Лиса", .properties = { Pages::Property { .key = "id", .value = "123456789" } }, .note = "Соседка сверху." });
    diary.pages().save(Pages::Page { .title = "Незнакомец", .note = "Пока не представился." });

    saveEntry(diary, "1739000001", "Лиса попросила передать ключи", std::valarray<double> { 1.0, 0.0, 0.0 },
              { 123456789 });
    saveEntry(diary, "1739000000", "Совершенно посторонняя запись про погоду", std::valarray<double> { 1.0, 1.0, 0.0 });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"query", "Лиса и Незнакомец"},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.contains("<page title=\"Лиса\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("<page title=\"Незнакомец\"")) << "result = " << result;
    EXPECT_FALSE(result.contains("<page_entries")) << "result = " << result;
    EXPECT_TRUE(result.contains("<diary_search shown=\"2\">")) << "result = " << result;
}

TEST(EntrySearchTest, NoPageMatchedLeavesTheCardsUnannotated) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_no_page_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    // a page exists, but the query does not name it
    diary.pages().save(Pages::Page { .title = "Незнакомец", .note = "Пока не представился." });

    saveEntry(diary, "1738000001", "Anna went to the gym with Lara", std::valarray<double> { 1.0, 0.0, 0.0 });
    saveEntry(diary, "1738000002", "Anna likes the park near the gym", std::valarray<double> { 1.0, 0.4, 0.0 });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"query", "Anna gym"},
                                                                            {"max_results", AJson()},
                                                                          })));

    // no page matched: no page head, no page attribute, no per-page sections
    EXPECT_FALSE(result.contains("<page")) << "result = " << result;
    EXPECT_FALSE(result.contains("page=\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("<diary_search shown=\"2\">")) << "result = " << result;
    EXPECT_TRUE(lineAround(result, "id=1738000001").contains("relatedness=")) << "result = " << result;
}

TEST(EntrySearchTest, PageOrderFollowsInboundLinks) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_rank_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    // the listing is sorted by title: «Лиса» stands before «Лиса Хитрюга»; the chat page has the most notes
    // linking to it and must come first
    diary.pages().save(Pages::Page { .title = "Лиса",
                                      .properties = { Pages::Property { .key = "id", .value = "123456789" } },
                                      .note = "Соседка сверху." });
    diary.pages().save(Pages::Page { .title = "Лиса Хитрюга", .note = "Чат, где она шалит." });
    saveEntry(diary, "1739000001", "[[Лиса Хитрюга]] и ещё кто-то болтали до утра",
              std::valarray<double> { 1.0, 0.0, 0.0 });
    saveEntry(diary, "1739000002", "[[Лиса Хитрюга]] опять всех разыграла", std::valarray<double> { 1.0, 0.1, 0.0 });
    saveEntry(diary, "1739000003", "[[Лиса]] кормит хорька соседей", std::valarray<double> { 1.0, 0.2, 0.0 });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"query", "лис"},
                                                                            {"max_results", AJson()},
                                                                          })));

    const auto chatCard = result.find("<page title=\"Лиса Хитрюга\"");
    const auto personCard = result.find("<page title=\"Лиса\"");
    ASSERT_NE(chatCard, AString::NPOS) << "result = " << result;
    ASSERT_NE(personCard, AString::NPOS) << "result = " << result;
    EXPECT_LT(chatCard, personCard) << "result = " << result;
}

TEST(EntrySearchTest, CompactQueryFindsThePage) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_compact_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    diary.pages().save(Pages::Page { .title = "Лиса Хитрюга", .note = "Чат, где она шалит." });
    saveEntry(diary, "1739000001", "болтали в чате до утра", std::valarray<double> { 1.0, 0.0, 0.0 });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    // the run-together spelling names the page through the compact form alone
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"query", "лисахитрюга"},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.startsWith("<page title=\"Лиса Хитрюга\"")) << "result = " << result;
}

// =====================================================================
// Cards as search-engine hits: the heading carries the note name that
// #diary_read accepts, the attribute line keeps id=, relatedness= and
// page=, the passage is the place of the entry that matches the query's
// words - budgets on top, the beginning as the purely semantic fallback.
// =====================================================================

// A card of the main list: the heading is the note name (what #diary_read accepts), the attribute line under
// it keeps id=, relatedness= and the read stats on one line, and the passage is the content line that carries
// the query's words - not the beginning of the entry. A query word of one codepoint ("у") is no term, the way
// #entry_grep rejects a pattern that short.
TEST(EntrySearchTest, CardIsASearchEngineHitWithThePassageAroundTheQueryWords) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("entry_search_cards_diary"), .openAI = openAI });

    // a migrated note: the dated note name (the file name) is what #diary_read accepts, the body opens with
    // its bold title line, the fact stands in the middle
    saveEntry(
        diary,
        "1739000100",
        "**Мефодий и Прохор**\nМефодий и Прохор чинили забор у Лары.\nУтром Прохор уехал в город.",
        std::valarray<double> { 1.0, 0.0, 0.0 });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(
        tools,
        AJson::Object {
          { "query", "забор у Лары" },
          { "max_results", AJson() },
        })));

    EXPECT_TRUE(result.contains("<diary_search shown=\"1\">")) << "result = " << result;

    // the heading: the note name, exactly what #diary_read accepts
    const auto noteName = noteNameOf(diary, "1739000100");
    EXPECT_FALSE(noteName.empty());
    EXPECT_TRUE(result.contains("## [[{}]]"_format(noteName))) << "result = " << result;

    // the attribute line: id=, relatedness= and the read stats, one line, under the heading
    const auto attrLine = lineAround(result, "id=1739000100");
    EXPECT_NE(attrLine.find("relatedness="), AString::NPOS) << "result = " << result;
    EXPECT_NE(attrLine.find("never read"), AString::NPOS) << "result = " << result;
    EXPECT_LT(result.find("## [["), result.find("id=1739000100")) << "result = " << result;

    // the passage: the content line that carries the query's words, bolded - not the beginning of the entry
    EXPECT_EQ(passageAfterAttrLine(result, "1739000100"), "Мефодий и Прохор чинили **забор** у **Лары**.");
    // the purely semantic fallback would print the raw beginning; the words matched, so it did not fire
    EXPECT_FALSE(result.contains("**Мефодий и Прохор** Мефодий")) << "result = " << result;
}

// A purely semantic hit: none of the query's words occurs in the entry, so the passage falls back to the
// beginning of the entry - without saying anything about the fallback. No word matched, so nothing is bolded.
TEST(EntrySearchTest, PurelySemanticHitFallsBackToTheBeginning) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("entry_search_fallback_diary"), .openAI = openAI });

    saveEntry(diary, "1738000001", "Anna went to the gym with Lara", std::valarray<double> { 1.0, 0.0, 0.0 });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(
        tools,
        AJson::Object {
          { "query", "салатик" },
          { "max_results", AJson() },
        })));

    EXPECT_TRUE(result.contains("<diary_search shown=\"1\">")) << "result = " << result;
    EXPECT_EQ(passageAfterAttrLine(result, "1738000001"), "Anna went to the gym with Lara") << "result = " << result;
    EXPECT_FALSE(result.contains("**")) << "result = " << result;
}

// The budget of a main-list card: one line carrying three far-apart query words prints three windows of ~240
// codepoints each; the passage is cut to about 400 codepoints before the bolding, `…` where something was cut
// away, and what stands beyond the budget stays out of sight.
TEST(EntrySearchTest, MainCardPassageRespectsItsBudget) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("entry_search_budget_diary"), .openAI = openAI });

    AString filler;
    for (int i = 0; i < 62; ++i) {
        filler += "токен{} "_format(i);
    }
    saveEntry(
        diary,
        "1738000001",
        "Уса " + filler + "Белка " + filler + "Парк " + filler + "конец записи.",
        std::valarray<double> { 1.0, 0.0, 0.0 });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(
        tools,
        AJson::Object {
          { "query", "уса белка парк" },
          { "max_results", AJson() },
        })));

    const auto passage = passageAfterAttrLine(result, "1738000001");
    // the first window anchors on the rarest term; the second term made it into the budget, the third did not
    EXPECT_NE(passage.find("**Уса**"), AString::NPOS) << "passage = " << passage;
    EXPECT_NE(passage.find("**Белка**"), AString::NPOS) << "passage = " << passage;
    EXPECT_EQ(passage.find("**Парк**"), AString::NPOS) << "passage = " << passage;
    EXPECT_EQ(passage.find("конец записи"), AString::NPOS) << "passage = " << passage;
    // about 400 codepoints: the markup of the bolding sits on top of the budget
    const auto stripped = passage.replacedAll("**", "");
    EXPECT_LE(entry_tools::codepointLength(stripped), std::size_t(402)) << "passage = " << passage;
    EXPECT_GE(entry_tools::codepointLength(stripped), std::size_t(350)) << "passage = " << passage;
}

// A page's tail card: the same heading and attribute line as a card of the main list, but the passage is one
// line within about 200 codepoints.
TEST(EntrySearchTest, TailCardPassageIsOneLineWithinItsBudget) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_search_tail_diary");
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });

    diary.pages().save(Pages::Page {
      .title = "Лиса", .properties = { Pages::Property { .key = "id", .value = "123456789" } }, .note = "Соседка сверху." });

    // the one card of the main list
    saveEntry(diary, "1739000001", "Лиса в главной списке.", std::valarray<double> { 1.0, 0.0, 0.0 }, { 123456789 });
    // two lines carry the query's word: the tail card shows one line of the passage, not both
    saveEntry(
        diary, "1739000002", "Лиса постучала вечером.\nЛиса утром ушла по магазинам.", std::valarray<double> { 1.0, 0.1, 0.0 }, { 123456789 });
    // one long line: windowed around the word, then cut to the tail budget
    AString filler;
    for (int i = 0; i < 40; ++i) {
        filler += "токен{} "_format(i);
    }
    saveEntry(diary, "1739000003", "Лиса " + filler + "длинный хвост.", std::valarray<double> { 1.0, 0.2, 0.0 }, { 123456789 });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(
        tools,
        AJson::Object {
          { "query", "Лиса" },
          { "max_results", 1 },
        })));

    EXPECT_TRUE(result.contains("<page_entries page=\"Лиса\" attached=\"3\" shown=\"2\">")) << "result = " << result;

    // the tail cards carry the same heading and attribute line as the main list, no page attribute
    EXPECT_TRUE(result.contains("## [[{}]]"_format(noteNameOf(diary, "1739000002")))) << "result = " << result;
    const auto attr = lineAround(result, "id=1739000002");
    EXPECT_NE(attr.find("relatedness="), AString::NPOS) << "result = " << result;
    EXPECT_EQ(attr.find("page="), AString::NPOS) << "result = " << result;

    // one line of passage: the entry's other line stays out
    EXPECT_EQ(passageAfterAttrLine(result, "1739000002"), "**Лиса** утром ушла по магазинам.");

    // about 200 codepoints: the windowed line is cut, the tail of the line stays out of sight
    const auto longLine = passageAfterAttrLine(result, "1739000003");
    EXPECT_NE(longLine.find("**Лиса**"), AString::NPOS) << "result = " << result;
    EXPECT_EQ(longLine.find("хвост"), AString::NPOS) << "result = " << result;
    const auto stripped = longLine.replacedAll("**", "");
    EXPECT_LE(entry_tools::codepointLength(stripped), std::size_t(202)) << "passage = " << longLine;
    EXPECT_GE(entry_tools::codepointLength(stripped), std::size_t(150)) << "passage = " << longLine;
}

// =====================================================================
// misc.search_card_lines / misc.search_card_chars: the passage budget of a main-list card. The tail cards
// of a page's attached-entries section stay at their fixed one line / 200 codepoints whatever the knobs say.
// =====================================================================

// misc.search_card_lines: no line of the note carries every term of the three-word query, so the passage
// covers them line by line - all three at the default, two with the knob at 2, all three again with the knob
// at 0 (a value below 1 means the default).
TEST(EntrySearchTest, CardPassageLinesKnob) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("entry_search_card_lines_diary"), .openAI = openAI });

    // the first line is the note's title and carries no query term, so the three content lines stay in the
    // passage pool (a content line wins over the title line)
    saveEntry(
        diary, "1738000101", "**Дневник**\nПарк у дома.\nБелка на скамейке.\nХорёк у подъезда.", std::valarray<double> { 1.0, 0.0, 0.0 });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    const auto run = [&] {
        return util::await_synchronously(
            tool.handler(ctxFor(tools, AJson::Object { { "query", "парк белка хорёк" }, { "max_results", AJson() } })));
    };

    // the default of three lines
    EXPECT_EQ(
        passageAfterAttrLine(run(), "1738000101"), "**Парк** у дома.\n**Белка** на скамейке.\n**Хорёк** у подъезда.");

    {
        CardBudgetGuard guard(2, 400);
        EXPECT_EQ(passageAfterAttrLine(run(), "1738000101"), "**Парк** у дома.\n**Белка** на скамейке.");
    }
    {
        CardBudgetGuard guard(0, 400);
        EXPECT_EQ(
            passageAfterAttrLine(run(), "1738000101"),
            "**Парк** у дома.\n**Белка** на скамейке.\n**Хорёк** у подъезда.");
    }
}

// misc.search_card_chars: the card is cut to about the given codepoint count before the bolding, `…` where
// something was cut away - only the first fragment's window survives the budget of 160.
TEST(EntrySearchTest, CardPassageCharsKnob) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("entry_search_card_chars_diary"), .openAI = openAI });

    AString filler;
    for (int i = 0; i < 62; ++i) {
        filler += "токен{} "_format(i);
    }
    saveEntry(
        diary,
        "1738000102",
        "Уса " + filler + "Белка " + filler + "Парк " + filler + "конец записи.",
        std::valarray<double> { 1.0, 0.0, 0.0 });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    CardBudgetGuard guard(3, 160);
    auto result = util::await_synchronously(
        tool.handler(ctxFor(tools, AJson::Object { { "query", "уса белка парк" }, { "max_results", AJson() } })));

    const auto passage = passageAfterAttrLine(result, "1738000102");
    EXPECT_NE(passage.find("**Уса**"), AString::NPOS) << "passage = " << passage;
    EXPECT_EQ(passage.find("**Белка**"), AString::NPOS) << "passage = " << passage;
    EXPECT_EQ(passage.find("**Парк**"), AString::NPOS) << "passage = " << passage;
    EXPECT_EQ(passage.find("конец записи"), AString::NPOS) << "passage = " << passage;
    EXPECT_NE(passage.find("…"), AString::NPOS) << "passage = " << passage;
    const auto stripped = passage.replacedAll("**", "");
    EXPECT_LE(entry_tools::codepointLength(stripped), std::size_t(162)) << "passage = " << passage;
    EXPECT_GE(entry_tools::codepointLength(stripped), std::size_t(150)) << "passage = " << passage;
}

// A value of 0 falls back to the defaults for both knobs: three lines for the three-term note, the cut at
// about 400 codepoints for the long line - the same cards the budget tests assert at the defaults.
TEST(EntrySearchTest, CardBudgetZeroFallsBackToTheDefaults) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("entry_search_card_budget_zero_diary"), .openAI = openAI });

    // a title line without a query term again, so all three content lines stay in the passage pool
    saveEntry(
        diary, "1738000103", "**Дневник**\nУса у пруда.\nБелка на ветке.\nПарк за рекой.", std::valarray<double> { 1.0, 0.0, 0.0 });
    AString filler;
    for (int i = 0; i < 62; ++i) {
        filler += "токен{} "_format(i);
    }
    saveEntry(
        diary,
        "1738000104",
        "Уса " + filler + "Белка " + filler + "Парк " + filler + "конец записи.",
        std::valarray<double> { 1.0, 0.0, 0.0 });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    CardBudgetGuard guard(0, 0);
    auto result = util::await_synchronously(
        tool.handler(ctxFor(tools, AJson::Object { { "query", "уса белка парк" }, { "max_results", AJson() } })));

    // the lines knob at 0 means the default of three: every line of the three-term note is shown
    EXPECT_EQ(passageAfterAttrLine(result, "1738000103"), "**Уса** у пруда.\n**Белка** на ветке.\n**Парк** за рекой.");

    // the chars knob at 0 means the default of about 400: the same card the default budget asserts
    const auto passage = passageAfterAttrLine(result, "1738000104");
    EXPECT_NE(passage.find("**Уса**"), AString::NPOS) << "passage = " << passage;
    EXPECT_NE(passage.find("**Белка**"), AString::NPOS) << "passage = " << passage;
    EXPECT_EQ(passage.find("**Парк**"), AString::NPOS) << "passage = " << passage;
    EXPECT_EQ(passage.find("конец записи"), AString::NPOS) << "passage = " << passage;
    const auto stripped = passage.replacedAll("**", "");
    EXPECT_LE(entry_tools::codepointLength(stripped), std::size_t(402)) << "passage = " << passage;
    EXPECT_GE(entry_tools::codepointLength(stripped), std::size_t(350)) << "passage = " << passage;
}

// misc.search_page_head_chars: at the default 0 the page named by the query is the whole note (the <page>
// block, as before); at 600 it is a compact card - the heading, the aliases, the passage of the page's lines
// around the query's words within the budget and the (open with #diary_read) hint; a page whose text carries
// none of the query's words falls back to the beginning of its note.
TEST(EntrySearchTest, PageHeadAsACardWhenTheKnobSaysSo) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("entry_search_page_head_diary"), .openAI = openAI });

    AString filler;
    for (int i = 0; i < 62; ++i) {
        filler += "токен{} "_format(i);
    }
    diary.pages().save(Pages::Page {
      .title = "Лиса",
      .aliases = AStringVector { "Лисичка" },
      .note = "Уса " + filler + "Белка " + filler + "Парк " + filler + "конец записи.",
    });
    // a second page the query names, whose text carries none of the query's words
    diary.pages().save(Pages::Page { .title = "Незнакомец", .note = "Пока не представился." });
    // an entry so the pool is not empty and the cards follow the page cards
    saveEntry(diary, "1738000105", "Посторонняя запись про погоду.", std::valarray<double> { 1.0, 0.0, 0.0 });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    const auto run = [&] {
        // the query names both pages and carries all three words of the Лиса note, so its card passage holds
        // three windows (about 730 codepoints) and the 600 budget really cuts it
        return util::await_synchronously(tool.handler(ctxFor(
            tools,
            AJson::Object {
              { "query", "лиса уса белка парк незнакомец" },
              { "max_results", AJson() },
            })));
    };

    // at 0 the whole note, byte for byte the head block of today
    {
        PageHeadCharsGuard guard(0);
        const auto result = run();
        EXPECT_TRUE(result.contains("<page title=\"Лиса\"")) << "result = " << result;
        EXPECT_TRUE(result.contains("конец записи.")) << "result = " << result;
        EXPECT_FALSE(result.contains("(open with #diary_read)")) << "result = " << result;
        EXPECT_FALSE(result.contains("## [[Лиса]]")) << "result = " << result;
    }
    {
        PageHeadCharsGuard guard(600);
        const auto result = run();
        EXPECT_TRUE(result.contains("## [[Лиса]]")) << "result = " << result;
        EXPECT_TRUE(result.contains("aliases: Лисичка")) << "result = " << result;
        EXPECT_TRUE(result.contains("(open with #diary_read)")) << "result = " << result;
        EXPECT_FALSE(result.contains("<page title=\"Лиса\"")) << "result = " << result;
        EXPECT_FALSE(result.contains("конец записи.")) << "result = " << result;

        // the passage is cut at the budget, the query words in it bolded
        const auto start = result.find("aliases: Лисичка\n");
        ASSERT_NE(start, AString::NPOS) << "result = " << result;
        const auto passageStart = start + AString("aliases: Лисичка\n").size();
        const auto passageEnd = result.find("\n(open with #diary_read)", passageStart);
        ASSERT_NE(passageEnd, AString::NPOS) << "result = " << result;
        const auto passage = result.substr(passageStart, passageEnd - passageStart);
        EXPECT_NE(passage.find("**Уса**"), AString::NPOS) << "passage = " << passage;
        const auto stripped = passage.replacedAll("**", "");
        EXPECT_LE(entry_tools::codepointLength(stripped), std::size_t(602)) << "passage = " << passage;
        EXPECT_GE(entry_tools::codepointLength(stripped), std::size_t(500)) << "passage = " << passage;
    }
    // the page whose text carries none of the query's words: the beginning of its note, nothing bolded
    {
        PageHeadCharsGuard guard(600);
        const auto result = run();
        EXPECT_TRUE(result.contains("## [[Незнакомец]]")) << "result = " << result;
        EXPECT_TRUE(result.contains("Пока не представился.")) << "result = " << result;
    }
}

// misc.search_page_tail_cards: a negative value means the default of 10 tail cards, 2 lists two of the page's
// remaining attached entries, 0 lists none - no per-page section at all.
TEST(EntrySearchTest, PageTailCardsKnob) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("entry_search_tail_cards_diary"), .openAI = openAI });

    diary.pages().save(Pages::Page {
      .title = "Лиса",
      .properties = { Pages::Property { .key = "id", .value = "123456789" } },
      .note = "Соседка сверху.",
    });
    for (int i = 0; i < 13; ++i) {
        saveEntry(
            diary,
            "{}"_format(1739000000 + i),
            "Запись про соседку номер {}"_format(i),
            std::valarray<double> { 1.0, 0.05 * i, 0.0 },
            { 123456789 });
    }

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    const auto run = [&] {
        return util::await_synchronously(
            tool.handler(ctxFor(tools, AJson::Object { { "query", "Лиса" }, { "max_results", 2 } })));
    };

    // a negative value means the default of ten, the shape the existing cap test asserts
    {
        TailCardsGuard guard(-1);
        const auto result = run();
        EXPECT_TRUE(result.contains("<page_entries page=\"Лиса\" attached=\"13\" shown=\"10\">")) << "result = " << result;
        EXPECT_EQ(countOccurrences(result, "id=17390000"), 12) << "result = " << result;
    }
    // two tail cards: the next two of the pool, best first
    {
        TailCardsGuard guard(2);
        const auto result = run();
        EXPECT_TRUE(result.contains("<page_entries page=\"Лиса\" attached=\"13\" shown=\"2\">")) << "result = " << result;
        EXPECT_LT(result.find("id=1739000002"), result.find("id=1739000003")) << "result = " << result;
        EXPECT_FALSE(result.contains("id=1739000004")) << "result = " << result;
    }
    // zero: no per-page section at all
    {
        TailCardsGuard guard(0);
        const auto result = run();
        EXPECT_TRUE(result.contains("<diary_search shown=\"2\">")) << "result = " << result;
        EXPECT_FALSE(result.contains("<page_entries")) << "result = " << result;
    }
}

namespace {

    // =====================================================================
    // misc.tools_dedup, rule 3 for the card lists: a card of a note an earlier read already put into the context
    // is the heading plus one reference line - no attribute line, no passage.
    // =====================================================================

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

    OpenAITools::Ctx ctxIn(OpenAITools& tools, AJson args, const IOpenAIChat::Session& context) {
        return OpenAITools::Ctx {
          .tools = tools,
          .args = std::move(args),
          .temporaryContext = context,
          .allToolCalls = noToolCalls(),
        };
    }

    TEST(EntrySearchTest, DedupOnCollapsesTheCardOfAnOpenedNote) {
        auto openAI = _new<OpenAIMock>();
        auto diaryDir = makeDiaryDir("entry_search_dedup_diary");
        Diary diary({.diaryDir = diaryDir, .openAI = openAI});

        saveEntry(diary, "1739000000", "Лиса поставила полку для специй", std::valarray<double> { 1.0, 0.0, 0.0 });
        saveEntry(diary, "1739000001", "Лиса и хорёк спят на той полке", std::valarray<double> { 1.0, 0.05, 0.0 });

        EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
            return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
        });

        // the context holds 1739000000 opened by its id
        const auto context = contextWithRead(
            R"({"note": "1739000000"})",
            "<diary_entry id=\"1739000000\">\nЛиса поставила полку для специй\n</diary_entry>");

        auto tool = tools::entrySearch(diary);
        OpenAITools tools {};
        ToolsDedupGuard on(true);

        // the main list: the opened note collapses, the other card stays full. The heading carries the note
        // name (the file stem the diary derives), not the raw id.
        const auto name0 = noteNameOf(diary, "1739000000");
        ASSERT_FALSE(name0.empty());
        auto result = util::await_synchronously(
            tool.handler(ctxIn(tools, AJson::Object { {"query", "Лиса полка"}, {"max_results", AJson()} }, context)));

        EXPECT_TRUE(result.contains("## [[" + name0 + "]]\n(already in the context above)")) << "result = " << result;
        EXPECT_FALSE(result.contains("id=1739000000")) << "result = " << result;
        EXPECT_FALSE(result.contains("поставила **полку**")) << "result = " << result;
        EXPECT_TRUE(result.contains("id=1739000001")) << "result = " << result;
        // the counts are untouched: the card is compressed, not dropped
        EXPECT_TRUE(result.contains("<diary_search shown=\"2\">")) << "result = " << result;
    }

    TEST(EntrySearchTest, DedupOnCollapsesATailCardOfAnOpenedNote) {
        auto openAI = _new<OpenAIMock>();
        auto diaryDir = makeDiaryDir("entry_search_dedup_diary");
        Diary diary({.diaryDir = diaryDir, .openAI = openAI});

        diary.pages().save(Pages::Page { .title = "Лиса", .properties = { Pages::Property { .key = "id", .value = "123456789" } }, .note = "Соседка сверху." });
        saveEntry(diary, "1739000000", "Лиса поставила полку для специй", std::valarray<double> { 1.0, 0.0, 0.0 },
                  { 123456789 });
        saveEntry(diary, "1739000001", "Лиса и хорёк спят на той полке", std::valarray<double> { 1.0, 0.05, 0.0 },
                  { 123456789 });

        EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
            return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
        });

        // the context holds 1739000001 opened by its id; max_results=1 leaves it to the per-page section
        const auto context = contextWithRead(
            R"({"note": "1739000001"})",
            "<diary_entry id=\"1739000001\">\nЛиса и хорёк спят на той полке\n</diary_entry>");

        auto tool = tools::entrySearch(diary);
        OpenAITools tools {};
        ToolsDedupGuard on(true);

        auto result = util::await_synchronously(
            tool.handler(ctxIn(tools, AJson::Object { {"query", "Лиса полка"}, {"max_results", 1} }, context)));

        // the main card runs normally
        EXPECT_TRUE(result.contains("id=1739000000")) << "result = " << result;
        // the tail card of the opened note collapses (the heading carries the note name, not the raw id)
        const auto name1 = noteNameOf(diary, "1739000001");
        ASSERT_FALSE(name1.empty());
        EXPECT_TRUE(result.contains("<page_entries page=\"Лиса\" attached=\"2\" shown=\"1\">"))
            << "result = " << result;
        EXPECT_TRUE(result.contains("## [[" + name1 + "]]\n(already in the context above)")) << "result = " << result;
        EXPECT_FALSE(result.contains("id=1739000001")) << "result = " << result;
    }

}   // namespace
