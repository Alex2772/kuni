#include "util/diary_piece.h"
#include "AUI/IO/APath.h"
#include "Diary.h"
#include "OpenAIMock.h"
#include "util/await_synchronously.h"
#include "util/diary_save_entries.h"

#include <gmock/gmock.h>

// =====================================================================
// sanitizeDiaryPiece – keeping leaked tool-call markup out of the diary
// =====================================================================

TEST(DiaryPieceUnit, DsmlWrapperTextSurvives) {
    auto sanitized = util::sanitizeDiaryPiece(
        "<｜DSML｜tool_calls>\n"
        "<｜DSML｜invoke name=\"save_diary_page\">\n"
        "<｜DSML｜parameter name=\"text\">\n"
        "Первая запись: сегодня хорошая погода и мы гуляли по парку, ели мороженое и смеялись!\n"
        "</｜DSML｜parameter>\n"
        "</｜DSML｜invoke>\n"
        "</｜DSML｜tool_calls>\n");

    EXPECT_EQ(sanitized.tokensRemoved, 6);
    EXPECT_EQ(sanitized.text, "Первая запись: сегодня хорошая погода и мы гуляли по парку, ели мороженое и смеялись!");
}

TEST(DiaryPieceUnit, DsmlDoubleBarSpelling) {
    auto sanitized = util::sanitizeDiaryPiece(
        "<｜｜DSML｜｜tool_calls｜｜>\nтекст записи про хорька, который уснул на клавиатуре ноутбука\n</｜｜DSML｜｜tool_calls｜｜>");

    EXPECT_EQ(sanitized.tokensRemoved, 2);
    EXPECT_EQ(sanitized.text, "текст записи про хорька, который уснул на клавиатуре ноутбука");
}

TEST(DiaryPieceUnit, AsciiSpecialTokens) {
    auto sanitized = util::sanitizeDiaryPiece("Запись <|im_start|> про море и закат <|im_end|> на берегу");

    EXPECT_EQ(sanitized.tokensRemoved, 2);
    EXPECT_EQ(sanitized.text, "Запись про море и закат на берегу");
}

TEST(DiaryPieceUnit, ThinkAndToolCallTags) {
    auto sanitized = util::sanitizeDiaryPiece(
        "<think>\nрассуждения модели\n</think>\n<tool_call>\n{\"name\": \"ask\"}\n</tool_call>\nЗапись про дождь за окном и тёплый чай");

    EXPECT_EQ(sanitized.tokensRemoved, 4);
    EXPECT_EQ(sanitized.text, "рассуждения модели\n{\"name\": \"ask\"}\nЗапись про дождь за окном и тёплый чай");
}

TEST(DiaryPieceUnit, PlainTextOnlyTrimmed) {
    auto sanitized = util::sanitizeDiaryPiece("  \nЗапись про утренний кофе и тишину в квартире\n  ");

    EXPECT_EQ(sanitized.tokensRemoved, 0);
    EXPECT_EQ(sanitized.text, "Запись про утренний кофе и тишину в квартире");
}

TEST(DiaryPieceUnit, MarkupOnlyPieceBecomesEmpty) {
    auto sanitized = util::sanitizeDiaryPiece("<｜DSML｜tool_calls>\n</｜DSML｜tool_calls>\n");

    EXPECT_EQ(sanitized.tokensRemoved, 2);
    EXPECT_TRUE(sanitized.text.empty());
}

TEST(DiaryPieceUnit, CyrillicAndEmojiSurviveByteForByte) {
    AStringView original = "Кот 🐈 сидит на окне, а за окном идёт снег ❄️ и вечерний город светит 🌃";
    auto sanitized = util::sanitizeDiaryPiece(original);

    EXPECT_EQ(sanitized.tokensRemoved, 0);
    EXPECT_EQ(sanitized.text, original);
}

TEST(DiaryPieceUnit, OrdinaryMarkdownUntouched) {
    AStringView original = "**bold** and <br> tag\n\n```\ncode <with> angle brackets\n```\n";
    auto sanitized = util::sanitizeDiaryPiece(original);

    EXPECT_EQ(sanitized.tokensRemoved, 0);
    EXPECT_EQ(sanitized.text, "**bold** and <br> tag\n\n```\ncode <with> angle brackets\n```");
}

TEST(DiaryPieceUnit, UnterminatedAngleBracketIsPlainText) {
    AStringView original = "сравнение: 5 < 7, а 2 + 2 = 4";
    auto sanitized = util::sanitizeDiaryPiece(original);

    EXPECT_EQ(sanitized.tokensRemoved, 0);
    EXPECT_EQ(sanitized.text, original);
}

TEST(DiaryPieceUnit, WhitespaceTidiedAroundInlineToken) {
    EXPECT_EQ(util::sanitizeDiaryPiece("левый <｜DSML｜x> правый").text, "левый правый");
    EXPECT_EQ(util::sanitizeDiaryPiece("левый<｜DSML｜x> правый").text, "левый правый");
    EXPECT_EQ(util::sanitizeDiaryPiece("левый <｜DSML｜x>правый").text, "левый правый");
}

TEST(DiaryPieceUnit, FirstLineIsStillTheTitle) {
    auto sanitized = util::sanitizeDiaryPiece(
        "<｜DSML｜invoke name=\"save_diary_page\">\n"
        "<｜DSML｜parameter name=\"text\">\n"
        "Прогулка по набережной\n"
        "Мы дошли до реки и посмотрели на корабли, потом ели мороженое.\n"
        "</｜DSML｜parameter>\n"
        "</｜DSML｜invoke>\n");

    EXPECT_EQ(sanitized.tokensRemoved, 4);
    ASSERT_FALSE(sanitized.text.empty());
    EXPECT_EQ(sanitized.text.split('\n').first(), "Прогулка по набережной");
}

// =====================================================================
// diarySaveEntries – a markup-only piece is not stored
// =====================================================================

TEST(DiaryPieceUnit, MarkupOnlyPieceIsNotStored) {
    APath("/tmp/kuni_test_diary_piece").removeFileRecursive();

    auto openAI = _new<OpenAIMock>();
    Diary diary { Diary::Init {
        .diaryDir = "/tmp/kuni_test_diary_piece",
        .openAI = openAI,
    } };
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .Times(1)   // the markup-only piece is skipped before the embedding call
        .WillRepeatedly([](auto&&...) { return AFuture<std::valarray<double>>(std::valarray<double>(0.0, 3)); });

    auto entries = util::await_synchronously(util::diarySaveEntries(
        diary,
        "<｜DSML｜tool_calls>\n"
        "<｜DSML｜invoke name=\"save_diary_page\">\n"
        "</｜DSML｜invoke>\n"
        "</｜DSML｜tool_calls>\n"
        "---\n"
        "Нормальная запись про прогулку по вечернему парку и разговоры о будущем"));

    ASSERT_EQ(entries.size(), 1);
    EXPECT_EQ(entries.front().freeformBody, "Нормальная запись про прогулку по вечернему парку и разговоры о будущем");
}

// =====================================================================
// diarySaveEntries – the tail must survive the 2-argument wrapper
// =====================================================================

namespace {

/**
 * @brief An embedding answer that is not ready yet: the test resolves it by hand.
 * @details
 * The resolver is grabbed in the constructor body (AFuture::create runs its body on the calling
 * thread), the same way ManualSleeperGate does it in SleepConsolidationUnitTest. While the answer
 * is pending, the save coroutine stays suspended inside the embedding call — so the 2-argument
 * wrapper returns (and its temporaries die) before the coroutine resumes.
 */
struct DeferredEmbeddingGate {
    AFuture<std::valarray<double>> future = nullptr;
    AOptional<AFuture<std::valarray<double>>::Resolver> mResolver;

    DeferredEmbeddingGate() {
        future = AFuture<std::valarray<double>>::create(
            [this](AFuture<std::valarray<double>>::Resolver resolver) { mResolver = std::move(resolver); });
    }

    void complete(std::valarray<double> value) { mResolver->supplyValue(std::move(value)); }
};

}   // namespace

TEST(DiaryPieceUnit, WrapperReturnsBeforeTheSaveCoroutineResumes) {
    APath("/tmp/kuni_test_diary_piece_tail").removeFileRecursive();

    auto openAI = _new<OpenAIMock>();
    Diary diary { Diary::Init {
        .diaryDir = "/tmp/kuni_test_diary_piece_tail",
        .openAI = openAI,
    } };

    DeferredEmbeddingGate gate;
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .Times(1)   // the diary is empty: the plagiarism check has no entries to embed
        .WillRepeatedly([&gate](auto&&...) { return gate.future; });

    // the wrapper is a plain function, not a coroutine: it must return while the save coroutine is
    // suspended inside the deferred embedding call — everything it passed by reference is gone by
    // the time the coroutine resumes
    auto future = util::diarySaveEntries(
        diary,
        "Нормальная запись про вечер, когда кот свернулся клубком на подоконнике и уснул под тёплым пледом");

    gate.complete(std::valarray<double>(0.0, 3));
    auto entries = util::await_synchronously(future);

    ASSERT_EQ(entries.size(), 1);
    EXPECT_EQ(entries.front().freeformBody,
              "Нормальная запись про вечер, когда кот свернулся клубком на подоконнике и уснул под тёплым пледом");
}
