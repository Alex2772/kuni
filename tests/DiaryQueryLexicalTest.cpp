//
// Offline tests of the text query of the diary: the keyword boost and the query words that must not feed it.
//

#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include "Diary.h"
#include "OpenAIMock.h"
#include "config.h"
#include "util/await_synchronously.h"
#include "util/tokenize.h"

// no `using namespace testing` here: its `_` placeholder would clash with AUI's `_<>`

namespace {

/**
 * @brief Knobs of the keyword boost, restored when the object dies: config() is shared by all suites.
 */
struct LexicalKnobs {
    LexicalKnobs() {
        const auto& cfg = config();
        savedWeight = cfg.diaryLexicalWeight;
        savedMinRelatedness = cfg.diaryMinRelatedness;
        set(0.5f, 0.0f);
    }

    ~LexicalKnobs() { set(savedWeight, savedMinRelatedness); }

    static void set(float weight, float minRelatedness) {
        auto& cfg = const_cast<Config&>(config());
        cfg.diaryLexicalWeight = weight;
        cfg.diaryMinRelatedness = minRelatedness;
    }

    float savedWeight = 0;
    float savedMinRelatedness = 0;
};

/**
 * @brief Two entries and a query whose embedding sits closer to the first one: the keyword boost is what can put
 *        the second entry first.
 * @details
 * The diary must outlive the query results: they refer to the diary's cached entries.
 */
struct Fixture {
    APath dir = APath("test_data") / "diary_query_lexical";
    _<OpenAIMock> openAI = _new<OpenAIMock>();
    Diary diary { Diary::Init { .diaryDir = dir, .openAI = openAI } };

    Fixture() {
        if (dir.isDirectoryExists()) {
            dir.removeDirContentsRecursive();
        } else {
            dir.makeDirs();
        }
        save("1738000001", "кто такая? да так, никто особенный.", { 1.0, 0.0, 0.0 });
        save("1738000002", "лиса любит виноград.", { 0.0, 1.0, 0.0 });
        ON_CALL(*openAI, embedding(testing::_, testing::_)).WillByDefault([](auto&&...) {
            return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.9, 0.0 });
        });
    }

    void save(AString id, AString body, std::valarray<double> embedding) {
        diary.save(Diary::EntryEx {
          .id = std::move(id),
          .metadata = {
            .embedding = std::move(embedding),
          },
          .freeformBody = std::move(body),
        });
    }

    AString firstIdOf(AStringView query) {
        const auto found = util::await_synchronously(diary.query(AString(query), {}));
        return found.empty() ? AString {} : found.first().entry->id;
    }
};
}   // namespace

// By the embedding the first entry is the closer one; the keyword boost on the subject turns it around.
TEST(DiaryQueryLexicalTest, KeywordBoostRanksTheEntryNamingTheSubjectFirst) {
    LexicalKnobs knobs;
    EXPECT_EQ(Fixture().firstIdOf("лиса"), "1738000002");
}

// The stop words of a question must not boost an entry that merely contains them.
TEST(DiaryQueryLexicalTest, StopWordsOfTheQuestionGiveNoBoost) {
    LexicalKnobs knobs;
    EXPECT_EQ(Fixture().firstIdOf("Кто такая лиса?"), "1738000002");
}

// Without the boost the embedding alone decides: the first entry is the closer one.
TEST(DiaryQueryLexicalTest, ZeroWeightLeavesTheEmbeddingOrder) {
    LexicalKnobs knobs;
    LexicalKnobs::set(0.0f, 0.0f);
    EXPECT_EQ(Fixture().firstIdOf("лиса"), "1738000001");
}

// The caller may have the query embedding already (entry_search embeds the query once for the entries and the
// digests): the (text, embedding) overload must give the same keyword boost, with no embedding request of its own.
TEST(DiaryQueryLexicalTest, TextWithEmbeddingOverloadKeepsTheKeywordBoost) {
    LexicalKnobs knobs;
    Fixture f;
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).Times(0);
    const auto found =
        util::await_synchronously(f.diary.query("лиса", std::valarray<double> { 1.0, 0.9, 0.0 }, {}));
    ASSERT_FALSE(found.empty());
    EXPECT_EQ(found.first().entry->id, "1738000002");
}

// The bodies carry `[[…]]` links now (the save path adds them in code): the brackets and the pipe are separators
// like any others, so a name inside a link — target or alias — still feeds the keyword boost.
TEST(DiaryQueryLexicalTest, TokenizeSeesTheWordsInsideLinks) {
    const auto tokens = util::tokenize("[[Лиса|Пётр Смирнов]] сидела на шпаке и очень громко мурчала");
    EXPECT_TRUE(tokens.contains("Лиса"));
    EXPECT_TRUE(tokens.contains("Пётр"));
    EXPECT_TRUE(tokens.contains("Смирнов"));
    EXPECT_TRUE(tokens.contains("сидела"));
    // ASCII folds as usual
    const auto ascii = util::tokenize("[[Anna moved to Prague|няша]] встретила Goofy");
    EXPECT_TRUE(ascii.contains("anna"));
    EXPECT_TRUE(ascii.contains("goofy"));
}

/**
 * @brief Knob of misc.search_inflection, restored when the object dies: config() is shared by all suites.
 */
struct InflectionKnob {
    explicit InflectionKnob(bool value) : saved(config().searchInflection) {
        const_cast<Config&>(config()).searchInflection = value;
    }
    ~InflectionKnob() { const_cast<Config&>(config()).searchInflection = saved; }
    bool saved;
};

/**
 * @brief The closer entry by embedding holds nothing of the query's word; the farther one holds the given
 *        body - the lexical boost is what can put it first. The diary must outlive the query results.
 */
struct StemFixture {
    explicit StemFixture(AString distantBody) : dir(APath("test_data") / "diary_query_lexical_stems") {
        if (dir.isDirectoryExists()) {
            dir.removeDirContentsRecursive();
        } else {
            dir.makeDirs();
        }
        save("1738000001", "кто такая? да так, никто особенный.", { 1.0, 0.0, 0.0 });
        save("1738000002", std::move(distantBody), { 0.0, 1.0, 0.0 });
        ON_CALL(*openAI, embedding(testing::_, testing::_)).WillByDefault([](auto&&...) {
            return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.9, 0.0 });
        });
    }

    void save(AString id, AString body, std::valarray<double> embedding) {
        diary.save(Diary::EntryEx {
          .id = std::move(id),
          .metadata = {
            .embedding = std::move(embedding),
          },
          .freeformBody = std::move(body),
        });
    }

    AString firstIdOf(AStringView query) {
        const auto found = util::await_synchronously(diary.query(AString(query), {}));
        return found.empty() ? AString {} : found.first().entry->id;
    }

    APath dir;
    _<OpenAIMock> openAI = _new<OpenAIMock>();
    Diary diary { Diary::Init { .diaryDir = dir, .openAI = openAI } };
};

// misc.search_inflection in the lexical boost: with the flag on, the entry holding another form of the query
// word («картотека» written «картотеку») is boosted above the closer-by-embedding entry that holds nothing of
// the word.
TEST(DiaryQueryLexicalTest, InflectedFormBoostsTheEntryWhenTheFlagIsOn) {
    LexicalKnobs knobs;
    InflectionKnob inflection(true);
    StemFixture fixture("завела картотеку у окна.");
    EXPECT_EQ(fixture.firstIdOf("картотека"), "1738000002");
}

// With the flag off the lexical boost matches exact tokens only: the inflected form gives no boost and the
// embedding order stays.
TEST(DiaryQueryLexicalTest, InflectedFormGivesNoBoostWhenTheFlagIsOff) {
    LexicalKnobs knobs;
    InflectionKnob inflection(false);
    StemFixture fixture("завела картотеку у окна.");
    EXPECT_EQ(fixture.firstIdOf("картотека"), "1738000001");
}

// A stem matches only as the beginning of a longer word: the entry's «ветк» is the query's «ветка» minus its
// last codepoint as a truncated whole word, so no letter follows it and there is no boost even with the flag
// on. («ветка» has exactly one stem: of five codepoints only the one-codepoint trim survives.)
TEST(DiaryQueryLexicalTest, StemDoesNotMatchATruncatedWholeWord) {
    LexicalKnobs knobs;
    InflectionKnob inflection(true);
    StemFixture fixture("завела ветк у окна.");
    EXPECT_EQ(fixture.firstIdOf("ветка"), "1738000001");
}

// Two notes with bit-identical embeddings and the same lexical overlap tie on relatedness exactly; the order
// used to be whatever the unstable sort left, and is now the entry_grep order - the newer note (the larger
// name) first, whichever way the directory is read.
TEST(DiaryQueryLexicalTest, ExactTiesListNewerFirst) {
    LexicalKnobs knobs;
    auto dir = APath("test_data") / "diary_query_lexical_ties";
    if (dir.isDirectoryExists()) {
        dir.removeDirContentsRecursive();
    } else {
        dir.makeDirs();
    }
    _<OpenAIMock> openAI = _new<OpenAIMock>();
    Diary diary { Diary::Init { .diaryDir = dir, .openAI = openAI } };
    const std::valarray<double> same { 1.0, 0.0, 0.0 };
    diary.save(Diary::EntryEx { .id = "1738000001", .metadata = { .embedding = same }, .freeformBody = "ветка у окна." });
    diary.save(Diary::EntryEx { .id = "1738000002", .metadata = { .embedding = same }, .freeformBody = "ветка у забора." });
    ON_CALL(*openAI, embedding(testing::_, testing::_)).WillByDefault([same](auto&&...) {
        return AFuture<std::valarray<double>>(same);
    });

    const auto found = util::await_synchronously(diary.query("ветка", {}));
    ASSERT_EQ(found.size(), 2);
    EXPECT_EQ(found[0].entry->id, "1738000002");
    EXPECT_EQ(found[1].entry->id, "1738000001");
}

// Two notes whose relatedness differs by about 1e-9 print the same four decimals: the endpoint is not
// bit-reproducible and a re-embed moves the value at that scale, so the listing quantises to the printed
// precision and orders the tie by id - while a real difference (here about 1e-3) still ranks by relatedness.
TEST(DiaryQueryLexicalTest, RelatednessNoiseBelowThePrintedPrecisionDoesNotOrderTheList) {
    auto dir = APath("test_data") / "diary_query_lexical_noise";
    if (dir.isDirectoryExists()) {
        dir.removeDirContentsRecursive();
    } else {
        dir.makeDirs();
    }
    _<OpenAIMock> openAI = _new<OpenAIMock>();
    Diary diary { Diary::Init { .diaryDir = dir, .openAI = openAI } };
    // the query below is passed as the vector { 1.0, 0.0, 0.0 }: the notes carry stored vectors whose cosines
    // to it sit within 1e-9 (the pair) and about 1e-3 apart (the third)
    diary.save(Diary::EntryEx {
      .id = "1738000001",
      .metadata = { .embedding = std::valarray<double> { 1.0, 0.1, 0.0 } },
      .freeformBody = "запись номер один." });
    diary.save(Diary::EntryEx {
      .id = "1738000002",
      .metadata = { .embedding = std::valarray<double> { 1.0, 0.10000001, 0.0 } },
      .freeformBody = "запись номер два." });
    diary.save(Diary::EntryEx {
      .id = "1738000003",
      .metadata = { .embedding = std::valarray<double> { 1.0, 0.11, 0.0 } },
      .freeformBody = "запись номер три." });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    const auto found = util::await_synchronously(diary.query(std::valarray<double> { 1.0, 0.0, 0.0 }, { .maxEntryCount = 10 }));
    ASSERT_EQ(found.size(), 3);
    // the 1e-9 pair prints equal and lists by id, the newer note first
    EXPECT_EQ(found[0].entry->id, "1738000002");
    EXPECT_EQ(found[1].entry->id, "1738000001");
    // the 1e-3 difference is real and still ranks first
    EXPECT_EQ(found[2].entry->id, "1738000003");
}
