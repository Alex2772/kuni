//
// Tests for the entry_grep tool: case-insensitive substring search over entry bodies.
//

#include "tools/entry_grep.h"
#include "../OpenAIMock.h"
#include "../common.h"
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

void saveEntry(Diary& diary, AString id, AString text) {
    // plain entry without a metadata header - grep works over the body only.
    diary.save(Diary::Entry {
      .id = std::move(id),
      .text = std::move(text),
    });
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
    EXPECT_TRUE(tool.parameters.required.contains("any_of"));
    EXPECT_TRUE(tool.parameters.required.contains("max_results"));
    ASSERT_TRUE(tool.parameters.properties.contains("max_results"));
    EXPECT_TRUE(tool.parameters.properties.at("max_results").nullable);
    ASSERT_TRUE(tool.parameters.properties.contains("pattern"));
    EXPECT_TRUE(tool.parameters.properties.at("pattern").nullable);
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

    EXPECT_TRUE(cyrillicResult.contains("entries_matched=\"1\"")) << "result = " << cyrillicResult;
    EXPECT_TRUE(cyrillicResult.contains("id=1000 matches=3")) << "result = " << cyrillicResult;
    EXPECT_FALSE(cyrillicResult.contains("id=2000")) << "result = " << cyrillicResult;
    EXPECT_FALSE(cyrillicResult.contains("id=3000")) << "result = " << cyrillicResult;
    // first matching line, from the original (not folded) text.
    EXPECT_TRUE(cyrillicResult.contains("Мы пошли в парк. Парк был пуст.")) << "result = " << cyrillicResult;

    // Latin pattern in lower case folds onto park/PARK.
    auto latinResult = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                          {"pattern", "park"},
                                                                          {"max_results", AJson()},
                                                                        })));
    EXPECT_TRUE(latinResult.contains("entries_matched=\"1\"")) << "result = " << latinResult;
    EXPECT_TRUE(latinResult.contains("id=2000 matches=2")) << "result = " << latinResult;
    EXPECT_TRUE(latinResult.contains("The park was quiet.")) << "result = " << latinResult;
}

TEST(EntryGrepTest, SortsByMatchCountDescending) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Раз про парк.\nДва про парк.\nТри про парк.");
    saveEntry(diary, "2000", "Парк снова.\nИ парк опять.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "парк"} })));

    EXPECT_TRUE(result.contains("entries_matched=\"2\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=1000 matches=3")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=2000 matches=2")) << "result = " << result;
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

    EXPECT_TRUE(result.contains("entries_matched=\"1\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=4000 matches=1")) << "result = " << result;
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

    // total counts all matching entries even though only one hit is listed.
    EXPECT_TRUE(result.contains("entries_matched=\"2\"")) << "result = " << result;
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

    EXPECT_TRUE(result.contains("entries_matched=\"1\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("…")) << "result = " << result;
}

TEST(EntryGrepTest, RejectsShortPattern) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    // neither pattern nor any_of given.
    auto emptyCall = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", ""} })));
    EXPECT_TRUE(emptyCall.contains("Pass either")) << "result = " << emptyCall;

    for (const auto* pattern : { "п", "y" }) {
        auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", pattern} })));
        EXPECT_TRUE(result.contains("too short")) << "pattern = " << pattern << ", result = " << result;
    }
}

TEST(EntryGrepTest, AnyOfRanksByDistinctTermsMatched) {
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
    EXPECT_TRUE(result.contains("entries_matched=\"2\"")) << "result = " << result;
    // entry 1000 matched both terms, entry 2000 - one.
    EXPECT_TRUE(result.contains("id=1000 terms=2/2")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=2000 terms=1/2")) << "result = " << result;
    EXPECT_FALSE(result.contains("id=3000")) << "result = " << result;
    EXPECT_LT(result.find("id=1000"), result.find("id=2000")) << "result = " << result;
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

    EXPECT_TRUE(result.contains("entries_matched=\"2\"")) << "result = " << result;
    // both entries matched a single term; the larger id (newer) goes first.
    EXPECT_TRUE(result.contains("id=2000 terms=1/2")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=1000 terms=1/2")) << "result = " << result;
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

    EXPECT_TRUE(result.contains("entries_matched=\"1\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=1000 terms=1/1")) << "result = " << result;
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

    // behaves exactly like the single-pattern mode: matches= counts, no any_of= header.
    EXPECT_TRUE(result.contains("pattern=\"ПАРК\"")) << "result = " << result;
    EXPECT_FALSE(result.contains("any_of=")) << "result = " << result;
    EXPECT_TRUE(result.contains("entries_matched=\"1\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=1000 matches=3")) << "result = " << result;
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

TEST(EntryGrepTest, EmptyResultMessage) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "музей"} })));

    EXPECT_TRUE(result.contains("No diary entries contain")) << "result = " << result;
}
