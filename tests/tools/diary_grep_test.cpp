//
// Tests for the diary_grep tool: case-insensitive substring search over every note of the vault (entries, digests,
// pages), ranked by inbound links. A hit is a heading `## [[name]]` and the passage that answers the query, with
// the words of the query in bold.
//

#include "tools/entry_common.h"
#include "tools/diary_grep.h"
#include <PageView.h>

#include "../OpenAIMock.h"
#include "../common.h"
#include "config.h"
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
 * @brief Sets misc.grep_colines_cap for the scope of the object: config() is a process-wide singleton shared by
 *        all suites, so the previous value is restored when the guard dies.
 */
struct ColinesCapGuard {
    explicit ColinesCapGuard(int cap) : saved(config().grepColinesCap) {
        const_cast<Config&>(config()).grepColinesCap = cap;
    }
    ~ColinesCapGuard() { const_cast<Config&>(config()).grepColinesCap = saved; }
    int saved;
};

/**
 * @brief Sets misc.grep_truncation_hint for the scope of the object, the way ColinesCapGuard does.
 */
struct TruncationHintGuard {
    explicit TruncationHintGuard(bool value) : saved(config().grepTruncationHint) {
        const_cast<Config&>(config()).grepTruncationHint = value;
    }
    ~TruncationHintGuard() { const_cast<Config&>(config()).grepTruncationHint = saved; }
    bool saved;
};

/**
 * @brief Two notes of the same byte length carrying the same term the same number of times: the first spreads it
 *        over five mentioning lines, the second packs it into two. The third note keeps idf positive.
 */
void saveColinesFixture(Diary& diary) {
    saveEntry(diary, "1000", "парк\nпарк\nпарк\nпарк\nпарк");
    saveEntry(diary, "2000", "парк парк парк\nпарк парк");
    saveEntry(diary, "3000", "Ничего примечательного.");
}

/**
 * @brief The fixture of the titles_by_day tests: matching entries on three days (two of them on the first one,
 *        the oldest note dated only by its legacy unix-seconds id), plus a matching digest and a matching page,
 *        which have no single day and must stay out of the index.
 */
void saveTimelineFixture(Diary& diary, const APath& diaryDir) {
    saveEntry(diary, "1740000000", "Пятая полка для специй.");   // 2025-02-19, from the id
    saveEntry(diary, "2026-03-01 08-00-00 Белка и первая полка", "Белка сколотила первую полку.");
    saveEntry(diary, "2026-03-01 21-30-00 Белка и вторая полка", "К вечеру вторая полка висела ровно.");
    saveEntry(diary, "2026-03-02 09-00-00 Белка и третья полка", "Третья полка вышла кривой.");
    saveEntry(diary, "2026-03-05 12-00-00 Белка и четвёртая полка", "Четвёртая полка ушла под книги.");
    writeDigest(diaryDir, "digest-L1-0001 Полки",
                "# Полки\nБелка прибила полку в коридоре.\n## Sources\n- [[2026-03-01 08-00-00 Белка и первая полка]]\n");
    diary.pages().save(Pages::Page { .title = "Полки", .note = "Белка вешает полки." });
}
}   // namespace

TEST(DiaryGrepTest, PageClarificationFollowsOldHitsWithoutChangingWhatMatches) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("diary_grep_updates"), .openAI = openAI });
    saveEntry(diary, "1000", "We meet on Thursdays.");
    saveEntry(diary, "1100", "Thursdays again.");
    saveEntry(diary, "1200", "The meeting moved to Friday.");
    saveEntry(diary, "1300", "The meeting was cancelled.");
    const auto* old = diary.entryByNoteName("1000");
    ASSERT_NE(old, nullptr);
    EXPECT_EQ(diary.entryTextForModel(*old), "We meet on Thursdays.");

    diary.pages().save({ .title = "Scheduling",
                         .note = "> [!update] [[1000]] [[1100]]\n> Rescheduled. [[1200]]\n"
                                 "> [!update] [[1000]]\n> Cancelled. [[1300]]" });
    EXPECT_EQ(diary.entryTextForModel(*old), "Page clarification: Cancelled. [[1300]]\nEarlier entry: We meet on Thursdays.");
    EXPECT_EQ(old->freeformBody, "We meet on Thursdays.");

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};
    const auto grep = [&](AString pattern, bool content = true) {
        return util::await_synchronously(tool.handler(ctxFor(
            tools, AJson::Object { { "pattern", std::move(pattern) }, { "include_content", content } })));
    };
    const auto hits = grep("Thursdays");
    EXPECT_TRUE(hits.contains("Cancelled. [[1300]]\nEarlier entry: We meet on **Thursdays**.")) << hits;
    EXPECT_TRUE(hits.contains("Rescheduled. [[1200]]\nEarlier entry: **Thursdays** again.")) << hits;
    EXPECT_FALSE(grep("Thursdays", false).contains("Page clarification"));
    EXPECT_FALSE(grep("Rescheduled").contains("## [[1100]]"));
    diary.pages().save({ .title = "Scheduling", .note = "Ordinary citation. [[1000]] [[1300]]" });
    EXPECT_EQ(diary.entryTextForModel(*old), old->freeformBody);
}

TEST(DiaryGrepTest, PageClarificationsRequireRealOriginalsInChronologicalOrder) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("diary_grep_bad_updates"), .openAI = openAI });
    saveEntry(diary, "1000", "First");
    saveEntry(diary, "1200", "Second");
    for (const auto& bad : { "> [!update] [[1200]]\n> Wrong order [[1000]]",
                             "> [!update] [[1000]]\n> Same [[1000]]",
                             "> [!update] [[1000]]\n> Missing [[1300]]",
                             "> [!update] [[pages/1000]]\n> Wrong folder [[1200]]",
                             "> [!update] [[1000]]\n> No source",
                             "> [!update] [[1000]]\n> [[1200]]",
                             "> [!update] [[1000]]" }) {
        EXPECT_FALSE(memory_updates::parseClarifications(diary, bad).error.empty()) << bad;
    }
}

TEST(DiaryGrepTest, ToolMetadata) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});
    auto tool = tools::diaryGrep(diary);

    EXPECT_EQ(tool.name, "diary_grep");
    EXPECT_FALSE(tool.description.empty());
    EXPECT_TRUE(tool.parameters.required.contains("pattern"));
    EXPECT_TRUE(tool.parameters.required.contains("all_of"));
    EXPECT_TRUE(tool.parameters.required.contains("any_of"));
    EXPECT_TRUE(tool.parameters.required.contains("max_results"));
    EXPECT_TRUE(tool.parameters.required.contains("titles_by_day"));
    ASSERT_TRUE(tool.parameters.properties.contains("titles_by_day"));
    EXPECT_TRUE(tool.parameters.properties.at("titles_by_day").nullable);
    EXPECT_EQ(tool.parameters.properties.at("titles_by_day").type, "boolean");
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

TEST(DiaryGrepTest, CaseInsensitiveLatinAndCyrillic) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк. Парк был пуст.\nВечером вернулись в парк.");
    saveEntry(diary, "2000", "The park was quiet.\nA PARK sign nearby.");
    saveEntry(diary, "3000", "Ничего примечательного не случилось.");

    // grep never consults the embedding model.
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    // Cyrillic pattern in upper case folds onto парк/Парк/парк; every occurrence in the passage is bold.
    auto cyrillicResult = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                             {"pattern", "ПАРК"},
                                                                             {"max_results", AJson()},
                                                                           })));

    EXPECT_TRUE(cyrillicResult.contains("pattern=\"ПАРК\" notes_matched=\"1\" shown=\"1\"")) << "result = " << cyrillicResult;
    EXPECT_TRUE(cyrillicResult.contains("## [[1000]]")) << "result = " << cyrillicResult;
    EXPECT_TRUE(cyrillicResult.contains("Мы пошли в **парк**. **Парк** был пуст.")) << "result = " << cyrillicResult;
    EXPECT_FALSE(cyrillicResult.contains("id=2000")) << "result = " << cyrillicResult;
    EXPECT_FALSE(cyrillicResult.contains("id=3000")) << "result = " << cyrillicResult;

    // Latin pattern in lower case folds onto park/PARK.
    auto latinResult = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                          {"pattern", "park"},
                                                                          {"max_results", AJson()},
                                                                        })));
    EXPECT_TRUE(latinResult.contains("notes_matched=\"1\"")) << "result = " << latinResult;
    EXPECT_TRUE(latinResult.contains("## [[2000]]")) << "result = " << latinResult;
    EXPECT_TRUE(latinResult.contains("The **park** was quiet.")) << "result = " << latinResult;
}

// Relevance over authority: a short note that is about the terms stands above a long one that mentions them once,
// with no links at all involved.
TEST(DiaryGrepTest, ShortNoteAboutTheTermsAboveLongMention) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Парк рядом.");
    saveEntry(diary, "1100", AString("Дорога вела мимо домов и магазинов, мимо чужих окон, и где-то в конце ") +
                               "этой долгой дороги был наконец парк.");
    saveEntry(diary, "1200", "Ничего примечательного.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "парк"} })));

    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    ASSERT_NE(result.find("## [[1100]]"), AString::NPOS) << "result = " << result;
    EXPECT_LT(result.find("## [[1000]]"), result.find("## [[1100]]")) << "result = " << result;
    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
}

// A query word in the note's own name lifts the hit.
TEST(DiaryGrepTest, TermInNameLiftsTheHit) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "Парк у дома", "Текст про парк вчера.");
    saveEntry(diary, "1100", "Текст про парк завтра.");
    saveEntry(diary, "1200", "Ничего примечательного.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "парк"} })));

    ASSERT_NE(result.find("## [[Парк у дома]]"), AString::NPOS) << "result = " << result;
    ASSERT_NE(result.find("## [[1100]]"), AString::NPOS) << "result = " << result;
    EXPECT_LT(result.find("## [[Парк у дома]]"), result.find("## [[1100]]")) << "result = " << result;
}

// The words standing together on one line lift the hit above a note where they stand apart.
TEST(DiaryGrepTest, TermsOnOneLineAboveApart) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Парк и Белка встретились.");
    saveEntry(diary, "1100", "Парк шумел.\nБелка пришла.");
    saveEntry(diary, "1200", "Ничего примечательного.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"all_of", AJson::Array { "парк", "белк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    ASSERT_NE(result.find("## [[1100]]"), AString::NPOS) << "result = " << result;
    EXPECT_LT(result.find("## [[1000]]"), result.find("## [[1100]]")) << "result = " << result;
    // the snippet is the line the hit was ranked by: the co-line, not the note's first line
    EXPECT_TRUE(result.contains("**Парк** и **Белк**а встретились.")) << "result = " << result;
}

// =====================================================================
// misc.grep_colines_cap: the co-occurrence bonus counts the lines that carry every matched term; a positive
// cap saturates it the way BM25 saturates the term frequency - relevance over the volume of mentions.
// =====================================================================

// The cap at 0 (the default) counts every mentioning line: of two notes equal in length, occurrences, links
// and name hits, the one that spreads the term over more lines outranks the one that packs it into fewer.
TEST(DiaryGrepTest, CoLinesBonusCountsEveryLineAtCapZero) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI });
    saveColinesFixture(diary);

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    ColinesCapGuard cap(0);
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { { "pattern", "парк" } })));

    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    ASSERT_NE(result.find("## [[2000]]"), AString::NPOS) << "result = " << result;
    EXPECT_LT(result.find("## [[1000]]"), result.find("## [[2000]]")) << "result = " << result;
}

// A negative cap is treated as zero: every line counts, the order is today's.
TEST(DiaryGrepTest, NegativeCapIsTreatedAsZero) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI });
    saveColinesFixture(diary);

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    ColinesCapGuard cap(-3);
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { { "pattern", "парк" } })));

    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    ASSERT_NE(result.find("## [[2000]]"), AString::NPOS) << "result = " << result;
    EXPECT_LT(result.find("## [[1000]]"), result.find("## [[2000]]")) << "result = " << result;
}

// With the cap at 2 both notes saturate on the same bonus and their BM25 parts are equal (same length, same
// occurrence count), so the scores tie and the order falls to the tie-breaks: links are equal, the larger
// name (the newer note) goes first.
TEST(DiaryGrepTest, CoLinesBonusSaturatesAtCap) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI });
    saveColinesFixture(diary);

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    ColinesCapGuard cap(2);
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { { "pattern", "парк" } })));

    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    ASSERT_NE(result.find("## [[2000]]"), AString::NPOS) << "result = " << result;
    EXPECT_LT(result.find("## [[2000]]"), result.find("## [[1000]]")) << "result = " << result;
}

// Authority helps only inside equal relevance: a note with far more links but plainly lower relevance stays below.
TEST(DiaryGrepTest, MoreLinksButLowerRelevanceStaysBelow) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("diary_grep_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1000", "Белка в парке. Белка спит.");
    saveEntry(diary, "2000", "Парк упомянут вскользь.");
    for (const auto* id : { "3000", "3100", "3200", "3300", "3400" }) {
        saveEntry(diary, id, "[[2000]] и что-то ещё.");
    }

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"any_of", AJson::Array { "парк", "белк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    ASSERT_NE(result.find("## [[2000]]"), AString::NPOS) << "result = " << result;
    EXPECT_LT(result.find("## [[1000]]"), result.find("## [[2000]]")) << "result = " << result;
    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
}

// Among equal relevance the inbound links decide.
TEST(DiaryGrepTest, LinksBreakATie) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Парк рядом.");
    saveEntry(diary, "2000", "Парк рядом.");
    saveEntry(diary, "1200", "[[1000]] связка.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "парк"} })));

    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    ASSERT_NE(result.find("## [[2000]]"), AString::NPOS) << "result = " << result;
    EXPECT_LT(result.find("## [[1000]]"), result.find("## [[2000]]")) << "result = " << result;
}

TEST(DiaryGrepTest, FoldsYo) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "4000", "Три ёлки у подъезда.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "ЁЛКИ"} })));

    EXPECT_TRUE(result.contains("notes_matched=\"1\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("## [[4000]]")) << "result = " << result;
    EXPECT_TRUE(result.contains("Три **ёлки** у подъезда.")) << "result = " << result;
}

TEST(DiaryGrepTest, ClampsMaxResults) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк. Парк был пуст.");
    saveEntry(diary, "2000", "The park was quiet.");
    saveEntry(diary, "2100", "Another park photo.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", "park"},
                                                                            {"max_results", 1},
                                                                          })));

    // total counts all matching notes even though only one hit is listed.
    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("shown=\"1\"")) << "result = " << result;
    EXPECT_EQ(countOccurrences(result, "## [["), 1) << "result = " << result;
}

// A long line is cut to a window around the term, ending in "…", the term in bold.
TEST(DiaryGrepTest, LongLineCutAroundTheTerm) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "5000", AString(300, 'a') + " needle " + AString(300, 'b'));

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "needle"} })));

    EXPECT_TRUE(result.contains("notes_matched=\"1\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("**needle**")) << "result = " << result;
    EXPECT_TRUE(result.contains("…")) << "result = " << result;
    // the cut keeps the term and hides the far ends of the line
    EXPECT_FALSE(result.contains(AString(300, 'a'))) << "result = " << result;
}

TEST(DiaryGrepTest, RejectsShortPattern) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    // neither pattern nor all_of / any_of given.
    auto emptyCall = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", ""} })));
    EXPECT_TRUE(emptyCall.contains("Pass either")) << "result = " << emptyCall;

    for (const auto* pattern : { "п", "y" }) {
        auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", pattern} })));
        EXPECT_TRUE(result.contains("too short")) << "pattern = " << pattern << ", result = " << result;
    }
}

TEST(DiaryGrepTest, AllOfRequiresEveryTerm) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("diary_grep_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1000", "Белка кормит хорька в парке.");
    saveEntry(diary, "2000", "Белка спит.");               // one term only
    saveEntry(diary, "3000", "В парке тихо.");             // the other term only
    writeDigest(diaryDir, "digest-L1-0001 Неделя в парке", "# Неделя в парке\nБелка гуляла до темноты.\n");
    diary.pages().save(Pages::Page { .title = "Белка", .note = "Соседка, гуляет в парке с хорьком." });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson() /* null */},
                                                                            {"all_of", AJson::Array { "белк", "парк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.contains("all_of=\"белк, парк\"")) << "result = " << result;
    // the entry, the digest and the page contain both terms; the one-term entries do not pass
    EXPECT_TRUE(result.contains("notes_matched=\"3\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("## [[1000]]")) << "result = " << result;
    EXPECT_TRUE(result.contains("## [[digest-L1-0001 Неделя в парке]]")) << "result = " << result;
    EXPECT_TRUE(result.contains("## [[Белка]]")) << "result = " << result;
    EXPECT_TRUE(result.contains("**Белк**а кормит хорька в **парк**е.")) << "result = " << result;
    EXPECT_FALSE(result.contains("id=2000")) << "result = " << result;
    EXPECT_FALSE(result.contains("id=3000")) << "result = " << result;
}

// One search over every kind of note: an entry, a digest and a page are found alike; each hit is a heading with
// the name the open tool takes and nothing else, plus the passage; the footer names the tool per name shape.
TEST(DiaryGrepTest, FindsEntriesDigestsAndPages) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("diary_grep_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1000", "Белка утром вышла в парк.");
    writeDigest(diaryDir, "digest-L1-0001 Неделя", "# Неделя\nБелка ночью глядела в окно.\n## Sources\n- [[1000]]\n");
    diary.pages().save(Pages::Page { .title = "Белка", .note = "Соседка сверху." });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "белка"} })));

    EXPECT_TRUE(result.contains("notes_matched=\"3\"")) << "result = " << result;
    // the digest stands above the entry it cites: its source counts as an inbound link of the digest
    ASSERT_NE(result.find("## [[digest-L1-0001 Неделя]]"), AString::NPOS) << "result = " << result;
    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    ASSERT_NE(result.find("## [[Белка]]"), AString::NPOS) << "result = " << result;
    EXPECT_LT(result.find("## [[digest-L1-0001 Неделя]]"), result.find("## [[1000]]")) << "result = " << result;
    EXPECT_TRUE(result.contains("**Белка** ночью глядела в окно.")) << "result = " << result;
    EXPECT_TRUE(result.contains("**Белка** утром вышла в парк.")) << "result = " << result;
    // no numbering, no links=, no kind label, no level in the model's sight
    EXPECT_FALSE(result.contains("links=")) << "result = " << result;
    EXPECT_FALSE(result.contains("digest id=")) << "result = " << result;
    EXPECT_FALSE(result.contains("entry id=")) << "result = " << result;
    EXPECT_FALSE(result.contains("level=")) << "result = " << result;
    EXPECT_EQ(countOccurrences(result, "\n["), 0) << "result = " << result;
    // the footer: one line, the tool per name shape; the closing tag stands on its own line, the way
    // #diary_read ends its result
    EXPECT_TRUE(result.contains("open the name in [[]] with #diary_read\n</diary_grep>")) << "result = " << result;
}

TEST(DiaryGrepTest, PageWithMoreInboundLinksRanksAbove) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("diary_grep_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    diary.pages().save(Pages::Page { .title = "Белка", .note = "Белка в парке." });
    diary.pages().save(Pages::Page { .title = "Хорёк", .note = "Хорёк в парке." });
    saveEntry(diary, "1000", "[[Белка]] опять кормит хорька.");
    saveEntry(diary, "1100", "[[Белка]] вывесила объявление о ремонте.");
    saveEntry(diary, "1200", "[[Хорёк]] тихо сопит.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    // only the pages mention the park; the linking entries are not hits themselves
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "парк"} })));

    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
    ASSERT_NE(result.find("## [[Белка]]"), AString::NPOS) << "result = " << result;
    ASSERT_NE(result.find("## [[Хорёк]]"), AString::NPOS) << "result = " << result;
    EXPECT_LT(result.find("## [[Белка]]"), result.find("## [[Хорёк]]")) << "result = " << result;
    EXPECT_TRUE(result.contains("Белка в **парк**е.")) << "result = " << result;
    EXPECT_TRUE(result.contains("Хорёк в **парк**е.")) << "result = " << result;
}

// Relevance beats authority: the entry that carries the term twice stands above the digest that cites it, even
// though the digest holds the extra links of its sources. (Was DigestRanksAboveTheEntryItCites: links alone no
// longer order the hits.)
TEST(DiaryGrepTest, RelevanceBeatsLinks) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("diary_grep_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1700000001", "Белка кормит хорька. Белка спит в парке.");
    // cited, but no hit itself: the sources are links, not search results
    saveEntry(diary, "1700000002", "Хорёк спит в домике.");
    writeDigest(diaryDir, "digest-L1-0001 Сводка",
                "# Сводка недели\nБелка была довольна.\n## Sources\n- [[1700000001]]\n- [[1700000002]]\n");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    const AJson args = AJson::Object { {"pattern", "белка"} };
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, args)));

    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
    // the entry carries the term twice, the digest once and holds 2 source links on top: relevance still wins
    ASSERT_NE(result.find("## [[1700000001]]"), AString::NPOS) << "result = " << result;
    ASSERT_NE(result.find("## [[digest-L1-0001 Сводка]]"), AString::NPOS) << "result = " << result;
    EXPECT_LT(result.find("## [[1700000001]]"), result.find("## [[digest-L1-0001 Сводка]]")) << "result = " << result;
    EXPECT_TRUE(result.contains("**Белка** кормит хорька. **Белка** спит в парке.")) << "result = " << result;
    EXPECT_FALSE(result.contains("1700000002")) << "result = " << result;
}

TEST(DiaryGrepTest, DigestWithMoreSourcesRanksAbove) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("diary_grep_diary");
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

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    const AJson args = AJson::Object { {"pattern", "белка"} };
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, args)));

    // the digest linked by more notes stands higher; the level carries no special rule
    ASSERT_NE(result.find("## [[digest-L1-0001 Большая сводка]]"), AString::NPOS) << "result = " << result;
    ASSERT_NE(result.find("## [[digest-L1-0002 Малая сводка]]"), AString::NPOS) << "result = " << result;
    EXPECT_LT(result.find("digest-L1-0001"), result.find("digest-L1-0002")) << "result = " << result;
    EXPECT_TRUE(result.contains("**Белка** заметена снегом.")) << "result = " << result;
    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
}

TEST(DiaryGrepTest, AnyOfRanksByMatchedTerms) {
    // any_of: a note matches when it contains at least one term; a note that matched more of them (and so carries
    // a higher relevance) stands above one that matched fewer; only the terms the note carries are bolded.
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Были в парке и в gym на следующей улице.");
    saveEntry(diary, "2000", "Были в Парке.");
    saveEntry(diary, "3000", "Ничего примечательного.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson() /* null */},
                                                                            {"any_of", AJson::Array { "парк", "GYM" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.contains("any_of=\"парк, GYM\" terms_total=\"2\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("Были в **парк**е и в **gym** на следующей улице.")) << "result = " << result;
    EXPECT_TRUE(result.contains("Были в **Парк**е.")) << "result = " << result;
    EXPECT_FALSE(result.contains("id=3000")) << "result = " << result;
    // the entry that matched both terms carries the higher relevance and stands above the one-term note
    EXPECT_LT(result.find("## [[1000]]"), result.find("## [[2000]]")) << "result = " << result;
}

TEST(DiaryGrepTest, AnyOfTieBreaksNewestFirst) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Про реку вечером.");
    saveEntry(diary, "2000", "Про реку утром.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"any_of", AJson::Array { "рек", "парк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
    // both entries matched a single term; the larger id (newer) goes first.
    EXPECT_LT(result.find("## [[2000]]"), result.find("## [[1000]]")) << "result = " << result;
}

TEST(DiaryGrepTest, AnyOfCombinedWithPattern) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Были в парке у реки.");
    saveEntry(diary, "2000", "Были в парке.");
    saveEntry(diary, "3000", "У реки и в лесу.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    // pattern must match as well, so only entry 1000 passes.
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", "рек"},
                                                                            {"any_of", AJson::Array { "парк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.contains("notes_matched=\"1\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("Были в **парк**е у **рек**и.")) << "result = " << result;
    EXPECT_FALSE(result.contains("id=2000")) << "result = " << result;
    EXPECT_FALSE(result.contains("id=3000")) << "result = " << result;
}

TEST(DiaryGrepTest, EmptyAnyOfFallsBackToSinglePattern) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк. Парк был пуст.\nВечером вернулись в парк.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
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
    EXPECT_TRUE(result.contains("Мы пошли в **парк**. **Парк** был пуст.")) << "result = " << result;
}

TEST(DiaryGrepTest, RejectsShortAnyOfTerm) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"any_of", AJson::Array { "парк", "п" }},
                                                                            {"max_results", AJson()},
                                                                          })));
    EXPECT_TRUE(result.contains("too short")) << "result = " << result;
}

TEST(DiaryGrepTest, RejectsShortAllOfTerm) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"all_of", AJson::Array { "парк", "п" }},
                                                                            {"max_results", AJson()},
                                                                          })));
    EXPECT_TRUE(result.contains("all_of term")) << "result = " << result;
    EXPECT_TRUE(result.contains("too short")) << "result = " << result;
}

// A long line with two terms ~500 codepoints apart: the window anchors on the rare term (fewer notes carry it)
// and starts after the line's beginning, hiding the common term's start.
// Two terms of one query stand far apart on the same line: the passage shows a window around each of them, the
// fragments joined with ` … ` - a window anchored on the rarer term alone would hide the other one.
TEST(DiaryGrepTest, LongLineTwoTermsFarApartPrintedBoth) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    AString filler;
    for (int i = 0; i < 62; ++i) {
        filler += "токен{} "_format(i);
    }
    saveEntry(diary, "1000", "Парк " + filler + "Белка у пруда.");
    saveEntry(diary, "1100", "Парк отдельно.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"all_of", AJson::Array { "парк", "белк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    EXPECT_TRUE(result.contains("**Белк**а у пруда.")) << "result = " << result;
    EXPECT_TRUE(result.contains("**Парк**")) << "result = " << result;
    EXPECT_TRUE(result.contains(" … ")) << "result = " << result;
}

// A line with more matched terms than the fragment budget allows: at most three fragments, the rarest first -
// the fourth term stays out of the passage.
TEST(DiaryGrepTest, FragmentBudgetCapsAtThreePerLine) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    AString filler;
    for (int i = 0; i < 62; ++i) {
        filler += "токен{} "_format(i);
    }
    // уса appears once (the rarest), белка and парк and ежи twice; the terms sit ~250 codepoints apart
    saveEntry(diary, "1000", "Уса " + filler + "Белка " + filler + "Парк " + filler + "Ежи у пруда.");
    saveEntry(diary, "1100", "Белка и парк и ежи отдельно.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"all_of", AJson::Array { "уса", "белк", "парк", "ежи" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    // all_of demands every term, so the note without уса is not a hit at all: the section ends at the footer
    const auto start = result.find("## [[1000]]");
    const auto end = result.find("\nopen the name");
    ASSERT_NE(end, AString::NPOS) << "result = " << result;
    const auto section = AStringView(result).substr(start, end - start);
    // уса anchors the first fragment (the rarest), белка and парк take the two remaining ones, ежи stays out
    EXPECT_TRUE(section.contains("**Уса**")) << "result = " << result;
    EXPECT_TRUE(section.contains("**Белк**а")) << "result = " << result;
    EXPECT_TRUE(section.contains("**Парк**")) << "result = " << result;
    EXPECT_FALSE(section.contains("Ежи")) << "result = " << result;
}

// A query word is usually a stem: an alphabetic term that begins a longer word is bolded as a prefix, the way
// a search engine highlights the matched part of a word form.
TEST(DiaryGrepTest, AlphabeticTermBoldedAsAPrefixOfALongerWord) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Клуб любителей хоббиманов. У каждого хобби есть своя полка.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", "хобби"},
                                                                            {"max_results", AJson()},
                                                                          })));

    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    EXPECT_TRUE(result.contains("**хобби**манов")) << "result = " << result;
    EXPECT_TRUE(result.contains("**хобби** есть")) << "result = " << result;
}

// A match that begins inside a word (a suffix or an infix) is never bolded, whatever the term consists of; the
// note is still a hit and the word stays visible. The alphabetic prefix next to it gets its emphasis.
TEST(DiaryGrepTest, SuffixMatchIsAHitButNeverBolded) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Парковка охраняется. Белка живёт тут.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"all_of", AJson::Array { "ковка", "белк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    EXPECT_TRUE(result.contains("Парковка охраняется.")) << "result = " << result;
    EXPECT_FALSE(result.contains("**ковка**")) << "result = " << result;
    EXPECT_FALSE(result.contains("Пар**ковка**")) << "result = " << result;
    EXPECT_TRUE(result.contains("**Белк**а живёт")) << "result = " << result;
}

// A line that is bold as a whole in the source already starts and ends with `**`: bolding inside would nest the
// emphasis, so the passage is printed as is.
TEST(DiaryGrepTest, WholeLineBoldPassageIsNotBoldedAgain) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "**Мефодий — ответы [[Лиса]], Прохор**");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", "мефодий"},
                                                                            {"max_results", AJson()},
                                                                          })));

    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    EXPECT_TRUE(result.contains("**Мефодий — ответы [[Лиса]], Прохор**")) << "result = " << result;
    EXPECT_FALSE(result.contains("**[[Лиса]]**")) << "result = " << result;
    EXPECT_FALSE(result.contains("****")) << "result = " << result;
}

// The terms stand on different lines: both lines are printed, one under another, the line with more terms first.
TEST(DiaryGrepTest, TwoLinesApartPrintedBoth) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Парк и хорёк у дома.\nБелка на скамейке.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"any_of", AJson::Array { "парк", "белк", "хорёк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.contains("**Парк** и **хорёк** у дома.\n**Белк**а на скамейке.")) << "result = " << result;
}

// The terms need three lines: three lines are printed, no more, rarest uncovered term first after the head line.
TEST(DiaryGrepTest, ThreeLinesCoverThreeTerms) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Парк у дома.\nБелка на скамейке.\nХорёк у подъезда.");
    saveEntry(diary, "1100", "Хорёк спит.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"any_of", AJson::Array { "парк", "белк", "хорёк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.contains("**Парк** у дома.\n**Белк**а на скамейке.\n**Хорёк** у подъезда."))
        << "result = " << result;
}

// A line whose only matched term is the common one is windowed on that term, never on the line's beginning.
TEST(DiaryGrepTest, CommonTermOnlyLineWindowedOnIt) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    AString filler;
    for (int i = 0; i < 40; ++i) {
        filler += "токен{} "_format(i);
    }
    saveEntry(diary, "1000", filler + "упомянул хорёка вскользь.");
    saveEntry(diary, "1100", "Хорёк спит.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"any_of", AJson::Array { "хорёк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    EXPECT_TRUE(result.contains("упомянул **хорёк**а вскользь.")) << "result = " << result;
    EXPECT_TRUE(result.contains("…")) << "result = " << result;
    EXPECT_FALSE(result.contains("токен0")) << "result = " << result;
}

// A term near the line's end: the window shifts back to keep it, and there is nothing to cut after it.
TEST(DiaryGrepTest, TermNearLineEndKept) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    AString filler;
    for (int i = 0; i < 90; ++i) {
        filler += "токен{} "_format(i);
    }
    saveEntry(diary, "1000", filler + "а утром пришла Белка.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"any_of", AJson::Array { "белк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.contains("**Белк**а.")) << "result = " << result;
    EXPECT_TRUE(result.contains("…")) << "result = " << result;
    EXPECT_EQ(countOccurrences(result, "…"), 1) << "result = " << result;
}

// A short line is printed whole, without ellipsis.
TEST(DiaryGrepTest, ShortLinePrintedWhole) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Парк рядом.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "парк"} })));

    EXPECT_TRUE(result.contains("**Парк** рядом.")) << "result = " << result;
    EXPECT_FALSE(result.contains("…")) << "result = " << result;
}

TEST(DiaryGrepTest, EmptyResultMessage) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "музей"} })));

    // the search now covers every kind of note, not the diary entries only
    EXPECT_TRUE(result.contains("No notes contain")) << "result = " << result;
}

// =====================================================================
// Navigational: a query that is one word names a page - the page whose title or alias equals that word (compact,
// case-insensitive) is the first hit even when its text matches nothing. Two words never fire.
// =====================================================================

TEST(DiaryGrepTest, NavigationalPageFirstByTitle) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    AString filler;
    for (int i = 0; i < 40; ++i) {
        filler += "токен{} "_format(i);
    }
    diary.pages().save(Pages::Page { .title = "Белка", .note = filler + "Соседка сверху." });
    saveEntry(diary, "1000", "Белка была в парке.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"any_of", AJson::Array { "белка" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    // by score alone the short entry would win (the page's matching line is its title, its body is long): the
    // navigational rule puts the named page first
    ASSERT_NE(result.find("## [[Белка]]"), AString::NPOS) << "result = " << result;
    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    EXPECT_LT(result.find("## [[Белка]]"), result.find("## [[1000]]")) << "result = " << result;
    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
}

TEST(DiaryGrepTest, NavigationalPageFirstByAliasAndCompact) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    diary.pages().save(Pages::Page { .title = "Лиса Хитрюга",
                                     .aliases = AStringVector { "FoxRunner" },
                                     .note = "Чат, где она шалит." });
    saveEntry(diary, "1000", "FoxRunner написала в чате.");
    saveEntry(diary, "1100", "Лиса Хитрюга была озорной.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    // by alias: the page's text carries no foxrunner, the entry does - the page still comes first
    auto byAlias = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                             {"pattern", AJson()},
                                                                             {"any_of", AJson::Array { "foxrunner" }},
                                                                             {"max_results", AJson()},
                                                                           })));
    ASSERT_NE(byAlias.find("## [[Лиса Хитрюга]]"), AString::NPOS) << "result = " << byAlias;
    ASSERT_NE(byAlias.find("## [[1000]]"), AString::NPOS) << "result = " << byAlias;
    EXPECT_LT(byAlias.find("## [[Лиса Хитрюга]]"), byAlias.find("## [[1000]]")) << "result = " << byAlias;
    // the page is not a content match but it counts as matched, the same way it counts in shown
    EXPECT_TRUE(byAlias.contains("notes_matched=\"2\" shown=\"2\"")) << "result = " << byAlias;

    // by the compact comparison: the run-together spelling names the page; the entry that spells the name with a
    // space matches through the flexible separators, the page still comes first
    auto compact = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                              {"pattern", AJson()},
                                                                              {"any_of", AJson::Array { "ЛИСА-ХИТРЮГА" }},
                                                                              {"max_results", AJson()},
                                                                            })));
    EXPECT_TRUE(compact.contains("## [[Лиса Хитрюга]]")) << "result = " << compact;
    EXPECT_TRUE(compact.contains("notes_matched=\"2\" shown=\"2\"")) << "result = " << compact;
    EXPECT_LT(compact.find("## [[Лиса Хитрюга]]"), compact.find("## [[1100]]")) << "result = " << compact;
    EXPECT_FALSE(compact.contains("## [[1000]]")) << "result = " << compact;
}

TEST(DiaryGrepTest, NavigationalDoesNotFireForTwoTerms) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    AString filler;
    for (int i = 0; i < 40; ++i) {
        filler += "токен{} "_format(i);
    }
    // the page's title is exactly the two words joined and carries both of them, so it matches the query and earns
    // the name bonus - but no navigational promotion: the entry that carries each term twice stands above it
    diary.pages().save(Pages::Page { .title = "Парк и белка", .note = filler + "Загадка." });
    saveEntry(diary, "Парк и белка рядом", "Парк и белка. Белка и парк.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    for (const auto& mode : AJson::Array {
                               AJson::Object { {"all_of", AJson::Array { "парк", "белк" }} },
                               AJson::Object { {"any_of", AJson::Array { "парк", "белк" }} },
                             }) {
        auto args = mode;
        args["max_results"] = AJson();
        auto result = util::await_synchronously(tool.handler(ctxFor(tools, args)));
        EXPECT_TRUE(result.contains("## [[Парк и белка]]")) << "result = " << result;
        ASSERT_NE(result.find("## [[Парк и белка рядом]]"), AString::NPOS) << "result = " << result;
        EXPECT_LT(result.find("## [[Парк и белка рядом]]"), result.find("## [[Парк и белка]]"))
            << "result = " << result;
    }
}

TEST(DiaryGrepTest, NavigationalPatternLiteralVsRegex) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    diary.pages().save(Pages::Page { .title = "Белка", .note = "Соседка сверху." });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    // a literal single-term pattern fires: the page is a candidate through its own title
    auto literal = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "белка"} })));
    EXPECT_TRUE(literal.contains("## [[Белка]]")) << "result = " << literal;
    EXPECT_TRUE(literal.contains("notes_matched=\"1\"")) << "result = " << literal;
    EXPECT_TRUE(literal.contains("shown=\"1\"")) << "result = " << literal;

    // a regular expression does not fire navigational and matches nothing here (grep is a substring search)
    auto regex = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "бел.*"} })));
    EXPECT_FALSE(regex.contains("## [[Белка]]")) << "result = " << regex;
    EXPECT_TRUE(regex.contains("No notes contain")) << "result = " << regex;
}

// The navigational hit's passage is the page's first line, byte for byte. The line is longer than the small-string
// limit on purpose: a view into the split's temporary vector would surface as foreign bytes at the start of the
// passage (the freed buffer's heap bookkeeping) instead of the text.
TEST(DiaryGrepTest, NavigationalPassageIsExactFirstLine) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    const AString firstLine = "Лиса улыбнулась, достала блокнот и спросила, где живёт Белка.";
    diary.pages().save(Pages::Page { .title = "Лиса",
                                     .aliases = AStringVector { "Лисичка" },
                                     .note = firstLine + "\nПродолжение страницы." });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    // the alias names the page while its text carries none of the terms: the navigational branch shows the first
    // line as the passage
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"any_of", AJson::Array { "лисичка" }},
                                                                            {"max_results", AJson()},
                                                                          })));
    ASSERT_NE(result.find("## [[Лиса]]"), AString::NPOS) << "result = " << result;
    EXPECT_NE(result.find(firstLine), AString::NPOS) << "result = " << result;
}

// The six listing defects of the reference runs, as tests. Fictional cast only.

// D1: a run of separators in a term (a space, -, _, .) matches a space, a hyphen, an underscore, a dot or
// nothing in the note: the way the question spells a name is not the way the notes spell it.
TEST(DiaryGrepTest, SeparatorRunInTermMatchesAnySeparator) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Встреча с Лиса Хитрюга состоялась.");
    saveEntry(diary, "1100", "Чат лиса_хитрюга шумел.");
    saveEntry(diary, "1200", "Письмо лиса.хитрюга ушло.");
    saveEntry(diary, "1300", "Слово лисахитрюга без черточки.");
    saveEntry(diary, "1400", "Ничего похожего тут нет.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"all_of", AJson::Array { "лиса-хитрюга" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.contains("notes_matched=\"4\"")) << "result = " << result;
    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    // the passage bolds the spelling the note uses, not the term as written
    EXPECT_TRUE(result.contains("**Лиса Хитрюга**")) << "result = " << result;
    EXPECT_TRUE(result.contains("**лиса_хитрюга**")) << "result = " << result;
    EXPECT_TRUE(result.contains("**лиса.хитрюга**")) << "result = " << result;
    EXPECT_TRUE(result.contains("**лисахитрюга**")) << "result = " << result;
    EXPECT_FALSE(result.contains("## [[1400]]")) << "result = " << result;
}

// The expansion is bounded: of a term's separator runs only the first two are flexible, the rest stay as
// written - a three-run term does not turn into every possible spelling.
TEST(DiaryGrepTest, SeparatorExpansionCappedAtTwoRuns) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Смена 2026 07 08-09 прошла.");
    saveEntry(diary, "1100", "Смена 2026-07-08-09 прошла.");
    saveEntry(diary, "1200", "Смена 2026-07-08 09 прошла.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"all_of", AJson::Array { "2026-07-08-09" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
    EXPECT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    EXPECT_NE(result.find("## [[1100]]"), AString::NPOS) << "result = " << result;
    EXPECT_FALSE(result.contains("## [[1200]]")) << "result = " << result;
}

// D2: among the lines that carry the terms a content line wins over the title line - the note's own name (a
// digest's `# title` line included) hides the line that states the fact.
TEST(DiaryGrepTest, ContentLineWinsOverTitleLine) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("diary_grep_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "2026-04-24 00-56-47 Мефодий и Прохор",
              "**Мефодий и Прохор**\nМефодий и Прохор чинили забор у Лары.");
    writeDigest(diaryDir, "digest-L1-0009 Мефодий", "Мефодий\n# Мефодий\nМефодий чинил забор с Прохором.\n");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"all_of", AJson::Array { "мефодий", "прохор" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    // the entry: both lines carry both terms, the title line is not the passage
    EXPECT_TRUE(result.contains("**Мефодий** и **Прохор** чинили забор у Лары.")) << "result = " << result;
    EXPECT_FALSE(result.contains("\n\n**Мефодий и Прохор**\n\n")) << "result = " << result;
    EXPECT_FALSE(result.contains("## [[1000]]")) << "result = " << result;
    // the digest: its bare title and its `# title` line are titles, the content line wins
    ASSERT_NE(result.find("## [[digest-L1-0009 Мефодий]]"), AString::NPOS) << "result = " << result;
    EXPECT_TRUE(result.contains("**Мефодий** чинил забор с **Прохор**ом.")) << "result = " << result;
}

// D3: the navigational page that is not a candidate shows its first line that is not the bare title.
TEST(DiaryGrepTest, NavigationalPageShowsItsFirstContentLine) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    diary.pages().save(Pages::Page { .title = "Лара Ильина",
                                     .aliases = AStringVector { "Лисичка" },
                                     .note = "Лара Ильина\nНастоящий житель леса с камерой." });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"any_of", AJson::Array { "лисичка" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    ASSERT_NE(result.find("## [[Лара Ильина]]"), AString::NPOS) << "result = " << result;
    EXPECT_TRUE(result.contains("Настоящий житель леса")) << "result = " << result;
    EXPECT_FALSE(result.contains("## [[Лара Ильина]]\n\nЛара Ильина\n\n")) << "result = " << result;
}

// D4: the compact form of a name strips every character that is not a letter or a digit, so a handle typed
// without the @ names its page; two pages that collide resolve by the vault's order, as any duplicate.
TEST(DiaryGrepTest, AliasWithLeadingAtNavigatesWithoutTheAt) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    diary.pages().save(Pages::Page { .title = "Лара Ильина",
                                     .aliases = AStringVector { "@lara77" },
                                     .note = "Настоящий житель леса с камерой." });
    saveEntry(diary, "1000", "Написала @lara77 вечером.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"any_of", AJson::Array { "lara77" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    ASSERT_NE(result.find("## [[Лара Ильина]]"), AString::NPOS) << "result = " << result;
    EXPECT_LT(result.find("## [[Лара Ильина]]"), result.find("## [[1000]]")) << "result = " << result;
}

// D4, the collision check: two pages whose compact forms are equal keep the deterministic vault order - the
// first named page is the navigational one, exactly one page is inserted.
TEST(DiaryGrepTest, CompactCollisionResolvesByVaultOrder) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    diary.pages().save(Pages::Page { .title = "Мефодий", .note = "Настоящий дядя Мефодий." });
    diary.pages().save(Pages::Page { .title = "Прохор",
                                     .aliases = AStringVector { "@мефодий" },
                                     .note = "Настоящий дядя Прохор." });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"any_of", AJson::Array { "мефодий" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    // «Мефодий» comes first in the vault order (the titles are sorted): its page is the navigational one
    ASSERT_NE(result.find("## [[Мефодий]]"), AString::NPOS) << "result = " << result;
    EXPECT_TRUE(result.startsWith("<diary_grep")) << "result = " << result;
    const auto headingEnd = result.find(">\n");
    ASSERT_NE(headingEnd, AString::NPOS) << "result = " << result;
    EXPECT_EQ(result.find("## [[Мефодий]]"), headingEnd + 2) << "result = " << result;
    EXPECT_TRUE(result.contains("notes_matched=\"1\" shown=\"1\"")) << "result = " << result;
}

// D5: notes_matched and shown count the same population - the navigational page that is not a content match
// counts in both.
TEST(DiaryGrepTest, NavigationalPageCountedInMatchedAndShown) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    diary.pages().save(Pages::Page { .title = "Лара Ильина",
                                     .aliases = AStringVector { "Лисичка" },
                                     .note = "Настоящий житель леса с камерой." });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"any_of", AJson::Array { "лисичка" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    // one hit is shown, the navigational page, and it counts as matched too
    EXPECT_TRUE(result.contains("notes_matched=\"1\" shown=\"1\"")) << "result = " << result;
}

// D6: the no-hit message spells the terms the way the header of a result does, so the model sees they were
// separate terms, not one phrase.
TEST(DiaryGrepTest, NoHitMessageListsTheTermsLikeTheHeader) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы пошли в парк.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto anyOf = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                          {"pattern", AJson()},
                                                                          {"any_of", AJson::Array { "Лара", "Незнакомец" }},
                                                                          {"max_results", AJson()},
                                                                        })));
    EXPECT_TRUE(anyOf.contains("No notes contain any_of=\"Лара, Незнакомец\" terms_total=\"2\".")) << "result = " << anyOf;

    auto allOf = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                          {"pattern", AJson()},
                                                                          {"all_of", AJson::Array { "Лара", "Незнакомец" }},
                                                                          {"max_results", AJson()},
                                                                        })));
    EXPECT_TRUE(allOf.contains("No notes contain all_of=\"Лара, Незнакомец\".")) << "result = " << allOf;

    auto pattern = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "музей"} })));
    EXPECT_TRUE(pattern.contains("No notes contain pattern=\"музей\".")) << "result = " << pattern;
}

// The snippet is the line the hit was ranked by: the first line that satisfies the query on its own (carries all
// the all_of terms); when no line does, the line with the most distinct terms.
TEST(DiaryGrepTest, SnippetByCoLineElseMostTerms) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Мы гуляли в парке до темноты.\nА Белка сидела в том же парке и ждала хозяина.");
    saveEntry(diary, "2000", "Про парк заметка.\nА ещё про белку.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"all_of", AJson::Array { "парк", "белк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    // the entry whose second line holds both terms shows that line, with both words in bold
    EXPECT_TRUE(result.contains("А **Белк**а сидела в том же **парк**е и ждала хозяина.")) << "result = " << result;
    EXPECT_FALSE(result.contains("Мы гуляли в парке до темноты.")) << "result = " << result;
    // no line carries both terms: the passage covers them with two lines, the one with a term first
    EXPECT_TRUE(result.contains("Про **парк** заметка.\nА ещё про **белк**у.")) << "result = " << result;
}

// A term that stands inside `[[target]]` bolds the whole link: the model opens what it sees.
TEST(DiaryGrepTest, LinkWrappedTermBoldedWhole) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Соседка рассказала мне про [[Лиса]].");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "лиса"} })));

    EXPECT_TRUE(result.contains("Соседка рассказала мне про **[[Лиса]]**.")) << "result = " << result;
    EXPECT_FALSE(result.contains("**Лиса**")) << "result = " << result;
}

// A term inside the visible alias of `[[target|alias]]` bolds the alias only; a term that stands in the target
// bolds the whole link, whatever the alias shows.
TEST(DiaryGrepTest, AliasLinkBoldedAlias) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Пришёл [[Лиса|лисичка]] с тортом. Ушёл [[Лиса|лисичка]] без торта.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "лисичка"} })));

    EXPECT_EQ(countOccurrences(result, "[[Лиса|**лисичка**]]"), 2) << "result = " << result;
    EXPECT_FALSE(result.contains("**[[Лиса")) << "result = " << result;

    // the term stands in the target while the alias shows something else: the whole link is bolded
    auto target = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "лиса"} })));
    EXPECT_EQ(countOccurrences(target, "**[[Лиса|лисичка]]**"), 2) << "result = " << target;
    EXPECT_FALSE(target.contains("[[Лиса|**лисичка**]]")) << "result = " << target;
}

// A term that carries a digit (a handle, as the demo showed) is bolded only as a whole word: inside the longer
// handle the match keeps the word whole, and the note is still a hit.
TEST(DiaryGrepTest, ATermWithADigitBoldedOnlyAsAWholeWord) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Писал мне @Мефодий77Прохоров всю ночь.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "мефодий77"} })));

    EXPECT_TRUE(result.contains("@Мефодий77Прохоров")) << "result = " << result;
    EXPECT_FALSE(result.contains("**Мефодий77**")) << "result = " << result;
}

// Every occurrence of the term is bolded, not only the first one.
TEST(DiaryGrepTest, SeveralOccurrencesBolded) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    saveEntry(diary, "1000", "Парк открыт. В парке пусто.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"pattern", "парк"} })));

    EXPECT_TRUE(result.contains("**Парк** открыт. В **парк**е пусто.")) << "result = " << result;
}

// A long line in a multi-term query: the rarest term anchors the first fragment, and the common term the cut
// left behind takes a fragment of its own - every term the line carries stays visible.
TEST(DiaryGrepTest, LongLineCutAroundRarestTerm) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});

    AString filler;
    for (int i = 0; i < 40; ++i) {
        filler += "токен{} "_format(i);
    }
    saveEntry(diary, "1000", "Парк гудел. " + filler + "Белка сидела на ветке.");
    saveEntry(diary, "1100", "Парк и хорёк рядом.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    // "парк" is required and carried by both matched notes; "белк" by one, "хорёк" by the other: the rarest term
    // of the hit is "белк", so the window centres on it and cuts the "парк" head away
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"all_of", AJson::Array { "парк" }},
                                                                            {"any_of", AJson::Array { "белк", "хорёк" }},
                                                                            {"max_results", AJson()},
                                                                          })));

    ASSERT_NE(result.find("## [[1000]]"), AString::NPOS) << "result = " << result;
    EXPECT_TRUE(result.contains("**Белк**а сидела на ветке.")) << "result = " << result;
    EXPECT_TRUE(result.contains("…")) << "result = " << result;
    // the common term the first window cut away takes a fragment of its own
    EXPECT_TRUE(result.contains("**Парк** гудел.")) << "result = " << result;
    EXPECT_TRUE(result.contains("токен0")) << "result = " << result;
    // the other hit shows its short line with its own terms bolded
    EXPECT_TRUE(result.contains("**Парк** и **хорёк** рядом.")) << "result = " << result;
    EXPECT_TRUE(result.contains("notes_matched=\"2\"")) << "result = " << result;
}

// The snippet survives markup: a matching line may be a [[link]] line, and the query's terms may stand
// together inside one [[target|alias]].
TEST(DiaryGrepTest, SnippetWithLinksAndTermsInsideOneAliasLink) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_snippet_links_diary"), .openAI = openAI});

    saveEntry(diary, "3000", "Лиса пришла вечером.\nСоседка [[Лиса|рыжая соседка с фотографиями]] болтала без умолку.");
    saveEntry(diary, "3001", "Белка ждала у подъезда.\n[[Лиса]] позвала Белку гулять в парк.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    // both terms stand inside the alias of one link: the line matches and the alias is bolded whole
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", AJson()},
                                                                            {"all_of", AJson::Array { "рыжая", "фотограф" }},
                                                                            {"any_of", AJson()},
                                                                            {"max_results", AJson()},
                                                                          })));
    EXPECT_TRUE(result.contains("## [[3000]]")) << "result = " << result;
    EXPECT_TRUE(result.contains("[[Лиса|**рыжая соседка с фотографиями**]] болтала без умолку."))
        << "result = " << result;
    EXPECT_FALSE(result.contains("Лиса пришла вечером.")) << "result = " << result;

    // the matching line is a [[link]] line: the snippet is that line, the link bolded whole
    result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                               {"pattern", AJson()},
                                                               {"all_of", AJson::Array { "лиса", "парк" }},
                                                               {"any_of", AJson()},
                                                               {"max_results", AJson()},
                                                             })));
    EXPECT_TRUE(result.contains("## [[3001]]")) << "result = " << result;
    EXPECT_TRUE(result.contains("**[[Лиса]]** позвала Белку гулять в **парк**.")) << "result = " << result;
    EXPECT_FALSE(result.contains("Белка ждала у подъезда.")) << "result = " << result;
}

// The combination of the two branches: a page built by the harness (page_view::build — the builder the entity
// pass and the refresh write with) is a note with many links, and diary_grep ranks it by them, above the digest
// it was drawn from and the entries its See also cites. Fictional cast.
TEST(DiaryGrepTest, HarnessBuiltPageRanksByInboundLinks) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("diary_grep_harness_page_diary");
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
    auto tool = tools::diaryGrep(diary);
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                    {"pattern", AJson()},
                                                                    {"all_of", AJson::Array { "лиса", "парк" }},
                                                                    {"any_of", AJson()},
                                                                    {"max_results", 10},
                                                                  })));

    // the page (3 inbound: three entries link it) stands above the digest (2: its source credit plus the
    // page's unit link), above the entry the digest cites (2: the digest's source link plus the page's
    // See also) and above the rest (1 each: the page's See also cites them); ties go newest first. The counts
    // drive the ranking alone: the listing shows no numbers, a hit is the link and the passage.
    EXPECT_TRUE(result.contains("notes_matched=\"6\"")) << "result = " << result;
    const auto page = result.find("## [[Лиса]]");
    const auto digest = result.find("## [[digest-L4-0001 Верх]]");
    const auto cited = result.find("## [[1739000000]]");
    const auto newest = result.find("## [[1739000003]]");
    const auto middle = result.find("## [[1739000002]]");
    const auto oldest = result.find("## [[1739000001]]");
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

// =====================================================================
// titles_by_day: the dated index - every matching diary entry as one line with its full openable name, grouped
// by day, oldest first. Pages and digests have no single day and stay out; the cap lives in the render
// function, where the tests reach it.
// =====================================================================

// The index over the fixture: five dated entries on four days (the legacy id note first), the digest and the
// page left out, max_results ignored, every line a full openable name, no card headings, no footer.
TEST(DiaryGrepTest, TitlesByDayListsEntriesOldestFirstGroupedByDay) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("diary_grep_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});
    saveTimelineFixture(diary, diaryDir);

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    // max_results = 1 must be ignored in this mode: all five entries are listed
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
                                                                            {"pattern", "полк"},
                                                                            {"max_results", 1},
                                                                            {"titles_by_day", true},
                                                                          })));

    EXPECT_TRUE(result.contains("<diary_grep pattern=\"полк\" notes_matched=\"5\" shown=\"5\" titles_by_day=\"true\">"))
        << "result = " << result;
    EXPECT_TRUE(result.contains("## 2025-02-19 — 1 entry")) << "result = " << result;
    EXPECT_TRUE(result.contains("## 2026-03-01 — 2 entries")) << "result = " << result;
    EXPECT_TRUE(result.contains("## 2026-03-02 — 1 entry")) << "result = " << result;
    EXPECT_TRUE(result.contains("## 2026-03-05 — 1 entry")) << "result = " << result;
    // the plural survives on a multi-entry day; the singular has no stray s
    EXPECT_FALSE(result.contains("1 entries")) << "result = " << result;
    EXPECT_TRUE(result.contains("2 entries")) << "result = " << result;
    EXPECT_TRUE(result.contains("- [[1740000000]]")) << "result = " << result;
    EXPECT_TRUE(result.contains("- [[2026-03-01 08-00-00 Белка и первая полка]]")) << "result = " << result;
    EXPECT_TRUE(result.contains("- [[2026-03-01 21-30-00 Белка и вторая полка]]")) << "result = " << result;
    EXPECT_TRUE(result.contains("- [[2026-03-02 09-00-00 Белка и третья полка]]")) << "result = " << result;
    EXPECT_TRUE(result.contains("- [[2026-03-05 12-00-00 Белка и четвёртая полка]]")) << "result = " << result;
    // oldest first: the legacy-id day, then the dated ones, within a day by time
    ASSERT_NE(result.find("- [[1740000000]]"), AString::NPOS) << "result = " << result;
    EXPECT_LT(result.find("- [[1740000000]]"), result.find("- [[2026-03-01 08-00-00")) << "result = " << result;
    EXPECT_LT(result.find("- [[2026-03-01 08-00-00"), result.find("- [[2026-03-01 21-30-00")) << "result = " << result;
    EXPECT_LT(result.find("2026-03-01"), result.find("2026-03-02")) << "result = " << result;
    EXPECT_LT(result.find("2026-03-02"), result.find("2026-03-05")) << "result = " << result;
    // five entry lines only: the digest and the page are not entries, no card headings and no footer
    EXPECT_EQ(countOccurrences(result, "- [["), 5) << "result = " << result;
    EXPECT_EQ(countOccurrences(result, "## [["), 0) << "result = " << result;
    EXPECT_FALSE(result.contains("digest-L1-0001")) << "result = " << result;
    EXPECT_FALSE(result.contains("## [[Полки]]")) << "result = " << result;
    EXPECT_FALSE(result.contains("open the name in [[]]")) << "result = " << result;
    EXPECT_TRUE(result.endsWith("</diary_grep>")) << "result = " << result;
}

// The cap through the render function: five entries, cap 3 - two days shown (the second cut mid-day, its header
// counts the lines listed) and a closing line naming the rest.
TEST(DiaryGrepTest, TimelineRenderCapLeavesAClosingLine) {
    const AVector<entry_tools::TimelineEntry> entries = {
        { .day = "2026-03-01", .name = "2026-03-01 08-00-00 Белка и первая полка" },
        { .day = "2026-03-01", .name = "2026-03-01 21-30-00 Белка и вторая полка" },
        { .day = "2026-03-02", .name = "2026-03-02 09-00-00 Белка и третья полка" },
        { .day = "2026-03-02", .name = "2026-03-02 18-00-00 Белка и шестая полка" },
        { .day = "2026-03-05", .name = "2026-03-05 12-00-00 Белка и четвёртая полка" },
    };
    const auto rendered = entry_tools::renderTitlesByDay(entries, 3);

    EXPECT_EQ(countOccurrences(rendered, "- [["), 3) << "rendered = " << rendered;
    EXPECT_TRUE(rendered.contains("## 2026-03-01 — 2 entries")) << "rendered = " << rendered;
    EXPECT_TRUE(rendered.contains("## 2026-03-02 — 1 entry")) << "rendered = " << rendered;
    EXPECT_FALSE(rendered.contains("2026-03-05")) << "rendered = " << rendered;
    EXPECT_TRUE(rendered.endsWith("… 2 more entries not listed\n")) << "rendered = " << rendered;
}

// The day header counts in plain English: one day with a single entry alone renders the singular.
TEST(DiaryGrepTest, TimelineDayHeaderSingularWithASingleEntry) {
    const AVector<entry_tools::TimelineEntry> entries = {
        { .day = "2026-03-07", .name = "2026-03-07 10-00-00 Белка и седьмая полка" },
    };
    const auto rendered = entry_tools::renderTitlesByDay(entries, 5);

    EXPECT_TRUE(rendered.contains("## 2026-03-07 — 1 entry\n")) << "rendered = " << rendered;
    EXPECT_FALSE(rendered.contains("entries")) << "rendered = " << rendered;
}

// titles_by_day=false and titles_by_day=null keep the card output byte-identical to the plain call.
TEST(DiaryGrepTest, TitlesByDayFalseOrNullKeepsTheCardsByteIdentical) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("diary_grep_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});
    saveTimelineFixture(diary, diaryDir);

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    const AJson plainArgs = AJson::Object { {"pattern", "полк"} };
    auto plain = util::await_synchronously(tool.handler(ctxFor(tools, plainArgs)));

    AJson falseArgs = plainArgs;
    falseArgs["titles_by_day"] = false;
    auto byFalse = util::await_synchronously(tool.handler(ctxFor(tools, falseArgs)));

    AJson nullArgs = plainArgs;
    nullArgs["titles_by_day"] = AJson();
    auto byNull = util::await_synchronously(tool.handler(ctxFor(tools, nullArgs)));

    ASSERT_NE(plain.find("## [[2026-03-01 08-00-00 Белка и первая полка]]"), AString::NPOS) << "result = " << plain;
    EXPECT_EQ(plain, byFalse);
    EXPECT_EQ(plain, byNull);
}

// misc.grep_truncation_hint: off by default (nothing added); on, the line appears exactly when the card list is
// truncated and stays away when everything is shown.
TEST(DiaryGrepTest, TruncationHintFollowsTheKnob) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("diary_grep_diary"), .openAI = openAI});
    saveEntry(diary, "1000", "Белка на полке.");
    saveEntry(diary, "1100", "Белка спит.");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};

    const AJson truncatedArgs = AJson::Object { {"pattern", "белк"}, {"max_results", 1} };

    {
        // the default (off): the truncated result ends with the footer, nothing after it
        TruncationHintGuard off(false);
        auto result = util::await_synchronously(tool.handler(ctxFor(tools, truncatedArgs)));
        EXPECT_TRUE(result.contains("notes_matched=\"2\" shown=\"1\"")) << "result = " << result;
        EXPECT_FALSE(result.contains("matching notes shown")) << "result = " << result;
        EXPECT_TRUE(result.endsWith("</diary_grep>")) << "result = " << result;
    }
    {
        // on and truncated: the hint is the last line before the closing tag
        TruncationHintGuard on(true);
        auto result = util::await_synchronously(tool.handler(ctxFor(tools, truncatedArgs)));
        EXPECT_TRUE(result.endsWith("1 of 2 matching notes shown. titles_by_day=true lists every matching entry "
                                    "as a dated index, one line each.\n</diary_grep>"))
            << "result = " << result;
    }
    {
        // on but nothing truncated: no line
        TruncationHintGuard on(true);
        const AJson allArgs = AJson::Object { {"pattern", "белк"} };
        auto result = util::await_synchronously(tool.handler(ctxFor(tools, allArgs)));
        EXPECT_TRUE(result.contains("notes_matched=\"2\" shown=\"2\"")) << "result = " << result;
        EXPECT_FALSE(result.contains("matching notes shown")) << "result = " << result;
    }
}

namespace {

    // =====================================================================
    // misc.tools_dedup: rule 3 - in the card lists a hit whose note an earlier read already put into the context is
    // the heading plus one reference line, no passage. The dated index is left as it is. The knob lives in the
    // guard: config() is a process-wide singleton shared by all suites.
    // =====================================================================

    struct ToolsDedupGuard {
        explicit ToolsDedupGuard(bool value) : saved(config().toolsDedup) {
            const_cast<Config&>(config()).toolsDedup = value;
        }
        ~ToolsDedupGuard() { const_cast<Config&>(config()).toolsDedup = saved; }
        bool saved;
    };

    // a migrated-diary entry: a date-titled note whose numeric id rides in the frontmatter, so the grep hit's name
    // (the file stem) differs from the id a reader call may have used
    void writeMigratedEntry(const APath& diaryDir, AStringView fileStem, AStringView id, AStringView body) {
        AFileOutputStream(diaryDir / "{}.md"_format(AString(fileStem)))
            << "---\nid: {}\nscore: 0\nlastUsed: \"never\"\nusageCount: 0\n---\n{}\n"_format(AString(id), AString(body));
    }

    /**
     * @brief An assistant reader call and its result - the shape a read sits in the context in.
     */
    IOpenAIChat::Session
    contextWith(const AString& id, const AString& toolName, const AString& argsJson, const AString& result) {
        IOpenAIChat::Session session;
        session << IOpenAIChat::Message {
            .role = IOpenAIChat::Message::Role::ASSISTANT,
            .content = {},
            .tool_calls = {
                IOpenAIChat::Message::ToolCall {
                  .id = id,
                  .type = "function",
                  .function = { .name = toolName, .arguments = argsJson },
                },
            },
        };
        session << IOpenAIChat::Message {
            .role = IOpenAIChat::Message::Role::TOOL,
            .content = result,
            .tool_call_id = id,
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

    constexpr auto kEntryX = "2026-03-01 08-00-00 Белка и первая полка";
    constexpr auto kEntryXId = "1739000100";
    constexpr auto kEntryXBody = "Белка сколотила первую полку.";
    constexpr auto kPage = "Полки";
    constexpr auto kPageNote = "Полки висят в коридоре.";

    /**
     * @brief Two entries matching "полк" (one migrated: the grep name differs from the id) and a page.
     */
    void saveDedupFixture(Diary& diary, const APath& diaryDir) {
        writeMigratedEntry(diaryDir, kEntryX, kEntryXId, kEntryXBody);
        saveEntry(diary, "2000", "Третья полка вышла кривой.");   // name == id: the plain shape
        diary.pages().save(Pages::Page { .title = AString(kPage), .note = AString(kPageNote) });
    }

    /**
     * @brief The context: the migrated entry opened by its id, the page opened by its title - both complete reads.
     */
    IOpenAIChat::Session dedupContext() {
        auto session = contextWith(
            "call_1",
            "diary_read",
            R"({"note": "1739000100"})",
            "<diary_entry id=\"1739000100\">\nБелка сколотила первую полку.\n</diary_entry>");
        session << contextWith(
            "call_2", "diary_read", R"({"note": "Полки"})", "<page title=\"Полки\">\nПолки висят в коридоре.\n</page>");
        return session;
    }

    // Knob off: with a context that already holds an earlier read, the cards are byte-identical to the no-context
    // output - the baseline.
    TEST(DiaryGrepTest, DedupKnobOffKeepsCardsByteIdentical) {
        auto openAI = _new<OpenAIMock>();
        auto diaryDir = makeDiaryDir("diary_grep_diary");
        Diary diary({.diaryDir = diaryDir, .openAI = openAI});
        saveDedupFixture(diary, diaryDir);
        EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

        auto tool = tools::diaryGrep(diary);
        OpenAITools tools {};

        const AJson args = AJson::Object { {"pattern", "полк"} };
        const auto withoutContext = util::await_synchronously(tool.handler(ctxFor(tools, args)));
        ToolsDedupGuard off(false);
        const auto withContext =
            util::await_synchronously(tool.handler(ctxIn(tools, args, dedupContext())));

        EXPECT_EQ(withoutContext, withContext);
    }

    // Knob on: the hits whose notes are already in the context collapse to the heading and the reference line, the
    // other hit stays a full card.
    TEST(DiaryGrepTest, DedupOnCollapsesCardsOfOpenedNotes) {
        auto openAI = _new<OpenAIMock>();
        auto diaryDir = makeDiaryDir("diary_grep_diary");
        Diary diary({.diaryDir = diaryDir, .openAI = openAI});
        saveDedupFixture(diary, diaryDir);
        EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

        auto tool = tools::diaryGrep(diary);
        OpenAITools tools {};

        ToolsDedupGuard on(true);
        const auto result =
            util::await_synchronously(tool.handler(ctxIn(tools, AJson::Object { {"pattern", "полк"} }, dedupContext())));

        // the entry opened by id (not by its grep name) is still recognised
        EXPECT_TRUE(result.contains("## [[2026-03-01 08-00-00 Белка и первая полка]]\n(already in the context above)"))
            << "result = " << result;
        EXPECT_FALSE(result.contains("сколотила")) << "result = " << result;
        // the page opened by its title collapses too
        EXPECT_TRUE(result.contains("## [[Полки]]\n(already in the context above)")) << "result = " << result;
        EXPECT_FALSE(result.contains("в коридоре")) << "result = " << result;
        // the note that is not in the context keeps its full card, passage included
        EXPECT_TRUE(result.contains("## [[2000]]")) << "result = " << result;
        EXPECT_TRUE(result.contains("Третья **полк**а вышла кривой.")) << "result = " << result;
        // the counts are untouched: the hits are compressed, not dropped
        EXPECT_TRUE(result.contains("notes_matched=\"3\" shown=\"3\"")) << "result = " << result;
    }

    // The dated index is unaffected: with the knob on, titles_by_day=true over a context that holds the reads
    // answers exactly what it answers without the context.
    TEST(DiaryGrepTest, DedupLeavesTheDatedIndexUnchanged) {
        auto openAI = _new<OpenAIMock>();
        auto diaryDir = makeDiaryDir("diary_grep_diary");
        Diary diary({.diaryDir = diaryDir, .openAI = openAI});
        saveDedupFixture(diary, diaryDir);
        EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

        auto tool = tools::diaryGrep(diary);
        OpenAITools tools {};

        const AJson args = AJson::Object { {"pattern", "полк"}, {"max_results", 1}, {"titles_by_day", true} };
        ToolsDedupGuard on(true);
        const auto withoutContext = util::await_synchronously(tool.handler(ctxFor(tools, args)));
        const auto withContext =
            util::await_synchronously(tool.handler(ctxIn(tools, args, dedupContext())));

        EXPECT_EQ(withoutContext, withContext);
        EXPECT_TRUE(withContext.contains("- [[2026-03-01 08-00-00 Белка и первая полка]]"))
        << "result = " << withContext;
        EXPECT_TRUE(withContext.contains("- [[2000]]")) << "result = " << withContext;
    }

}   // namespace

TEST(DiaryGrepTest, ListsNewestMatchingNamesWithoutExcerpts) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("diary_grep_newest"), .openAI = openAI });
    saveEntry(diary, "1738000001", "Old project\nA unique project detail");
    saveEntry(diary, "1738000002", "New project\nAnother project detail");
    diary.pages().save(Pages::Page { .title = "Project", .note = "Page content" });
    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
        {"pattern", "project"}, {"max_results", 1}, {"include_content", false}, {"newest_first", true},
    })));
    EXPECT_TRUE(result.contains("[[1738000002]]")) << result;
    EXPECT_FALSE(result.contains("[[1738000001]]")) << result;
    EXPECT_FALSE(result.contains("Another project detail")) << result;
    EXPECT_TRUE(result.contains("shown=\"1\"")) << result;
}

TEST(DiaryGrepTest, ListsExactHistoricalMatchesWithinDateRange) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("diary_grep_date_range"), .openAI = openAI });
    saveEntry(diary, "1796256000", "Project conflict");
    saveEntry(diary, "1796860800", "Project conflict later");
    saveEntry(diary, "1797984000", "Project conflict recent");
    diary.pages().save(Pages::Page { .title = "Project", .note = "Project conflict" });
    auto tool = tools::diaryGrep(diary);
    OpenAITools tools {};
    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {
        {"pattern", "project"}, {"from_date", "2026-12-03"}, {"to_date", "2026-12-10"},
        {"include_content", false}, {"newest_first", true},
    })));
    EXPECT_TRUE(result.contains("[[1796256000]]")) << result;
    EXPECT_TRUE(result.contains("[[1796860800]]")) << result;
    EXPECT_FALSE(result.contains("[[1797984000]]")) << result;
    EXPECT_FALSE(result.contains("[[Project]]")) << result;
}
