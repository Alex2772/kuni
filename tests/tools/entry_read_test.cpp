//
// Tests for the diary_read tool: verbatim entry output plus the usage counter bump.
//

#include "tools/diary_read.h"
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

void writeDigest(const APath& diaryDir, AStringView fileStem, AStringView text) {
    auto digestsDir = diaryDir / "digests";
    digestsDir.makeDirs();
    AFileOutputStream(digestsDir / "{}.md"_format(AString(fileStem))) << AString(text);
}

// a migrated-diary entry: the note carries a date-titled name (`YYYY-MM-DD HH-MM-SS <title>`) while the numeric
// id rides in the frontmatter - exactly the shape #entry_grep heads its hits with
void writeMigratedEntry(const APath& diaryDir, AStringView fileStem, AStringView id, AStringView body) {
    AFileOutputStream(diaryDir / "{}.md"_format(AString(fileStem)))
        << "---\nid: {}\nscore: 0\nlastUsed: \"never\"\nusageCount: 0\n---\n{}\n"_format(AString(id), AString(body));
}

int countOccurrences(AStringView haystack, AStringView needle) {
    int count = 0;
    for (auto pos = haystack.find(needle); pos != AString::NPOS; pos = haystack.find(needle, pos + needle.length())) {
        ++count;
    }
    return count;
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

OpenAITools::Ctx ctxFor(OpenAITools& tools, AJson args) {
    return OpenAITools::Ctx {
      .tools = tools,
      .args = std::move(args),
      .temporaryContext = emptySession(),
      .allToolCalls = noToolCalls(),
    };
}

const Diary::EntryEx* findEntry(const Diary& diary, AStringView id) {
    for (const auto& entry : diary.list()) {
        if (entry.id == id) {
            return &entry;
        }
    }
    return nullptr;
}
}   // namespace

TEST(EntryReadTest, ToolMetadata) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("entry_read_diary"), .openAI = openAI});
    auto tool = tools::diaryRead(diary);

    EXPECT_EQ(tool.name, "diary_read");
    EXPECT_FALSE(tool.description.empty());
    EXPECT_TRUE(tool.parameters.required.contains("note"));
    EXPECT_TRUE(tool.parameters.properties.contains("note"));
}

TEST(EntryReadTest, ReturnsVerbatimBodyAndBumpsUsage) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_read_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    const AString kBody = "First entry about the river trip.\nSecond line with details.";
    saveEntry(diary, "1739000001", kBody, std::valarray<double> { 1.0, 0.0, 0.0 });
    saveEntry(diary, "1739000002", "Another entry about cats.", std::valarray<double> { 0.0, 1.0, 0.0 });

    // reading must not consult the embedding model.
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryRead(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { { "note", "1739000001" } })));

    EXPECT_TRUE(result.contains("<diary_entry id=\"1739000001\">")) << "result = " << result;
    EXPECT_TRUE(result.contains("</diary_entry>")) << "result = " << result;
    EXPECT_TRUE(result.contains(kBody)) << "result = " << result;
    EXPECT_FALSE(result.contains("Another entry about cats")) << "result = " << result;

    // the bump must be persisted.
    Diary verify({.diaryDir = diaryDir, .openAI = openAI});
    const auto* readEntry = findEntry(verify, "1739000001");
    ASSERT_NE(readEntry, nullptr);
    EXPECT_EQ(readEntry->metadata.usageCount, 1);
    EXPECT_NE(readEntry->metadata.lastUsed, "never");

    const auto* untouchedEntry = findEntry(verify, "1739000002");
    ASSERT_NE(untouchedEntry, nullptr);
    EXPECT_EQ(untouchedEntry->metadata.usageCount, 0);
}

TEST(EntryReadTest, FindsByFileStemSuffix) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_read_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1739000001", "Body of the entry.", std::valarray<double> { 1.0, 0.0, 0.0 });

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryRead(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { { "note", "1739000001.md" } })));

    EXPECT_TRUE(result.contains("<diary_entry id=\"1739000001\">")) << "result = " << result;
}

namespace {

// the migrated-diary fixture shared by the by-name tests: two date-titled notes whose frontmatter keeps the
// numeric ids
void writeMigratedFixture(const APath& diaryDir) {
    writeMigratedEntry(diaryDir, "2026-07-05 14-30-00 Мефодий кормит белку", "1739000100",
                       "Мефодий принёс орехи и кормил белку в парке.");
    writeMigratedEntry(diaryDir, "2026-07-06 09-00-00 Прохор и Лара", "1739000101",
                       "Прохор и Лара гуляли по парку до темноты.");
}

OpenAITools::Ctx ctxForName(OpenAITools& tools, AStringView name) {
    return ctxFor(tools, AJson::Object { { "note", AString(name) } });
}

}   // namespace

TEST(EntryReadTest, OpensByNoteName) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_read_diary");
    writeMigratedFixture(diaryDir);
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    // the by-name read resolves from the listing: it must not consult the embedding model.
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryRead(diary);
    OpenAITools tools {};

    auto result =
        util::await_synchronously(tool.handler(ctxForName(tools, "2026-07-05 14-30-00 Мефодий кормит белку")));

    EXPECT_TRUE(result.contains("<diary_entry id=\"1739000100\">")) << "result = " << result;
    EXPECT_TRUE(result.contains("Мефодий принёс орехи и кормил белку в парке.")) << "result = " << result;
    EXPECT_FALSE(result.contains("Прохор и Лара")) << "result = " << result;

    // the bump must be persisted, the same way as for a read by id.
    Diary verify({.diaryDir = diaryDir, .openAI = openAI});
    const auto* readEntry = findEntry(verify, "1739000100");
    ASSERT_NE(readEntry, nullptr);
    EXPECT_EQ(readEntry->metadata.usageCount, 1);
    EXPECT_NE(readEntry->metadata.lastUsed, "never");

    const auto* untouchedEntry = findEntry(verify, "1739000101");
    ASSERT_NE(untouchedEntry, nullptr);
    EXPECT_EQ(untouchedEntry->metadata.usageCount, 0);
}

TEST(EntryReadTest, OpensByNoteNameWithMdSuffix) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_read_diary");
    writeMigratedFixture(diaryDir);
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryRead(diary);
    OpenAITools tools {};

    auto result =
        util::await_synchronously(tool.handler(ctxForName(tools, "2026-07-05 14-30-00 Мефодий кормит белку.md")));

    EXPECT_TRUE(result.contains("<diary_entry id=\"1739000100\">")) << "result = " << result;
    EXPECT_TRUE(result.contains("Мефодий принёс орехи и кормил белку в парке.")) << "result = " << result;
}

TEST(EntryReadTest, OpensDateNamedEntryById) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_read_diary");
    writeMigratedFixture(diaryDir);
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    // a date-titled note keeps its numeric id in the frontmatter: the id lookup must keep working.
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryRead(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxForName(tools, "1739000100")));

    EXPECT_TRUE(result.contains("<diary_entry id=\"1739000100\">")) << "result = " << result;
    EXPECT_TRUE(result.contains("Мефодий принёс орехи и кормил белку в парке.")) << "result = " << result;
}

TEST(EntryReadTest, OpensByFoldedNoteName) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_read_diary");
    writeMigratedFixture(diaryDir);
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryRead(diary);
    OpenAITools tools {};

    // another letter case: the exact lookup misses, the folded pass resolves the name
    auto result =
        util::await_synchronously(tool.handler(ctxForName(tools, "2026-07-05 14-30-00 МЕФОДИЙ КОРМИТ БЕЛКУ")));

    EXPECT_TRUE(result.contains("<diary_entry id=\"1739000100\">")) << "result = " << result;
    EXPECT_TRUE(result.contains("Мефодий принёс орехи и кормил белку в парке.")) << "result = " << result;
}

TEST(EntryReadTest, UnknownNameStillSuggestsClosestEntries) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_read_diary");
    writeMigratedFixture(diaryDir);
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    // the lookup string is embedded once to rank the nearest entries.
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillOnce([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::diaryRead(diary);
    OpenAITools tools {};

    auto result =
        util::await_synchronously(tool.handler(ctxForName(tools, "2026-07-07 12-00-00 Прохор на крыше")));

    EXPECT_TRUE(result.contains("not found")) << "result = " << result;
    // hints: both entries are among the closest few.
    EXPECT_TRUE(result.contains("1739000100")) << "result = " << result;
    EXPECT_TRUE(result.contains("1739000101")) << "result = " << result;
}

TEST(EntryReadTest, UnknownIdSuggestsClosestEntries) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_read_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1739000001", "Entry about the river trip.", std::valarray<double> { 1.0, 0.0, 0.0 });
    saveEntry(diary, "1739000002", "Entry about cats.", std::valarray<double> { 0.0, 1.0, 0.0 });

    // the lookup string is embedded once to rank the nearest entries.
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillOnce([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    auto tool = tools::diaryRead(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { { "note", "9999999" } })));

    EXPECT_TRUE(result.contains("not found")) << "result = " << result;
    // hints: both entries are among the closest few.
    EXPECT_TRUE(result.contains("1739000001")) << "result = " << result;
    EXPECT_TRUE(result.contains("1739000002")) << "result = " << result;
}

TEST(EntryReadTest, ListsCitingDigestsHighestLevelFirst) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_read_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1739000000", "Белка кормит хорька.", std::valarray<double> { 1.0, 0.0, 0.0 });
    // both digests cite the entry as a source; the level rides in the id
    writeDigest(diaryDir, "digest-L1-0001 Неделя",
                "# Неделя\nБелка кормила хорька всю неделю.\n## Sources\n- [[1739000000]]\n");
    writeDigest(diaryDir, "digest-L2-0001 Декабрь",
                "# Декабрь\nБелка и хорёк в подробностях.\n## Sources\n- [[1739000000]]\n");

    // reading (and the citing-digests line) must not consult the embedding model.
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryRead(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { { "note", "1739000000" } })));

    EXPECT_TRUE(result.contains("</diary_entry>")) << "result = " << result;
    // the line ends the output, highest level first; the digests are named as notes
    EXPECT_TRUE(result.contains("часть дайджеста: [[digest-L2-0001 Декабрь]] [[digest-L1-0001 Неделя]]"))
        << "result = " << result;
    EXPECT_LT(result.find("</diary_entry>"), result.find("часть дайджеста")) << "result = " << result;
}

TEST(EntryReadTest, OmitsTheLineWhenNothingCitesTheEntry) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_read_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1739000000", "Белка кормит хорька.", std::valarray<double> { 1.0, 0.0, 0.0 });
    saveEntry(diary, "1739000001", "Хорёк спит.", std::valarray<double> { 0.0, 1.0, 0.0 });
    // a digest over the other entry only
    writeDigest(diaryDir, "digest-L1-0001 Неделя",
                "# Неделя\nХорёк спал всю неделю.\n## Sources\n- [[1739000001]]\n");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryRead(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { { "note", "1739000000" } })));

    EXPECT_TRUE(result.contains("Белка кормит хорька.")) << "result = " << result;
    EXPECT_FALSE(result.contains("часть дайджеста")) << "result = " << result;
}

TEST(EntryReadTest, CitingDigestIsListedOnceForSeveralSpellings) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("entry_read_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1739000000", "Белка кормит хорька.", std::valarray<double> { 1.0, 0.0, 0.0 });
    // the same source cited twice: as a bare id and as the note name
    writeDigest(diaryDir, "digest-L1-0001 Неделя",
                "# Неделя\nБелка кормила хорька.\n## Sources\n- [[1739000000]]\n- [[1739000000|x]]\n");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::diaryRead(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { { "note", "1739000000" } })));

    EXPECT_EQ(countOccurrences(result, "часть дайджеста"), 1) << "result = " << result;
    EXPECT_TRUE(result.contains("[[digest-L1-0001 Неделя]]")) << "result = " << result;
}

namespace {

    // =====================================================================
    // misc.tools_dedup, rule 2: a read of a note whose complete content the context already holds answers with a
    // one-line reference instead of the content, and does not count as reading (no usage bump).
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

    TEST(EntryReadTest, ResolvesWikilinksAndRequiresDisambiguationForMatchingNotes) {
        auto openAI = _new<OpenAIMock>();
        Diary diary({ .diaryDir = makeDiaryDir("diary_read_ambiguous"), .openAI = openAI });
        saveEntry(diary, "1739000001", "A diary entry.");
        diary.pages().save(Pages::Page { .title = "1739000001", .aliases = { "Workshop" }, .note = "A page." });
        EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);
        ToolsDedupGuard on(true);
        auto tool = tools::diaryRead(diary);
        OpenAITools tools {};
        auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { { "note", "1739000001" } })));
        EXPECT_TRUE(result.contains("ambiguous"));
        EXPECT_TRUE(result.contains("./" + findEntry(diary, "1739000001")->fileStemOrId()));
        EXPECT_TRUE(result.contains("pages/1739000001"));
        EXPECT_EQ(findEntry(diary, "1739000001")->metadata.usageCount, 0);

        auto page = util::await_synchronously(
            tool.handler(ctxFor(tools, AJson::Object { { "note", "[[pages/Workshop|my note]]" } })));
        EXPECT_TRUE(page.contains("<page title=\"1739000001\""));
        EXPECT_TRUE(page.contains("A page."));
        const auto context = contextWithRead(R"({"note":"pages/1739000001"})", page);
        auto entry = util::await_synchronously(
            tool.handler(ctxIn(tools, AJson::Object { { "note", "[[./1739000001.md]]" } }, context)));
        EXPECT_TRUE(entry.contains("A diary entry."));
        EXPECT_EQ(findEntry(diary, "1739000001")->metadata.usageCount, 1);
    }

    TEST(EntryReadTest, RecognizesAnEarlierLegacyReaderCall) {
        auto openAI = _new<OpenAIMock>();
        Diary diary({ .diaryDir = makeDiaryDir("diary_read_legacy_context"), .openAI = openAI });
        saveEntry(diary, "1739000001", "A diary entry.");
        EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);
        ToolsDedupGuard on(true);
        auto tool = tools::diaryRead(diary);
        OpenAITools tools {};
        auto context = contextWithRead(
            R"({"id":"1739000001"})", "<diary_entry id=\"1739000001\">\nA diary entry.\n</diary_entry>");
        context.first().tool_calls.first().function.name = "entry_read";
        auto result = util::await_synchronously(
            tool.handler(ctxIn(tools, AJson::Object { { "note", "[[1739000001]]" } }, context)));
        EXPECT_TRUE(result.contains("not repeated"));
        EXPECT_EQ(findEntry(diary, "1739000001")->metadata.usageCount, 0);
    }

    // The context holds diary_read of X by its id; the new call addresses X by its note name - other arguments, the
    // same note. The stub names the note; the other entry reads normally.
    TEST(EntryReadTest, DedupOnStubsAReadOfANoteAlreadyInContext) {
        auto openAI = _new<OpenAIMock>();
        auto diaryDir = makeDiaryDir("entry_read_diary");
        writeMigratedFixture(diaryDir);
        Diary diary({.diaryDir = diaryDir, .openAI = openAI});

        // the stub path resolves the note from the listing, it never embeds anything
        EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

        const auto context = contextWithRead(
            R"({"note": "1739000100"})",
            "<diary_entry id=\"1739000100\">\nМефодий принёс орехи и кормил белку в парке.\n</diary_entry>");

        auto tool = tools::diaryRead(diary);
        OpenAITools tools {};

            ToolsDedupGuard on(true);
            auto byName = util::await_synchronously(tool.handler(
                ctxIn(tools, AJson::Object { { "note", "2026-07-05 14-30-00 Мефодий кормит белку" } }, context)));

            EXPECT_EQ(
                byName,
                "[[2026-07-05 14-30-00 Мефодий кормит белку]] is already in the context above (opened with "
                "#diary_read); not repeated.")
                << "result = " << byName;
            EXPECT_FALSE(byName.contains("орехи")) << "result = " << byName;

            // the stub must not count as reading: no bump on the stubbed note
            Diary verify({ .diaryDir = diaryDir, .openAI = openAI });
            const auto* stubbed = findEntry(verify, "1739000100");
            ASSERT_NE(stubbed, nullptr);
            EXPECT_EQ(stubbed->metadata.usageCount, 0);

            // another note reads normally
            auto other = util::await_synchronously(
                tool.handler(ctxIn(tools, AJson::Object { { "note", "1739000101" } }, context)));
            EXPECT_TRUE(other.contains("<diary_entry id=\"1739000101\">")) << "result = " << other;
            EXPECT_TRUE(other.contains("Прохор и Лара гуляли по парку до темноты.")) << "result = " << other;
    }

    // A partial (cut off) or a failed earlier read does not put the note into the context: the new read runs.
    TEST(EntryReadTest, DedupPartialOrFailedReadDoesNotCount) {
        auto openAI = _new<OpenAIMock>();
        auto diaryDir = makeDiaryDir("entry_read_diary");
        Diary diary({.diaryDir = diaryDir, .openAI = openAI});

        saveEntry(diary, "1739000001", "Entry about the river trip.", std::valarray<double> { 1.0, 0.0, 0.0 });

        // the partial path resolves from the listing, it never embeds anything
        EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

        auto tool = tools::diaryRead(diary);
        OpenAITools tools {};
        ToolsDedupGuard on(true);

        // truncated: the opening tag without the closing one
        const auto truncated = contextWithRead(
            R"({"note": "1739000001"})", "<diary_entry id=\"1739000001\">\nEntry about the river trip.");
        auto result = util::await_synchronously(
            tool.handler(ctxIn(tools, AJson::Object { { "note", "1739000001" } }, truncated)));
        EXPECT_TRUE(result.contains("<diary_entry id=\"1739000001\">")) << "result = " << result;
        EXPECT_TRUE(result.contains("</diary_entry>")) << "result = " << result;
        EXPECT_TRUE(result.contains("Entry about the river trip.")) << "result = " << result;
        EXPECT_FALSE(result.contains("not repeated")) << "result = " << result;

        // failed: the not-found answer of the same call
        const auto failed = contextWithRead(
            R"({"note": "1739000001"})",
            "Diary entry \"1739000001\" not found. Closest entries: 1739000001, 1739000002.");
        result = util::await_synchronously(tool.handler(ctxIn(tools, AJson::Object { { "note", "1739000001" } }, failed)));
        EXPECT_TRUE(result.contains("<diary_entry id=\"1739000001\">")) << "result = " << result;
        EXPECT_TRUE(result.contains("Entry about the river trip.")) << "result = " << result;
        EXPECT_FALSE(result.contains("not repeated")) << "result = " << result;
    }

}   // namespace
