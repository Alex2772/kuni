//
// Tests of the inflection stems behind misc.search_inflection: a letters-only term of at least five codepoints
// also matches its stems - the term without its last one or two codepoints, at least four remaining - as the
// beginning of a longer word. With the key off, and for short, digit-carrying or separator-carrying terms, the
// match stays exact; the separator spellings of a term work the same with the key on and off. Fictional cast
// and common nouns only.
//

#include "tools/search_passage.h"

#include "tools/entry_common.h"
#include "tools/entry_grep.h"
#include "tools/entry_search.h"

#include "../OpenAIMock.h"
#include "../common.h"
#include "AUI/Thread/AAsyncHolder.h"
#include "AUI/Thread/AEventLoop.h"
#include "config.h"
#include "util/await_synchronously.h"

#include <gmock/gmock.h>

using namespace testing;

namespace {

search_passage::TermVariants variantsOf(AStringView term, bool inflection) {
    return search_passage::makeTermVariants(entry_tools::foldCase(term), inflection);
}

bool contains(AStringView text, AStringView term, bool inflection) {
    return search_passage::containsVariant(entry_tools::foldCase(text), variantsOf(term, inflection));
}

APath makeDiaryDir(AStringView name) {
    auto dir = APath("test_data") / AString(name);
    if (dir.isDirectoryExists()) {
        dir.removeDirContentsRecursive();
    } else {
        dir.makeDirs();
    }
    return dir;
}

OpenAITools::Ctx ctxFor(OpenAITools& tools, AJson args) {
    return OpenAITools::Ctx {
        .tools = tools,
        .args = std::move(args),
        .temporaryContext = emptySession(),
        .allToolCalls = noToolCalls(),
    };
}

/**
 * @brief Sets misc.search_inflection for the scope of the object: config() is a process-wide singleton shared by
 *        all suites, so the previous value is restored when the guard dies.
 */
struct SearchInflectionGuard {
    explicit SearchInflectionGuard(bool value) : saved(config().searchInflection) {
        const_cast<Config&>(config()).searchInflection = value;
    }
    ~SearchInflectionGuard() { const_cast<Config&>(config()).searchInflection = saved; }
    bool saved;
};
}   // namespace

// The shape of the stems: both trims of a nine-codepoint term, the one-codepoint trim of a five-codepoint one,
// and no stems at all for a short, digit-carrying or separator-carrying term, or with the key off.
TEST(SearchPassageTest, StemSpellingsOfATerm) {
    EXPECT_EQ(variantsOf("картотека", true).stems, AVector<AString>({ "картотек", "картоте" }));
    EXPECT_EQ(variantsOf("ветка", true).stems, AVector<AString>({ "ветк" }));

    EXPECT_TRUE(variantsOf("картотека", false).stems.empty());     // the key off
    EXPECT_TRUE(variantsOf("лиса", true).stems.empty());           // 4 codepoints: too short
    EXPECT_TRUE(variantsOf("юзер123", true).stems.empty());        // a digit is not a letter
    EXPECT_TRUE(variantsOf("лиса-хитрюга", true).stems.empty());   // a separator is not a letter
}

// A query word in one form finds the note carrying it in another form only while the key is on: the exact
// spelling «картотека» does not occur in «картотеки», the stem «картотек» does.
TEST(SearchPassageTest, StemFindsTheInflectedFormOnlyWhenTheKeyIsOn) {
    EXPECT_FALSE(contains("завела картотеки у окна", "картотека", false));
    EXPECT_TRUE(contains("завела картотеки у окна", "картотека", true));
}

// The exact spelling keeps matching with the key on: the stems come next to the spellings, not instead of them.
TEST(SearchPassageTest, ExactSpellingKeepsMatchingWithTheKeyOn) {
    EXPECT_TRUE(contains("завела картотека у окна", "картотека", false));
    EXPECT_TRUE(contains("завела картотека у окна", "картотека", true));
    EXPECT_TRUE(contains("завела картотеку у окна", "картотека", true));
}

// No stems for a four-codepoint word even with the key on: «лиса» does not reach «лисой».
TEST(SearchPassageTest, NoStemsForAFourCodepointWord) {
    EXPECT_TRUE(contains("подошла лиса", "лиса", true));
    EXPECT_FALSE(contains("подошла лисой", "лиса", true));
    EXPECT_FALSE(contains("подошла лисой", "лиса", false));
}

// No stems for a word carrying a digit: «юзер123» does not reach «юзер124», whatever the key says.
TEST(SearchPassageTest, NoStemsForAWordWithADigit) {
    EXPECT_TRUE(contains("мой юзер123 пишет", "юзер123", true));
    EXPECT_FALSE(contains("мой юзер124 пишет", "юзер123", true));
    EXPECT_FALSE(contains("мой юзер124 пишет", "юзер123", false));
}

// No stems for a term carrying a separator - and the separator spellings of the terms keep working with the
// key on, the way they always did: «лиса-хитрюга» matches «лиса_хитрюга».
TEST(SearchPassageTest, SeparatorTermGetsNoStemsButKeepsItsSpellings) {
    EXPECT_TRUE(contains("чат лиса_хитрюга шумел", "лиса-хитрюга", true));
    EXPECT_TRUE(contains("чат лиса_хитрюга шумел", "лиса-хитрюга", false));
    // the inflected form is out of reach: «лиса-хитрюг» + «ой» would need a stem, and the term has none
    EXPECT_FALSE(contains("чат лиса-хитрюгой шумел", "лиса-хитрюга", true));
}

// An exact spelling and its stem standing at the same position count as one occurrence: the positions are
// deduplicated.
TEST(SearchPassageTest, ExactSpellingAndStemAtTheSamePositionCountOnce) {
    const auto withStems = variantsOf("картотека", true);
    const auto exactOnly = variantsOf("картотека", false);
    EXPECT_EQ(search_passage::countVariantOccurrences(entry_tools::foldCase("картотека"), withStems), 1);
    EXPECT_EQ(search_passage::countVariantOccurrences(entry_tools::foldCase("завела картотеку"), withStems), 1);
    // two distinct positions: the stem «картотек» + «и», the exact spelling «картотека»
    EXPECT_EQ(search_passage::countVariantOccurrences(entry_tools::foldCase("картотеки картотека"), withStems), 2);
    // without the key only the exact spelling is counted
    EXPECT_EQ(search_passage::countVariantOccurrences(entry_tools::foldCase("картотеки картотека"), exactOnly), 1);
}

// A stem matches only as the beginning of a longer word - it must be followed by a letter codepoint: the stem
// as a truncated whole word is not a match.
TEST(SearchPassageTest, StemMatchesOnlyBeforeALetter) {
    // «ветка» is five codepoints, so its only stem is «ветк»; «ветку» and «ветки» carry it before a letter
    EXPECT_TRUE(contains("сорвал ветку с дерева", "ветка", true));
    EXPECT_TRUE(contains("сорвал ветки с дерева", "ветка", true));
    // a space or punctuation after the stem: no letter follows, no match
    EXPECT_FALSE(contains("сорвал ветк с дерева", "ветка", true));
    EXPECT_FALSE(contains("сорвал ветк.", "ветка", true));
    EXPECT_FALSE(contains("сорвал ветку с дерева", "ветка", false));
}

// =====================================================================
// The tools: an #entry_grep hit and an #entry_search card find the inflected form and bold the stem only
// while misc.search_inflection is on.
// =====================================================================

TEST(SearchPassageTest, GrepHitBoldsWithStemsWhenTheKeyIsOn) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("search_passage_grep_diary"), .openAI = openAI });
    diary.save(Diary::Entry { .id = "1000", .text = "Завела картотеку у окна." });

    // grep never consults the embedding model.
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::entryGrep(diary);
    OpenAITools tools {};

    {
        SearchInflectionGuard inflection(true);
        auto result =
            util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { { "pattern", "картотека" } })));
        EXPECT_TRUE(result.contains("notes_matched=\"1\"")) << "result = " << result;
        // the stem is bolded the way an alphabetic term's prefix is
        EXPECT_TRUE(result.contains("Завела **картотек**у у окна.")) << "result = " << result;
    }
    {
        SearchInflectionGuard inflection(false);
        auto result =
            util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { { "pattern", "картотека" } })));
        EXPECT_TRUE(result.contains("No notes contain")) << "result = " << result;
    }
}

TEST(SearchPassageTest, SearchCardPassageBoldsWithStemsWhenTheKeyIsOn) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = makeDiaryDir("search_passage_search_diary"), .openAI = openAI });
    diary.save(Diary::EntryEx {
      .id = "1738000001",
      .metadata = {
        .embedding = std::valarray<double> { 1.0, 0.0, 0.0 },
      },
      .freeformBody = "Завела картотеку у окна.",
    });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::entrySearch(diary);
    OpenAITools tools {};

    {
        SearchInflectionGuard inflection(true);
        auto result = util::await_synchronously(tool.handler(ctxFor(
            tools,
            AJson::Object {
              { "query", "картотека" },
              { "max_results", AJson() },
            })));
        EXPECT_TRUE(result.contains("<diary_search shown=\"1\">")) << "result = " << result;
        EXPECT_TRUE(result.contains("Завела **картотек**у у окна.")) << "result = " << result;
    }
    {
        SearchInflectionGuard inflection(false);
        auto result = util::await_synchronously(tool.handler(ctxFor(
            tools,
            AJson::Object {
              { "query", "картотека" },
              { "max_results", AJson() },
            })));
        // the purely semantic hit falls back to the beginning of the entry, nothing bolded
        EXPECT_TRUE(result.contains("<diary_search shown=\"1\">")) << "result = " << result;
        EXPECT_TRUE(result.contains("Завела картотеку у окна.")) << "result = " << result;
        EXPECT_FALSE(result.contains("**")) << "result = " << result;
    }
}

// The stem count honours both stem lengths: the truncated «картотек» counts through the shorter stem
// («картоте» + «к»), and a word of five codepoints - a single stem - counts nothing when no letter follows.
TEST(SearchPassageTest, StemCountCoversBothStemLengths) {
    const auto term = variantsOf("картотека", true);
    const auto folded = entry_tools::foldCase("картотеки и картотекой и картотек у окна");
    // картотеки: «картотек» + «и»; картотекой: «картотек» + «о»; картотек: «картоте» + «к» - all three count
    EXPECT_EQ(search_passage::countVariantOccurrences(folded, term), 3);

    // «ветка» has exactly one stem («ветк»): the truncated «ветк» has no letter after it, nothing counts
    const auto vetka = variantsOf("ветка", true);
    const auto vetkFolded = entry_tools::foldCase("завела ветк у окна");
    EXPECT_EQ(search_passage::countVariantOccurrences(vetkFolded, vetka), 0);
}
