//
// Tests for the digest tools: #digest_overview (the table of contents) and #digest_read (a digest with its
// resolved sources and entity links).
//

#include "tools/digest_overview.h"
#include "tools/digest_read.h"

#include <Diary.h>
#include <Pages.h>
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

void writeDigest(const APath& diaryDir, AStringView fileStem, AStringView text) {
    auto digestsDir = diaryDir / "digests";
    digestsDir.makeDirs();
    AFileOutputStream(digestsDir / "{}.md"_format(AString(fileStem))) << AString(text);
}

void saveEntry(Diary& diary, AString id, AString body) {
    diary.save(Diary::EntryEx {
      .id = std::move(id),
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
}   // namespace

// =====================================================================
// digest_overview
// =====================================================================

TEST(DigestOverviewTest, ToolMetadata) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("digest_overview_diary"), .openAI = openAI});
    auto tool = tools::digestOverview(diary);

    EXPECT_EQ(tool.name, "digest_overview");
    EXPECT_FALSE(tool.description.empty());
    // no parameters: strict mode holds vacuously, there is nothing outside `required`
    EXPECT_TRUE(tool.parameters.properties.empty());
    EXPECT_TRUE(tool.parameters.required.empty());
    EXPECT_TRUE(tool.strict);
}

TEST(DigestOverviewTest, ShowsOnlyTheHighestLevel) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("digest_overview_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    writeDigest(diaryDir, "digest-L1-0001 Week one",
                "# Week one\nAnna went to the gym every day.\n## Sources\n- [[2026-04-16 12-59-21 Anna moved]]\n- [[2026-04-17 09-00-00 Gym with Lara]]\n");
    writeDigest(diaryDir, "digest-L1-0002 Week two",
                "# Week two\nKuni wrote a song.\n## Sources\n- [[2026-04-18 10-00-00 The song]]\n");
    writeDigest(diaryDir, "digest-L2-0001 December",
                "# December\nA quiet month with Anna.\n## Sources\n- [[digest-L1-0001 Week one]]\n- [[digest-L1-0002 Week two]]\n");

    // the overview reads files, it never embeds anything
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::digestOverview(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {})));

    EXPECT_TRUE(result.contains("<memory_digests level=\"2\" total=\"1\" shown=\"1\">")) << "result = " << result;
    EXPECT_TRUE(result.contains("id=digest-L2-0001")) << "result = " << result;
    EXPECT_TRUE(result.contains("title=\"December\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("sources=2")) << "result = " << result;
    EXPECT_TRUE(result.contains("A quiet month with Anna.")) << "result = " << result;
    // the lower level is a level of the pyramid, not of the table of contents
    EXPECT_FALSE(result.contains("digest-L1-0001")) << "result = " << result;
}

TEST(DigestOverviewTest, EntityLinksDoNotCountIntoSources) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("digest_overview_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1776310404", "Anna moved to Prague and started a new job at the zoo.");
    saveEntry(diary, "1776314326", "Anna visited the gym with Lara.");

    // two entry sources and five entity links ([[Anna]], [[Prague]], [[Lara]], [[Annochka]] of the text,
    // [[Zoo]] of the Sources section; [[Prague]] repeats and stays one link): the card counts the sources only
    writeDigest(diaryDir, "digest-L1-0001 Anna week",
                "# Anna week\n"
                "[[Anna]] moved to [[Prague]]; [[Lara]] told [[Annochka]].\n"
                "## Sources\n"
                "- [[{}]]\n"
                "- [[{}]]\n"
                "- [[Prague]]\n"
                "- [[Zoo]]\n"_format(noteNameOf(diary, "1776310404"), noteNameOf(diary, "1776314326")));

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::digestOverview(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {})));

    EXPECT_TRUE(result.contains("sources=2")) << "result = " << result;
    EXPECT_FALSE(result.contains("sources=7")) << "result = " << result;
}

TEST(DigestOverviewTest, CapsAtFiftyLines) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("digest_overview_cap_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    for (int i = 1; i <= 55; ++i) {
        writeDigest(diaryDir, "digest-L1-{:04} Topic {}"_format(i, i),
                    "# Topic {}\ntext of topic {}\n## Sources\n- [[2026-04-16 12-59-21 Anna moved]]\n"_format(i, i));
    }

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::digestOverview(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {})));

    EXPECT_TRUE(result.contains("total=\"55\" shown=\"50\"")) << "result = " << result;
    EXPECT_EQ(countOccurrences(result, "id=digest-L1-"), 50) << "result = " << result;
    EXPECT_TRUE(result.contains("5 more digests of level 1 are not shown")) << "result = " << result;
}

TEST(DigestOverviewTest, NoDigestsMessage) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("digest_overview_empty_diary"), .openAI = openAI});

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::digestOverview(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object {})));

    EXPECT_TRUE(result.contains("no memory digests yet")) << "result = " << result;
}

// =====================================================================
// digest_read
// =====================================================================

TEST(DigestReadTest, ToolMetadata) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("digest_read_diary"), .openAI = openAI});
    auto tool = tools::digestRead(diary);

    EXPECT_EQ(tool.name, "digest_read");
    EXPECT_FALSE(tool.description.empty());
    // strict mode: every property is listed in required
    EXPECT_TRUE(tool.parameters.required.contains("id"));
    EXPECT_TRUE(tool.parameters.properties.contains("id"));
    EXPECT_EQ(tool.parameters.properties.at("id").nullable, false);
    EXPECT_TRUE(tool.strict);
}

TEST(DigestReadTest, SourcesResolvedToEntriesDigestsAndMissing) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("digest_read_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1776310404", "Anna moved to Prague and started a new job at the zoo.");
    saveEntry(diary, "1776314326", "Anna visited the gym with Lara.");
    const auto movedNote = noteNameOf(diary, "1776310404");
    const auto gymNote = noteNameOf(diary, "1776314326");
    ASSERT_FALSE(movedNote.empty());
    ASSERT_FALSE(gymNote.empty());

    writeDigest(diaryDir, "digest-L1-0001 Anna week",
                "# Anna week\nAnna was busy this week.\n"
                "## Sources\n"
                "- [[{}]]\n"
                "- [[{}]]\n"
                "- [[1776310404]]\n"
                "- [[2026-04-19 00-00-00 Deleted entry]]\n"_format(movedNote, gymNote));
    writeDigest(diaryDir, "digest-L2-0001 Anna month",
                "# Anna month\nAnna had a busy month.\n"
                "## Sources\n"
                "- [[{}]]\n"
                "- [[digest-L1-0001 Anna week]]\n"
                "- [[2026-04-19 00-00-00 Deleted entry]]\n"_format(movedNote));

    // resolving sources reads files, it never embeds anything
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::digestRead(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"id", "digest-L2-0001"} })));

    EXPECT_TRUE(result.contains("<digest id=\"digest-L2-0001\" level=\"2\" title=\"Anna month\">")) << "result = " << result;
    EXPECT_TRUE(result.contains("Anna had a busy month.")) << "result = " << result;
    // a digest source: the line opens with the note name as a [[wikilink]] (the one link form the diary uses)
    EXPECT_TRUE(result.contains("- [[digest-L1-0001 Anna week]] - digest id=digest-L1-0001 level=1 | Anna week"))
        << "result = " << result;
    EXPECT_TRUE(result.contains("(open with #digest_read)")) << "result = " << result;
    // an entry source: the wikilink, then the id an #entry_read call needs, then an excerpt of the first line
    EXPECT_TRUE(result.contains("- [[{}]] - entry id=1776310404 | Anna moved to Prague"_format(movedNote)))
        << "result = " << result;
    EXPECT_TRUE(result.contains("(open with #entry_read)")) << "result = " << result;
    // a source that matches neither an entry nor a digest
    EXPECT_TRUE(result.contains("missing [[2026-04-19 00-00-00 Deleted entry]]")) << "result = " << result;

    // the level-1 digest: entry sources (one cited by the bare legacy id) and a missing one
    auto level1 = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"id", "digest-L1-0001"} })));
    EXPECT_TRUE(level1.contains("entry id=1776310404 | Anna moved to Prague")) << "result = " << level1;
    // the bare id cites the same entry; the line shows its canonical note name
    EXPECT_EQ(countOccurrences(level1, "entry id=1776310404 | Anna moved to Prague"), 2) << "result = " << level1;
    EXPECT_TRUE(level1.contains("entry id=1776314326 | Anna visited the gym")) << "result = " << level1;
    EXPECT_TRUE(level1.contains("missing [[2026-04-19 00-00-00 Deleted entry]]")) << "result = " << level1;
}

TEST(DigestReadTest, LinksOfTheTextAreSourcesToo) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("digest_read_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1776310404", "Anna moved to Prague and started a new job at the zoo.");
    const auto movedNote = noteNameOf(diary, "1776310404");

    // no `## Sources` section: the entry link of the text is still a source, and the date-shaped dangling link
    // of the text is a missing source
    writeDigest(diaryDir, "digest-L1-0001 Anna week",
                "# Anna week\nBusy week; see [[{}]]. The gym era of [[2026-04-19 00-00-00 Deleted entry]] is gone.\n"_format(movedNote));

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::digestRead(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"id", "digest-L1-0001"} })));

    EXPECT_TRUE(result.contains("sources (2):")) << "result = " << result;
    EXPECT_TRUE(result.contains("- [[{}]] - entry id=1776310404"_format(movedNote))) << "result = " << result;
    EXPECT_TRUE(result.contains("missing [[2026-04-19 00-00-00 Deleted entry]]")) << "result = " << result;
}

TEST(DigestReadTest, EntityLinkIsNeverASource) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("digest_read_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    diary.pages().save(Pages::Page { .title = "Prague", .note = "Where Anna lives now." });

    // the same page linked in the text and in the Sources section: an entity link wherever it stands
    writeDigest(diaryDir, "digest-L1-0001 December",
                "# December\nA calm month in [[Prague]].\n## Sources\n- [[Prague]]\n");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::digestRead(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"id", "digest-L1-0001"} })));

    EXPECT_TRUE(result.contains("sources: none")) << "result = " << result;
    EXPECT_TRUE(result.contains("[[Prague]] -> page \"Prague\"")) << "result = " << result;
    EXPECT_EQ(countOccurrences(result, "-> page \"Prague\""), 1) << "result = " << result;
}

TEST(DigestReadTest, SourceCitedLooselyStillResolves) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("digest_read_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    saveEntry(diary, "1776310404", "Anna moved to Prague and started a new job at the zoo.");
    const auto movedNote = noteNameOf(diary, "1776310404");

    // the same note cited in another case and with doubled spaces: Obsidian resolves the link anyway, so the
    // reader must not be stricter than the vault is
    writeDigest(diaryDir, "digest-L1-0001 Anna week",
                "# Anna week\nAnna was busy this week.\n"
                "## Sources\n"
                "- [[{}]]\n"
                "- [[{}]]\n"_format(movedNote.uppercase(),
                                    movedNote.replacedAll(" ", "  ")));

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::digestRead(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"id", "digest-L1-0001"} })));

    EXPECT_EQ(countOccurrences(result, "entry id=1776310404 | Anna moved to Prague"), 2) << "result = " << result;
    EXPECT_FALSE(result.contains("missing")) << "result = " << result;
}

TEST(DigestReadTest, TextPrintedVerbatimAndEntityLinksResolved) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("digest_read_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    // a page known by its title and one known only by an alias
    diary.pages().save(Pages::Page {
      .title = "Anna",
      .aliases = {"Annochka"},
      .note = "Gym buddy, Tuesdays.",
    });
    diary.pages().save(Pages::Page {
      .title = "Prague",
      .note = "Where Anna lives now.",
    });

    writeDigest(diaryDir, "digest-L1-0001 Anna week",
                "# Anna week\n"
                "[[Anna]] moved to [[Prague]]; [[Annochka]] is happy about it, [[Lara]] less so.\n"
                "## Sources\n"
                "- [[2026-04-16 12-59-21 Anna moved]]\n");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::digestRead(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"id", "digest-L1-0001"} })));

    // the text is printed verbatim, links included, so the model sees them in place
    EXPECT_TRUE(result.contains("[[Anna]] moved to [[Prague]]; [[Annochka]] is happy about it, [[Lara]] less so."))
        << "result = " << result;
    // resolved by title, by an alias, and a stub
    EXPECT_TRUE(result.contains("[[Anna]] -> page \"Anna\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("[[Prague]] -> page \"Prague\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("[[Annochka]] -> page \"Anna\"")) << "result = " << result;
    EXPECT_TRUE(result.contains("[[Lara]] -> stub (no page yet)")) << "result = " << result;
    // the only candidate that is not an entity link is the date-shaped dangling link of the Sources section
    EXPECT_EQ(countOccurrences(result, "-> page"), 3) << "result = " << result;
    EXPECT_FALSE(result.contains("[[2026-04-16 12-59-21 Anna moved]] -> ")) << "result = " << result;
    EXPECT_TRUE(result.contains("sources (1):")) << "result = " << result;
    EXPECT_TRUE(result.contains("missing [[2026-04-16 12-59-21 Anna moved]]")) << "result = " << result;
}

TEST(DigestReadTest, UnknownIdListsExistingIds) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("digest_read_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});
    saveEntry(diary, "1776310404", "Anna moved to Prague.");

    writeDigest(diaryDir, "digest-L1-0001 Anna week",
                "# Anna week\ntext\n## Sources\n- [[{}]]\n"_format(noteNameOf(diary, "1776310404")));
    writeDigest(diaryDir, "digest-L1-0002 Gym era", "# Gym era\ntext");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::digestRead(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"id", "digest-L9-9999"} })));

    EXPECT_TRUE(result.contains("not found")) << "result = " << result;
    EXPECT_TRUE(result.contains("digest-L1-0001")) << "result = " << result;
    EXPECT_TRUE(result.contains("digest-L1-0002")) << "result = " << result;
}

TEST(DigestReadTest, UnknownIdWithoutDigests) {
    auto openAI = _new<OpenAIMock>();
    Diary diary({.diaryDir = makeDiaryDir("digest_read_empty_diary"), .openAI = openAI});

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::digestRead(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"id", "digest-L1-0001"} })));

    EXPECT_TRUE(result.contains("no memory digests yet")) << "result = " << result;
}

TEST(DigestReadTest, DigestWithoutSources) {
    auto openAI = _new<OpenAIMock>();
    auto diaryDir = makeDiaryDir("digest_read_diary");
    Diary diary({.diaryDir = diaryDir, .openAI = openAI});

    writeDigest(diaryDir, "digest-L1-0001 Lonely", "# Lonely\ntext");

    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto tool = tools::digestRead(diary);
    OpenAITools tools {};

    auto result = util::await_synchronously(tool.handler(ctxFor(tools, AJson::Object { {"id", "digest-L1-0001"} })));

    EXPECT_TRUE(result.contains("sources: none")) << "result = " << result;
    EXPECT_FALSE(result.contains("links:")) << "result = " << result;
}

namespace {

    // =====================================================================
    // misc.tools_dedup, rule 2 for #digest_read: a read of a digest whose complete content the context already
    // holds answers with a one-line reference instead of the content.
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
                  .function = { .name = "digest_read", .arguments = argsJson },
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

    AString runIn(const OpenAITools::Tool& tool, OpenAITools& tools, AJson args, const IOpenAIChat::Session& context) {
        return util::await_synchronously(tool.handler(OpenAITools::Ctx {
          .tools = tools,
          .args = std::move(args),
          .temporaryContext = context,
          .allToolCalls = noToolCalls(),
        }));
    }

    TEST(DigestReadTest, DedupOnStubsAReadOfADigestAlreadyInContext) {
        auto openAI = _new<OpenAIMock>();
        auto diaryDir = makeDiaryDir("digest_read_diary");
        Diary diary({.diaryDir = diaryDir, .openAI = openAI});

        saveEntry(diary, "1776310404", "Anna moved to Prague and started a new job at the zoo.");
        writeDigest(diaryDir, "digest-L1-0001 Anna week",
                    "# Anna week\nAnna was busy this week.\n## Sources\n- [[1776310404]]\n");

        // the stub path resolves the digest from the listing, it never embeds anything
        EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

        // the context holds the digest opened by its file name; the new call uses the id - other arguments, the
        // same digest
        const auto context = contextWithRead(R"({"id": "digest-L1-0001 Anna week"})",
                                             "<digest id=\"digest-L1-0001\" level=\"1\" title=\"Anna week\">\nAnna was "
                                             "busy this week.\n</digest>\nsources (1):\n"
                                             "- [[1776310404]] - entry id=1776310404 | Anna moved to Prague (open with "
                                             "#entry_read)");

        auto tool = tools::digestRead(diary);
        OpenAITools tools {};
        ToolsDedupGuard on(true);

        auto byId = runIn(tool, tools, AJson::Object { {"id", "digest-L1-0001"} }, context);
        EXPECT_EQ(byId,
                  "[[digest-L1-0001]] is already in the context above (opened with #digest_read); not repeated.")
            << "result = " << byId;
        EXPECT_FALSE(byId.contains("busy this week")) << "result = " << byId;

        // a digest that is not in the context reads normally
        writeDigest(diaryDir, "digest-L1-0002 Anna month", "# Anna month\nA quiet month.\n");
        auto other = runIn(tool, tools, AJson::Object { {"id", "digest-L1-0002 Anna month"} }, context);
        EXPECT_TRUE(other.contains("<digest id=\"digest-L1-0002\"")) << "result = " << other;
    }

}   // namespace
