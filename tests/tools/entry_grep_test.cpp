//
// Tests for the entry_grep tool: case-insensitive substring search over every note of the vault (entries, digests,
// pages), ranked by inbound links.
//

#include "tools/entry_grep.h"
#include <PageView.h>

#include "../OpenAIMock.h"
#include "../common.h"
#include "AUI/Thread/AAsyncHolder.h"
#include "AUI/Thread/AEventLoop.h"
#include "util/await_synchronously.h"

#include <AUI/IO/AFileOutputStream.h>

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

void saveEntry(Diary& diary, AString id, AString text) {
    // plain entry without a metadata header - grep works over the body only.
    diary.save(Diary::Entry {
      .id = std::move(id),
      .text = std::move(text),
    });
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

int countOccurrences(AStringView haystack, AStringView needle) {
    int count = 0;
    for (auto pos = haystack.find(needle); pos != AString::NPOS; pos = haystack.find(needle, pos + needle.length())) {
        ++count;
    }
    return count;
}
}   // namespace

TEST(EntryGrepTest, ToolMetadata) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});
    auto tool = tools::entryGrep(diary);

    EXPECT_EQ(tool.name, "entry_grep");
    EXPECT_FALSE(tool.description.empty());
    EXPECT_TRUE(tool.parameters.required.contains("pattern"));
    EXPECT_TRUE(tool.parameters.required.contains("all_of"));
    EXPECT_TRUE(tool.parameters.required.contains("any_of"));
    EXPECT_TRUE(tool.parameters.required.contains("max_results"));
    ASSERT_TRUE(tool.parameters.properties.contains("max_results"));
    EXPECT_TRUE(tool.parameters.properties.at("max_results").nullable);
    ASSERT_TRUE(tool.parameters.properties.contains("pattern"));
    EXPECT_TRUE(tool.parameters.properties.at("pattern").nullable);
    ASSERT_TRUE(tool.parameters.properties.contains("all_of"));
    EXPECT_TRUE(tool.parameters.properties.at("all_of").nullable);
    EXPECT_NE(tool.parameters.properties.at("all_of").items, nullptr);
    ASSERT_TRUE(tool.parameters.properties.contains("any_of"));
    EXPECT_TRUE(tool.parameters.properties.at("any_of").nullable);
    EXPECT_NE(tool.parameters.properties.at("any_of").items, nullptr);
}

TEST(EntryGrepTest, CaseInsensitiveLatinAndCyrillicWithCountsAndSort) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк. Парк был пуст.\nВечером вернулись в парк.");
    saveEntry(diary, "2000", "The park was quiet.\nA PARK sign nearby.");
    saveEntry(diary, "3000", "Ничего примечательного не случилось.");

    // grep never consults the embedding model.
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    // Cyrillic pattern in upper case folds onto парк/Парк/парк.
    auto cyrillicResult = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                             {"pattern", "ПАРК"},
                                                                             {"max_results", AJson()},
                                                                           })));

    EXPECT_TRUE(cyrillicResult.contains("notes_matched=\"1\"")) << "result = " << cyrillicResult;
    EXPECT_TRUE(cyrillicResult.contains("entry id=1000")) << "result = " << cyrillicResult;
    EXPECT_FALSE(cyrillicResult.contains("id=2000")) << "result = " << cyrillicResult;
    EXPECT_FALSE(cyrillicResult.contains("id=3000")) << "result = " << cyrillicResult;
    // first matching line, from the original (not folded) text.
    EXPECT_TRUE(cyrillicResult.contains("Мы пошли в парк. Парк был пуст.")) << "result = " << cyrillicResult;

    // Latin pattern in lower case folds onto park/PARK.
    auto latinResult = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                          {"pattern", "park"},
                                                                          {"max_results", AJson()},
                                                                        })));
    EXPECT_TRUE(latinResult.contains("notes_matched=\"1\"")) << "result = " << latinResult;
    EXPECT_TRUE(latinResult.contains("entry id=2000")) << "result = " << latinResult;
    EXPECT_TRUE(latinResult.contains("The park was quiet.")) << "result = " << latinResult;
}

// The search-engine ranking: hits are ordered by inbound links first; the newest-first tie-break stands behind
// it. (Was SortsByMatchCountDescending: the match count left the ranking in favour of inbound links.)
TEST(EntryGrepTest, SortsByInboundLinksThenNewest) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Раз про парк.\nДва про парк.\nТри про парк.");
    saveEntry(diary, "2000", "Парк снова.\nИ парк опять.");
    // three notes link [[1000]], one links [[2000]]: the entry id doubles as the note name
    saveEntry(diary, "3000", "[[1000]] был там дважды.");
    saveEntry(diary, "4000", "[[1000]] и [[2000]] вместе.");
    saveEntry(diary, "5000", "[[1000]] снова.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "парк"} })));

    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("entry id=1000 links=3")) << "result = " << result;
    EXPECT_TRUE(result.contains("entry id=2000 links=1")) << "result = " << result;
    EXPECT_LT(result.find("id=1000"), result.find("id=2000")) << "result = " << result;
}

TEST(EntryGrepTest, FoldsYo) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "4000", "Три ёлки у подъезда.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "ЁЛКИ"} })));

    EXPECT_TRUE(result.contains("notes_matched=\"1\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("entry id=4000")) << "result = " << result;
    EXPECT_TRUE(result.contains("Три ёлки у подъезда.")) << "result = " << result;
}

TEST(EntryGrepTest, ClampsMaxResults) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк. Парк был пуст.");
    saveEntry(diary, "2000", "The park was quiet.");
    saveEntry(diary, "2100", "Another park photo.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", "park"},
                                                                            {"max_results", 1},
                                                                          })));

    // total counts all matching notes even though only one hit is listed.
    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("shown=\"1\"")) << "result = " << result;
    EXPECT_EQ(countOccurrences(result, "id="), 1) << "result = " << result;
}

TEST(EntryGrepTest, TrimsLongLine) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "5000", AString(300, 'a') + " needle " + AString(300, 'b'));

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "needle"} })));

    EXPECT_TRUE(result.contains("notes_matched=\"1\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("…")) << "result = " << result;
}

TEST(EntryGrepTest, RejectsShortPattern) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    // neither pattern nor all_of / any_of given.
    auto emptyCall = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", ""} })));
    EXPECT_TRUE(emptyCall.contains("Pass either")) << "result = " << emptyCall;

    for (const auto* pattern : { "п", "y" }) {
        auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", pattern} })));
        EXPECT_TRUE(result.contains("too short")) << "pattern = " << pattern << ", result = " << result;
    }
}

TEST(EntryGrepTest, AllOfRequiresEveryTerm) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_grep_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1000", "Белка кормит хорька в парке.");
    saveEntry(diary, "2000", "Белка спит.");               // one term only
    saveEntry(diary, "3000", "В парке тихо.");             // the other term only
    writeDigest(diaryDir, "digest-L1-0001 Неделя в парке", "# Неделя в парке\nБелка гуляла до темноты.\n");
    diary.pages().save(Pages::Page { .title = "Белка", .note = "Соседка, гуляет в парке с хорьком." });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson() /* null */},
                                                                            {"all_of", AJson::Array { "белк", "парк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.contains("all_of=\"белк, парк\"")) << "result = " << result;
    // the entry, the digest and the page contain both terms; the one-term entries do not pass
    EXPECT_TRUE(result.contains("notes_matched=\"3\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("entry id=1000")) << "result = " << result;
    EXPECT_TRUE(result.contains("digest id=digest-L1-0001")) << "result = " << result;
    EXPECT_TRUE(result.contains("page title=Белка")) << "result = " << result;
    EXPECT_FALSE(result.contains("id=2000")) << "result = " << result;
    EXPECT_FALSE(result.contains("id=3000")) << "result = " << result;
}

// One search over every kind of note: an entry, a digest and a page are found alike, each hit line names its
// kind, and the footer names the tool that opens each kind.
TEST(EntryGrepTest, FindsEntriesDigestsAndPages) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_grep_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1000", "Белка утром вышла в парк.");
    writeDigest(diaryDir, "digest-L1-0001 Неделя", "# Неделя\nБелка ночью глядела в окно.\n## Sources\n- [[1000]]\n");
    diary.pages().save(Pages::Page { .title = "Белка", .note = "Соседка сверху." });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "белка"} })));

    EXPECT_TRUE(result.contains("notes_matched=\"3\"")) << "result = " << result;
    // the digest stands above the entry it cites: its source counts as an inbound link of the digest
    EXPECT_TRUE(result.contains("digest id=digest-L1-0001 level=1 links=1 | Белка ночью глядела в окно."))
        << "result = " << result;
    EXPECT_TRUE(result.contains("entry id=1000 links=1 | Белка утром вышла в парк.")) << "result = " << result;
    EXPECT_TRUE(result.contains("page title=Белка links=0 | Белка")) << "result = " << result;
    // the footer names the tool for every kind among the hits
    EXPECT_TRUE(result.contains("pages with #page_read")) << "result = " << result;
    EXPECT_TRUE(result.contains("digests with #digest_read")) << "result = " << result;
    EXPECT_TRUE(result.contains("entries with #entry_read")) << "result = " << result;
}

TEST(EntryGrepTest, PageWithMoreInboundLinksRanksAbove) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_grep_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    diary.pages().save(Pages::Page { .title = "Белка", .note = "Белка в парке." });
    diary.pages().save(Pages::Page { .title = "Хорёк", .note = "Хорёк в парке." });
    saveEntry(diary, "1000", "[[Белка]] опять кормит хорька.");
    saveEntry(diary, "1100", "[[Белка]] вывесила объявление о ремонте.");
    saveEntry(diary, "1200", "[[Хорёк]] тихо сопит.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    // only the pages mention the park; the linking entries are not hits themselves
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "парк"} })));

    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("page title=Белка links=2")) << "result = " << result;
    EXPECT_TRUE(result.contains("page title=Хорёк links=1")) << "result = " << result;
    EXPECT_LT(result.find("page title=Белка"), result.find("page title=Хорёк")) << "result = " << result;
    // the footer names the tool for the kinds present, no more
    EXPECT_TRUE(result.contains("pages with #page_read")) << "result = " << result;
    EXPECT_FALSE(result.contains("#digest_read")) << "result = " << result;
    EXPECT_FALSE(result.contains("#entry_read")) << "result = " << result;
}

TEST(EntryGrepTest, DigestRanksAboveTheEntryItCites) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_grep_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1700000001", "Белка кормит хорька в парке.");
    // cited, but no hit itself: the sources are links, not search results
    saveEntry(diary, "1700000002", "Хорёк спит в домике.");
    writeDigest(diaryDir, "digest-L1-0001 Сводка",
                "# Сводка недели\nБелка была довольна.\n## Sources\n- [[1700000001]]\n- [[1700000002]]\n");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "белка"} })));

    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
    // the digest is linked by both of its sources (2 links), the cited entry only by the digest (1 link)
    EXPECT_TRUE(result.contains("digest id=digest-L1-0001 level=1 links=2")) << "result = " << result;
    EXPECT_TRUE(result.contains("entry id=1700000001 links=1")) << "result = " << result;
    EXPECT_LT(result.find("digest id=digest-L1-0001"), result.find("entry id=1700000001")) << "result = " << result;
    EXPECT_FALSE(result.contains("1700000002")) << "result = " << result;
}

TEST(EntryGrepTest, DigestWithMoreSourcesRanksAbove) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_grep_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    for (const auto* id : { "1700000001", "1700000002", "1700000003", "1700000004" }) {
        saveEntry(diary, id, "Про реку и про погоду, ничего про зверей.");
    }
    writeDigest(diaryDir, "digest-L1-0001 Большая сводка",
                "# Большая сводка\nБелка заметена снегом.\n## Sources\n- [[1700000001]]\n- [[1700000002]]\n"
                "- [[1700000003]]\n");
    writeDigest(diaryDir, "digest-L1-0002 Малая сводка",
                "# Малая сводка\nБелка выглянула на минуту.\n## Sources\n- [[1700000004]]\n");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    const AJson args = AJson::Object { {"pattern", "белка"} };
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, args)));

    // the digest linked by more notes stands higher; the level carries no special rule
    EXPECT_TRUE(result.contains("digest id=digest-L1-0001 level=1 links=3")) << "result = " << result;
    EXPECT_TRUE(result.contains("digest id=digest-L1-0002 level=1 links=1")) << "result = " << result;
    EXPECT_LT(result.find("digest-L1-0001"), result.find("digest-L1-0002")) << "result = " << result;
    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
}

TEST(EntryGrepTest, AnyOfMatchesAnyTerm) {
    // Was AnyOfRanksByDistinctTermsMatched: the mode's meaning (a note matches when it contains at least one
    // term) stands, the ranking is inbound links now, so with equal counts the tie-break (newest first) orders.
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Были в парке и в gym на следующей улице.");
    saveEntry(diary, "2000", "Были в Парке.");
    saveEntry(diary, "3000", "Ничего примечательного.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson() /* null */},
                                                                            {"any_of", AJson::Array { "парк", "GYM" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.contains("any_of=\"парк, GYM\" terms_total=\"2\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=1000")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=2000")) << "result = " << result;
    EXPECT_FALSE(result.contains("id=3000")) << "result = " << result;
    // neither entry is linked by anybody: the tie-break (newest first) orders
    EXPECT_LT(result.find("id=2000"), result.find("id=1000")) << "result = " << result;
}

TEST(EntryGrepTest, AnyOfTieBreaksNewestFirst) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Про реку вечером.");
    saveEntry(diary, "2000", "Про реку утром.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"any_of", AJson::Array { "рек", "парк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
    // both entries matched a single term; the larger id (newer) goes first.
    EXPECT_LT(result.find("id=2000"), result.find("id=1000")) << "result = " << result;
}

TEST(EntryGrepTest, AnyOfCombinedWithPattern) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Были в парке у реки.");
    saveEntry(diary, "2000", "Были в парке.");
    saveEntry(diary, "3000", "У реки и в лесу.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    // pattern must match as well, so only entry 1000 passes.
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", "рек"},
                                                                            {"any_of", AJson::Array { "парк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.contains("notes_matched=\"1\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("entry id=1000")) << "result = " << result;
    EXPECT_FALSE(result.contains("id=2000")) << "result = " << result;
    EXPECT_FALSE(result.contains("id=3000")) << "result = " << result;
}

TEST(EntryGrepTest, EmptyAnyOfFallsBackToSinglePattern) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк. Парк был пуст.\nВечером вернулись в парк.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", "ПАРК"},
                                                                            {"any_of", AJson::Array {}},
                                                                            {"max_results", AJson()},
                                                                          })));

    // behaves exactly like the single-pattern mode: no any_of header.
    EXPECT_TRUE(result.contains("pattern=\"ПАРК\"")) << "result = " << result;
    EXPECT_FALSE(result.contains("any_of=")) << "result = " << result;
    EXPECT_TRUE(result.contains("notes_matched=\"1\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("entry id=1000")) << "result = " << result;
}

TEST(EntryGrepTest, RejectsShortAnyOfTerm) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"any_of", AJson::Array { "парк", "п" }},
                                                                            {"max_results", AJson()},
                                                                          })));
    EXPECT_TRUE(result.contains("too short")) << "result = " << result;
}

TEST(EntryGrepTest, RejectsShortAllOfTerm) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"all_of", AJson::Array { "парк", "п" }},
                                                                            {"max_results", AJson()},
                                                                          })));
    EXPECT_TRUE(result.contains("all_of term")) << "result = " << result;
    EXPECT_TRUE(result.contains("too short")) << "result = " << result;
}

TEST(EntryGrepTest, EmptyResultMessage) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "музей"} })));

    // the search now covers every kind of note, not the diary entries only
    EXPECT_TRUE(result.contains("No notes contain")) << "result = " << result;
}

// The snippet is the reason the note matched: the line that contains the most of the query's terms, not the
// earliest matching line - that one usually quotes the common term and hides the rare one the query was about.
TEST(EntryGrepTest, SnippetIsTheLineWithTheMostTerms) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы гуляли в парке до темноты.\nА Белка сидела в том же парке и ждала хозяина.");
    saveEntry(diary, "2000", "Про парк заметка.\nА ещё про белку.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"all_of", AJson::Array { "парк", "белк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    // the entry whose second line holds both terms shows that line, not the first one with the common term only
    EXPECT_TRUE(result.contains("А Белка сидела в том же парке и ждала хозяина.")) << "result = " << result;
    EXPECT_FALSE(result.contains("Мы гуляли в парке до темноты.")) << "result = " << result;
    // a tie (one term per line) keeps the earliest such line
    EXPECT_TRUE(result.contains("Про парк заметка.")) << "result = " << result;
}

// The snippet survives markup: a matching line may be a [[link]] line, and the query's terms may stand
// together inside one [[target|alias]].
TEST(EntryGrepTest, SnippetWithLinksAndTermsInsideOneAliasLink) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_snippet_links_diary"), .openAI = openAI});

    saveEntry(diary, "3000", "Лиса пришла вечером.\nСоседка [[Лиса|рыжая соседка с фотографиями]] болтала без умолку.");
    saveEntry(diary, "3001", "Белка ждала у подъезда.\n[[Лиса]] позвала Белку гулять в парк.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    // both terms stand inside the alias of one link: the line matches and is shown with its markup
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"all_of", AJson::Array { "рыжая", "фотограф" }},
                                                                            {"any_of", AJson()},
                                                                            {"max_results", AJson()},
                                                                          })));
    EXPECT_TRUE(result.contains("Соседка [[Лиса|рыжая соседка с фотографиями]] болтала без умолку."))
        << "result = " << result;
    EXPECT_FALSE(result.contains("Лиса пришла вечером.")) << "result = " << result;

    // the matching line is a [[link]] line: the snippet is that line, not the plain one above it
    result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                               {"pattern", AJson()},
                                                               {"all_of", AJson::Array { "лиса", "парк" }},
                                                               {"any_of", AJson()},
                                                               {"max_results", AJson()},
                                                             })));
    EXPECT_TRUE(result.contains("entry id=3001")) << "result = " << result;
    EXPECT_TRUE(result.contains("[[Лиса]] позвала Белку гулять в парк.")) << "result = " << result;
    EXPECT_FALSE(result.contains("Белка ждала у подъезда.")) << "result = " << result;
}

// The combination of the two branches: a page built by the harness (page_view::build — the builder the entity
// pass and the refresh write with) is a note with many links, and entry_grep ranks it by them, above the digest
// it was drawn from and the entries its See also cites. Fictional cast.
TEST(EntryGrepTest, HarnessBuiltPageRanksByInboundLinks) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_grep_harness_page_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1739000000", "Лиса принесла фотографии парка и показывала их всем.");
    saveEntry(diary, "1739000001", "[[Лиса]] кормила хорька в парке");
    saveEntry(diary, "1739000002", "[[Лиса]] и Белка пошли в парк");
    saveEntry(diary, "1739000003", "[[Лиса]] снова в парке");

    // the pyramid: one digest naming the subject, citing the first entry
    writeDigest(diaryDir, "digest-L4-0001 Верх",
                "# Верх\n- Лиса гуляла в парке, соседка сверху\n\n## Sources\n- [[1739000000]]\n");

    // the harness-built page: the builder's body over the pyramid, the way the entity pass and the refresh
    // write it — the units name the subject, each carries its digest link, See also closes the note
    page_view::Digests sources;
    sources.digests << page_view::Source { .note = "digest-L4-0001 Верх",
                                           .level = 4,
                                           .text = "- Лиса гуляла в парке, соседка сверху" };
    for (const auto& entry : diary.list()) {
        sources.entries << page_view::Source { .note = entry.fileStemOrId(), .level = 0, .text = entry.freeformBody };
    }
    const auto body = page_view::build(page_view::Subject { .title = "Лиса" }, {}, sources);
    EXPECT_NE(body.find("## See also"), AString::NPOS);
    diary.pages().save(Pages::Page { .title = "Лиса", .note = body });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    OpenAITools tools {};
    auto tool = tools::entryGrep(diary);
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                    {"pattern", AJson()},
                                                                    {"all_of", AJson::Array { "лиса", "парк" }},
                                                                    {"any_of", AJson()},
                                                                    {"max_results", AJson()},
                                                                  })));

    // the page (3 inbound: three entries link it) stands above the digest (2: its source credit plus the
    // page's unit link), above the entry the digest cites (2: the digest's source link plus the page's
    // See also) and above the rest (1 each: the page's See also cites them); ties go newest first
    EXPECT_TRUE(result.contains("page title=Лиса links=3")) << "result = " << result;
    EXPECT_TRUE(result.contains("digest id=digest-L4-0001 level=4 links=2")) << "result = " << result;
    EXPECT_TRUE(result.contains("entry id=1739000000 links=2")) << "result = " << result;
    EXPECT_TRUE(result.contains("entry id=1739000003 links=1")) << "result = " << result;
    const auto page = result.find("page title=");
    const auto digest = result.find("digest id=");
    const auto cited = result.find("entry id=1739000000");
    const auto newest = result.find("entry id=1739000003");
    const auto middle = result.find("entry id=1739000002");
    const auto oldest = result.find("entry id=1739000001");
    ASSERT_NE(page, AString::NPOS) << "result = " << result;
    ASSERT_NE(digest, AString::NPOS) << "result = " << result;
    ASSERT_NE(cited, AString::NPOS) << "result = " << result;
    ASSERT_NE(newest, AString::NPOS) << "result = " << result;
    ASSERT_NE(middle, AString::NPOS) << "result = " << result;
    ASSERT_NE(oldest, AString::NPOS) << "result = " << result;
    EXPECT_LT(page, digest) << "result = " << result;
    EXPECT_LT(digest, cited) << "result = " << result;
    EXPECT_LT(cited, newest) << "result = " << result;
    EXPECT_LT(newest, middle) << "result = " << result;
    EXPECT_LT(middle, oldest) << "result = " << result;
}
