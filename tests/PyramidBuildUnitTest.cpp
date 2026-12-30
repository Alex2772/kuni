//
// Tests for the digest pyramid builder (kuni pyramid-build): the written notes parse back through the reader,
// the sidecars carry the mock's vectors, the link guard retries at temperature 0.1 and repairs mechanically, and
// the dry run, the resume, the budget, a failing digest, the endpoint override and the abort after consecutive
// failures behave. Offline: mocks only.
//
// The PyramidIncrementalTest suite covers the nightly build (pyramid::buildIncremental): what one sleep
// consolidates — the uncovered entries, the roll-ups, the numbering, the abort guard.
//

#include <Digests.h>
#include <Diary.h>
#include <EmbeddingStore.h>
#include <PyramidBuild.h>
#include <PyramidFailedCache.h>
#include <config.h>

#include "OpenAIMock.h"
#include "common.h"
#include "tools/diary_read.h"
#include "tools/page_common.h"
#include "util/await_synchronously.h"
#include "util/diary_save_entries.h"

#include <AUI/IO/AFileInputStream.h>
#include <AUI/IO/AFileOutputStream.h>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cmath>
#include <thread>

using testing::Invoke;
using testing::Return;
using namespace std::chrono_literals;

namespace {

APath makePyramidDiaryDir(AStringView name) {
    auto dir = APath("test_data") / AString(name);
    if (dir.isDirectoryExists()) {
        dir.removeDirContentsRecursive();
    } else {
        dir.makeDirs();
    }
    return dir;
}

/**
 * @brief Flips `misc.linkify_page_aliases` for the test and restores the previous value on scope exit:
 *       `config()` is a process-wide singleton shared by all suites.
 */
struct AliasKnobGuard {
    bool saved = config().linkifyPageAliases;

    explicit AliasKnobGuard(bool value) { const_cast<Config&>(config()).linkifyPageAliases = value; }
    ~AliasKnobGuard() { const_cast<Config&>(config()).linkifyPageAliases = saved; }
};

AArc<IOpenAIChat::StreamingResponse> makeStreamingResponse(AString content) {
    auto result = _new<IOpenAIChat::StreamingResponse>();
    IOpenAIChat::Message message;
    message.role = IOpenAIChat::Message::Role::ASSISTANT;
    message.content = std::move(content);
    IOpenAIChat::Response response;
    response.choices = { IOpenAIChat::Response::Choice { .index = 0,
                                                         .message = std::move(message),
                                                         .finish_reason = "stop" } };
    result->response.raw = std::move(response);
    result->completed = AFuture<>::fromValue();
    return result;
}

/**
 * @brief The response of a dead endpoint: the request completes with an exception, no answer ever comes —
 *       a transport failure, the only kind the abort guard counts.
 */
AArc<IOpenAIChat::StreamingResponse> makeNoAnswerResponse(AString message = "connection refused") {
    auto result = _new<IOpenAIChat::StreamingResponse>();
    result->completed = AFuture<>::fromException(std::make_exception_ptr(AException(std::move(message))));
    return result;
}

/**
 * @brief The ids the builder put into the user message: one per "### источник <id>" header.
 */
AStringVector idsFromPrompt(const IOpenAIChat::Session& messages) {
    constexpr std::string_view SOURCE_HEADER = "### источник ";   // byte length: Cyrillic is two bytes a char
    AStringVector ids;
    const auto bytes = messages.last().content.bytes();
    for (auto pos = bytes.find(SOURCE_HEADER); pos != std::string_view::npos;
         pos = bytes.find(SOURCE_HEADER, pos + SOURCE_HEADER.size())) {
        auto id = bytes.substr(pos + SOURCE_HEADER.size());
        if (auto end = id.find_first_of(" \n("); end != std::string_view::npos) {
            id = id.substr(0, end);
        }
        ids << AString(id);
    }
    return ids;
}

/**
 * @brief The clean digest answer the mock gives: a fixed title and one bullet per source of the cluster.
 */
AString digestAnswerFor(const IOpenAIChat::Session& messages) {
    AString answer = "# Тестовая тема\n";
    for (const auto& id : idsFromPrompt(messages)) {
        answer += "- источник {} помнится хорошо\n"_format(id);
    }
    return answer;
}

/**
 * @brief A mock answer for the nightly build with at least two bullets so it can pass the parser.
 */
AString incrementalDigestAnswerFor(const IOpenAIChat::Session& messages) {
    auto answer = digestAnswerFor(messages);
    const auto ids = idsFromPrompt(messages);
    if (ids.size() < 2) {
        answer += "- источник {} помнится подробно\n"_format(ids.empty() ? AString("неизвестно") : ids.first());
    }
    return answer;
}

struct Fixture {
    APath diaryDir;
    _<OpenAIMock> openAI = _new<OpenAIMock>();
    Diary diary;

    explicit Fixture(AStringView name)
        : diaryDir(makePyramidDiaryDir(name)), diary(Diary::Init { .diaryDir = diaryDir, .openAI = openAI }) {}

    /**
     * @brief Ten entries: five about Лиса (a tight group of embeddings), five about Белка (another, orthogonal
     *       one), so the clustering makes two clusters of five. `withoutSidecar` entries are skipped by the
     *       builder (it never embeds entries).
     */
    void saveEntries(int withoutSidecar = -1) {
        EmbeddingStore store(diaryDir / ".kuni" / "embeddings");
        for (int i = 0; i < 10; ++i) {
            const auto id = "{}"_format(1'776'310'400L + i * 100);
            const bool lisa = i < 5;
            const auto body =
              lisa ? "Лиса гуляла по парку номер {}"_format(i) : "Белка собирала орехи номер {}"_format(i);
            diary.save(Diary::EntryEx {
              .id = id,
              .freeformBody = body,
            });
            if (i != withoutSidecar) {
                // with its sidecar, as the app would have written it: the record knows its input
                store.store(id, lisa ? std::valarray<double> { 1.0, 0.01 * (i + 1) }
                                     : std::valarray<double> { 0.01 * (i - 4), 1.0 },
                            EmbeddingStore::fingerprint(Diary::embeddingInput(body)));
            }
        }
    }

    void savePages() {
        diary.pages().save(Pages::Page { .title = "Лиса",
                                         .aliases = AStringVector { "Пётр Смирнов", "FoxRunner" },
                                         .properties = { Pages::Property { .key = "id", .value = "123456789" } },
                                         .note = "Соседка сверху, любит кошек." });
        diary.pages().save(Pages::Page { .title = "Белка Хитрюга", .note = "Воровала корм с балкона." });
    }

    pyramid::BuildResult run(pyramid::BuildOptions options) {
        options.diaryDir = diaryDir;
        options.openAI = openAI;
        return util::await_synchronously(pyramid::build(std::move(options), diary));
    }

    pyramid::BuildResult runIncremental(pyramid::BuildOptions options) {
        options.diaryDir = diaryDir;
        options.openAI = openAI;
        return util::await_synchronously(pyramid::buildIncremental(std::move(options), diary));
    }

    int noteCount() const {
        int count = 0;
        const auto dir = diaryDir / "digests";
        if (!dir.isDirectoryExists()) {
            return 0;   // an aborted first run may have written nothing at all
        }
        for (const auto& path : dir.listDir()) {
            if (path.extension() == "md") {
                ++count;
            }
        }
        return count;
    }
};

/**
 * @brief Writes a digest note by hand, the way the builder (or a human in Obsidian) would: `# <title>`, a bullet,
 *       then `## Sources` with one wikilink per source.
 */
void writeDigestNote(const APath& digestsDir, AStringView id, AStringView title, const AStringVector& sources) {
    AString text = "# {}\n\n- пункт темы {}\n"_format(title, id);
    if (!sources.empty()) {
        text += "\n## Sources\n";
        for (const auto& source : sources) {
            text += "- [[{}]]\n"_format(source);
        }
    }
    digestsDir.makeDirs();
    AFileOutputStream(digestsDir / ("{} {}"_format(AString(id), AString(title)) + ".md")) << text;
}

/**
 * @brief The ids of the digests `id` names as sources, through the reader (the whole vault's links classify).
 */
AStringVector sourceIdsOf(Diary& diary, const APath& diaryDir, AStringView id) {
    Digests digests({ .diaryDir = diaryDir });
    const auto all = digests.list();
    auto digest = Digests::findIn(all, id);
    if (!digest.hasValue()) {
        return {};
    }
    AStringVector ids;
    for (const auto& source : Digests::classifySources(diary, all, *digest)) {
        ids << source.id;
    }
    return ids;
}

}   // namespace

// The written notes parse back through the reader with the right level, title and sources; the sidecars carry
// the mock's vectors; the temperatures are the reproducible zero.
TEST(PyramidBuildTest, NotesParseBackThroughReader) {
    Fixture f("pyramid_build_diary");
    f.saveEntries();
    f.savePages();

    AVector<float> temperatures;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_)).WillRepeatedly(Invoke([&](IOpenAIChat::Params params,
                                                                          IOpenAIChat::Session messages) {
        temperatures << params.temperature.valueOr(-1.f);
        return makeStreamingResponse(digestAnswerFor(messages));
    }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 3.0, 4.0 });
    }));

    const auto result = f.run({});
    EXPECT_EQ(result.built, 2);
    EXPECT_EQ(result.failed, 0);
    EXPECT_EQ(result.entriesUsed, 10);
    EXPECT_EQ(result.entriesSkipped, 0);
    EXPECT_EQ(f.noteCount(), 2);
    ASSERT_EQ(temperatures.size(), 2);
    EXPECT_FLOAT_EQ(temperatures[0], 0.f);
    EXPECT_FLOAT_EQ(temperatures[1], 0.f);

    Digests digests({ .diaryDir = f.diaryDir });
    const auto all = digests.list();
    ASSERT_EQ(all.size(), 2);
    int totalSources = 0;
    for (const auto& digest : all) {
        EXPECT_EQ(digest.level, 1);
        EXPECT_EQ(digest.title, "Тестовая тема");
        EXPECT_TRUE(digest.id == "digest-L1-0001" || digest.id == "digest-L1-0002") << digest.id;
        // every source is a real entry of the vault: no entity link of the text counts as one
        const auto sources = Digests::classifySources(f.diary, all, digest);
        ASSERT_EQ(sources.size(), 5);
        totalSources += static_cast<int>(sources.size());
        for (const auto& source : sources) {
            EXPECT_EQ(source.kind, Digests::Source::Kind::ENTRY);
        }
    }
    EXPECT_EQ(totalSources, 10);

    // the sidecar holds the mock's vector, normalized
    EmbeddingStore store(f.diaryDir / ".kuni" / "embeddings");
    const auto sidecar = store.load("digest-L1-0001");
    ASSERT_TRUE(sidecar.hasValue());
    ASSERT_EQ(sidecar->wholeText.size(), std::size_t { 2 });
    // the sidecar stores float32, so 0.6 comes back as 0.60000002...
    EXPECT_NEAR(sidecar->wholeText[0], 0.6, 1e-6);   // {3, 4} normalized
    EXPECT_NEAR(sidecar->wholeText[1], 0.8, 1e-6);
}

// A broken answer is retried once at temperature 0.1; the clean retry is the text that lands in the note.
TEST(PyramidBuildTest, BrokenAnswerRetriedAtHigherTemperature) {
    Fixture f("pyramid_broken_retry_diary");
    f.saveEntries();

    AVector<float> temperatures;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .WillOnce(Invoke([&](IOpenAIChat::Params params, auto) {
            temperatures << params.temperature.valueOr(-1.f);
            // the macbook-style breakage: the closing bracket of [[Zion]] got lost
            return makeStreamingResponse("# Тема\n- [[Zion] и [[Anya]] живут вместе\n- второй пункт списка\n");
        }))
        .WillOnce(Invoke([&](IOpenAIChat::Params params, IOpenAIChat::Session messages) {
            temperatures << params.temperature.valueOr(-1.f);
            // the clean retry: the same facts, the markup intact
            auto answer = digestAnswerFor(messages);
            answer += "- [[Zion]] и [[Anya]] теперь живут вместе\n";
            return makeStreamingResponse(std::move(answer));
        }))
        .WillRepeatedly(Invoke([&](IOpenAIChat::Params params, IOpenAIChat::Session messages) {
            temperatures << params.temperature.valueOr(-1.f);
            return makeStreamingResponse(digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    const auto result = f.run({});
    EXPECT_EQ(result.built, 2);
    EXPECT_EQ(result.failed, 0);
    ASSERT_EQ(temperatures.size(), 3);
    EXPECT_FLOAT_EQ(temperatures[0], 0.f);
    EXPECT_FLOAT_EQ(temperatures[1], 0.1f);   // the heated retry
    EXPECT_FLOAT_EQ(temperatures[2], 0.f);    // the next digest starts cold again

    Digests digests({ .diaryDir = f.diaryDir });
    const auto first = digests.find("digest-L1-0001");
    ASSERT_TRUE(first.hasValue());
    // the kept text is the clean temperature-0.1 retry, not the repaired breakage
    EXPECT_TRUE(first->text.contains("[[Zion]] и [[Anya]] теперь живут вместе")) << first->text;
    EXPECT_FALSE(first->text.contains("[[Zion] и")) << first->text;
}

// When the retry is broken too, the conservative mechanical repair lands in the note: a one-token breakage
// becomes a link, a multi-token one becomes plain text — a lost link is better than a wrong one.
TEST(PyramidBuildTest, BrokenRetryFallsBackToMechanicalRepair) {
    Fixture f("pyramid_repair_diary");
    f.saveEntries();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .WillOnce(Return(makeStreamingResponse("# Тема\n- живёт в [[Zion] уже год\n- второй пункт списка\n")))
        .WillOnce(Return(makeStreamingResponse("# Тема\n- живёт в [[Zion] уже год\n- второй пункт списка\n")))
        .WillOnce(Return(makeStreamingResponse("# Другое\n- видел [[z1fiRka]Anya] вместе\n- второй пункт списка\n")))
        .WillOnce(Return(makeStreamingResponse("# Другое\n- видел [[z1fiRka]Anya] вместе\n- второй пункт списка\n")))
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    const auto result = f.run({});
    EXPECT_EQ(result.built, 2);
    EXPECT_EQ(result.failed, 0);

    Digests digests({ .diaryDir = f.diaryDir });
    const auto first = digests.find("digest-L1-0001");
    ASSERT_TRUE(first.hasValue());
    EXPECT_TRUE(first->text.contains("[[Zion]]")) << first->text;   // one-token: repaired into a link
    const auto second = digests.find("digest-L1-0002");
    ASSERT_TRUE(second.hasValue());
    EXPECT_TRUE(second->text.contains("z1fiRka Anya")) << second->text;   // multi-token: plain text, no link
    EXPECT_FALSE(second->text.contains("[[")) << second->text;
}

// --dry-run clusters and reports: no model calls, nothing written.
TEST(PyramidBuildTest, DryRunWritesNothingAndCallsNoModel) {
    Fixture f("pyramid_dry_run_diary");
    f.saveEntries();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_)).Times(0);
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).Times(0);

    auto options = pyramid::BuildOptions {};
    options.dryRun = true;
    const auto result = f.run(std::move(options));
    EXPECT_EQ(result.built, 0);
    EXPECT_EQ(result.entriesUsed, 10);
    EXPECT_EQ(result.levels, 1);
    EXPECT_FALSE((f.diaryDir / "digests").isDirectoryExists());
}

// A digest whose note already exists in the output folder is kept, not rebuilt: the second run makes no requests.
TEST(PyramidBuildTest, SecondRunRebuildsNothing) {
    Fixture f("pyramid_resume_diary");
    f.saveEntries();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(2)
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    const auto first = f.run({});
    EXPECT_EQ(first.built, 2);

    // nothing was rebuilt: the notes are there, the builder keeps them
    const auto second = f.run({});
    EXPECT_EQ(second.built, 0);
    EXPECT_EQ(second.kept, 2);
    EXPECT_EQ(second.failed, 0);
    EXPECT_EQ(f.noteCount(), 2);
}

// The pyramid grows a level when the level below holds more digests than the top allows.
TEST(PyramidBuildTest, LevelStructureOverSyntheticDigests) {
    Fixture f("pyramid_levels_diary");
    f.saveEntries();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(3)
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    auto options = pyramid::BuildOptions {};
    options.topNotes = 1;   // a level with one digest or fewer is the top
    const auto result = f.run(std::move(options));
    EXPECT_EQ(result.built, 3);
    EXPECT_EQ(result.levels, 2);

    Digests digests({ .diaryDir = f.diaryDir });
    const auto top = digests.find("digest-L2-0001");
    ASSERT_TRUE(top.hasValue());
    EXPECT_EQ(top->level, 2);

    // the level-2 digest summarises the two level-1 digests, by their note names
    const auto sources = Digests::classifySources(f.diary, digests.list(), *top);
    ASSERT_EQ(sources.size(), 2);
    for (const auto& source : sources) {
        EXPECT_EQ(source.kind, Digests::Source::Kind::DIGEST);
    }

    // the top digest carries its own sidecar embedding
    EmbeddingStore store(f.diaryDir / ".kuni" / "embeddings");
    EXPECT_TRUE(store.load("digest-L2-0001").hasValue());
}

// The budget stops the run cleanly: nothing is spent after it ran out, the built digests stay.
TEST(PyramidBuildTest, BudgetStopsTheRunCleanly) {
    Fixture f("pyramid_budget_diary");
    f.saveEntries();

    int chatCalls = 0;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            ++chatCalls;
            std::this_thread::sleep_for(5ms);   // one request already burns the tiny budget
            return makeStreamingResponse(digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    auto options = pyramid::BuildOptions {};
    options.budgetSeconds = 0.001;
    const auto result = f.run(std::move(options));
    EXPECT_EQ(result.built, 1);
    EXPECT_EQ(result.failed, 0);
    EXPECT_TRUE(result.budgetStopped);
    EXPECT_EQ(chatCalls, 1);
    EXPECT_EQ(f.noteCount(), 1);
}

// A digest whose answer never parses is logged and skipped; the rest of the run goes on.
TEST(PyramidBuildTest, FailingAnswerDoesNotStopOthers) {
    Fixture f("pyramid_failure_diary");
    f.saveEntries();

    int chatCalls = 0;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(++chatCalls <= 3 ? AString("просто текст без заголовка и без пунктов")
                                                          : digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    const auto result = f.run({});
    EXPECT_EQ(result.built, 1);
    EXPECT_EQ(result.failed, 1);
    EXPECT_EQ(chatCalls, 4);   // three temperature-0 attempts for the failed digest, then the other cluster
    EXPECT_EQ(f.noteCount(), 1);

    Digests digests({ .diaryDir = f.diaryDir });
    EXPECT_TRUE(digests.find("digest-L1-0002").hasValue());
    EXPECT_FALSE(digests.find("digest-L1-0001").hasValue());
}

// The per-run limit stops after the given number of digests (a smoke-run knob).
TEST(PyramidBuildTest, LimitStopsTheRun) {
    Fixture f("pyramid_limit_diary");
    f.saveEntries();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(1)
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    auto options = pyramid::BuildOptions {};
    options.limit = 1;
    const auto result = f.run(std::move(options));
    EXPECT_EQ(result.built, 1);
    EXPECT_TRUE(result.limitReached);
    EXPECT_EQ(f.noteCount(), 1);
}

// --digests-dir redirects the output: the vault's own digests folder is never touched.
TEST(PyramidBuildTest, OutputDirOverride) {
    Fixture f("pyramid_output_diary");
    f.saveEntries();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(2)
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    auto options = pyramid::BuildOptions {};
    options.digestsDir = f.diaryDir / "scratch_digests";
    const auto result = f.run(std::move(options));
    EXPECT_EQ(result.built, 2);
    EXPECT_TRUE((f.diaryDir / "scratch_digests" / "digest-L1-0001 Тестовая тема.md").isRegularFileExists());
    EXPECT_FALSE((f.diaryDir / "digests").isDirectoryExists());
}

TEST(PageResolverUnit, SharedNamesNeverOverrideQualifiedLinks) {
    const AVector<Pages::Page> pages {
        { .title = "Лис (42)", .aliases = { "Лис", "Лиса", "@fox" }, .properties = { { "id", "42" } } },
        { .title = "Лиса (проект)", .aliases = { "Лиса", "Лис (архив)" } },
        { .title = "Лис" },
        { .title = "Маяк", .properties = { { "id", "99" } } },
    };
    const PageResolver resolver(pages);
    EXPECT_FALSE(resolver.resolve("Лис"));
    EXPECT_FALSE(resolver.resolve("лиса"));
    ASSERT_TRUE(resolver.resolve("Лис", 42));
    EXPECT_EQ(*resolver.resolve("Лис", 42), 0);
    ASSERT_TRUE(resolver.resolve("Лис (архив)"));
    EXPECT_EQ(*resolver.resolve("Лис (архив)"), 1);
    const auto checked = resolver.check("[[Лис]] [[Лиса]] [[Маяк|Лиса]] [[Лиса (проект)|@fox]]");
    EXPECT_EQ(checked.conflicts.size(), 4);
    EXPECT_EQ(checked.text, "Лис Лиса Лиса @fox");
    const AString text = "Лис и Лиса. [[Лис (42)|Лиса]] и [[Лиса (проект)|Лиса]].";
    EXPECT_EQ(resolver.check(text).text, text);
    EXPECT_EQ(page_tools::linkifyPageTitles(text, pages, true), text);
    EXPECT_EQ(page_tools::linkifyPageOwnNote(text, pages, pages[0], true), text);
}

TEST(PageResolverUnit, CandidateGroupRequiresAWholeNameAndFitsAsAUnit) {
    const Pages vault({ .diaryDir = APath("test_data/page_resolver_hints") });
    const AVector<Pages::Page> pages {
        { .title = "Лиса (архив)", .note = "Студия [[Кисть|живописи]].\nЛишняя строка." },
        { .title = "Лиса (журнал)", .note = "Издание о спорте." },
    };
    const PageResolver resolver(pages);
    EXPECT_TRUE(resolver.ambiguous("Лиса"));
    EXPECT_TRUE(page_tools::ambiguityHints(vault, pages, resolver, "Лисаведение @лиса").empty());
    const auto hints = page_tools::ambiguityHints(vault, pages, resolver, "Открылась «ЛИСА».");
    ASSERT_TRUE(hints.contains("[[Лиса (архив)]] — Студия живописи.")) << hints;
    EXPECT_TRUE(hints.contains("[[Лиса (журнал)]] — Издание о спорте.")) << hints;
    EXPECT_FALSE(hints.contains("Лишняя"));
    const auto filesOnly = page_tools::ambiguityHints(vault, pages, resolver, "Лиса", false);
    EXPECT_TRUE(filesOnly.contains("[[Лиса (архив)]]"));
    EXPECT_FALSE(filesOnly.contains("живописи"));
    auto crowded = pages;
    for (int i = 0; i < 80; ++i) {
        crowded << Pages::Page { .title = "Лиса ({})"_format(i) };
    }
    EXPECT_TRUE(page_tools::ambiguityHints(vault, crowded, PageResolver(crowded), "Лиса").empty());
}

TEST(PyramidBuildTest, GivesTheModelBothCandidatesAndRejectsSharedTargets) {
    Fixture f("pyramid_disambiguation_diary");
    f.saveEntries();
    f.diary.pages().save({ .title = "Лиса (42)", .aliases = { "Лиса" }, .note = "Соседка сверху." });
    f.diary.pages().save({ .title = "Лиса (команда)", .aliases = { "Лиса" }, .note = "Футболистки." });
    int named = 0;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_)).WillRepeatedly(Invoke(
        [&](auto, IOpenAIChat::Session messages) {
            const auto& prompt = messages.last().content;
            if (!prompt.contains("гуляла")) {
                EXPECT_FALSE(prompt.contains("Соседка сверху."));
                return makeStreamingResponse(digestAnswerFor(messages));
            }
            ++named;
            EXPECT_TRUE(prompt.contains("[[Лиса (42)]] — Соседка сверху."));
            EXPECT_TRUE(prompt.contains("[[Лиса (команда)]] — Футболистки."));
            if (named == 1) {
                return makeStreamingResponse("# Парк\n- [[Лиса]] гуляла.\n- Все отдыхали в парке.");
            }
            EXPECT_TRUE(prompt.contains("Ambiguous or contradictory links"));
            return makeStreamingResponse("# Парк\n- [[Лиса (42)|Лиса]] гуляла.\n- Все отдыхали в парке.");
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));
    const auto result = f.run({});
    EXPECT_EQ(result.built, 2);
    EXPECT_EQ(named, 2);
    Digests digests({ .diaryDir = f.diaryDir });
    EXPECT_TRUE(std::ranges::any_of(digests.list(), [](const auto& digest) {
        return digest.text.contains("[[Лиса (42)|Лиса]] гуляла");
    }));
}

// Code links every occurrence of an existing page's title the model left bare (aliases behind
// misc.linkify_page_aliases).
TEST(PyramidBuildTest, RealLoopLinksAPageTheModelLeftUnlinked) {
    Fixture f("pyramid_linkify_diary");
    f.saveEntries();
    f.savePages();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(2)
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            AString answer = "# Тестовая тема\n";
            for (const auto& id : idsFromPrompt(messages)) {
                answer += "- источник {} помнится хорошо\n"_format(id);
            }
            // bare names of the pages: never wrapped by the model itself
            answer += "- Лиса и Пётр Смирнов гуляли, Белка Хитрюга воровала корм\n";
            answer += "- Лисаведение пока не в списке\n";
            return makeStreamingResponse(std::move(answer));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    const auto result = f.run({});
    EXPECT_EQ(result.built, 2);

    Digests digests({ .diaryDir = f.diaryDir });
    const auto digest = digests.find("digest-L1-0001");
    ASSERT_TRUE(digest.hasValue());
    // the default links titles only: the alias stays bare
    EXPECT_TRUE(digest->text.contains("[[Лиса]] и Пётр Смирнов гуляли, [[Белка Хитрюга]] воровала корм"))
      << digest->text;
    EXPECT_TRUE(digest->text.contains("- Лисаведение пока не в списке")) << digest->text;   // inside a word: no
}

TEST(PyramidBuildTest, RealLoopLinksAliasesWhenTheKnobAsks) {
    AliasKnobGuard guard(true);
    Fixture f("pyramid_linkify_aliases_diary");
    f.saveEntries();
    f.savePages();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(2)
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            AString answer = "# Тестовая тема\n";
            for (const auto& id : idsFromPrompt(messages)) {
                answer += "- источник {} помнится хорошо\n"_format(id);
            }
            answer += "- Лиса и Пётр Смирнов гуляли, Белка Хитрюга воровала корм\n";
            answer += "- Лисаведение пока не в списке\n";
            return makeStreamingResponse(std::move(answer));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    const auto result = f.run({});
    EXPECT_EQ(result.built, 2);

    Digests digests({ .diaryDir = f.diaryDir });
    const auto digest = digests.find("digest-L1-0001");
    ASSERT_TRUE(digest.hasValue());
    // misc.linkify_page_aliases = true: the alias is wrapped too
    EXPECT_TRUE(digest->text.contains("[[Лиса]] и [[Лиса|Пётр Смирнов]] гуляли, [[Белка Хитрюга]] воровала корм"))
      << digest->text;
}

// An entry without a stored embedding is skipped (the builder never embeds entries).
TEST(PyramidBuildTest, EntriesWithoutSidecarSkipped) {
    Fixture f("pyramid_skip_diary");
    f.saveEntries(9);   // the last entry has no sidecar

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(2)
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    const auto result = f.run({});
    EXPECT_EQ(result.entriesUsed, 9);
    EXPECT_EQ(result.entriesSkipped, 1);
    EXPECT_EQ(result.built, 2);
    // the skipped entry is nobody's source
    Digests digests({ .diaryDir = f.diaryDir });
    for (const auto& digest : digests.list()) {
        for (const auto& source : Digests::classifySources(f.diary, digests.list(), digest)) {
            EXPECT_NE(source.id, "1776310300");
        }
    }
}

// When the diary changed since the previous run, the fresh clustering no longer matches the kept notes: the build
// aborts instead of silently duplicating ids with different content.
TEST(PyramidBuildTest, ChangedDiaryAbortsInsteadOfMismatchedResume) {
    Fixture f("pyramid_mismatch_diary");
    f.saveEntries();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(2)
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    ASSERT_EQ(f.run({}).built, 2);

    // a new entry arrives (with its sidecar, as the app would have written it: the record knows its input)
    EmbeddingStore store(f.diaryDir / ".kuni" / "embeddings");
    f.diary.save(Diary::EntryEx { .id = "1776311400", .freeformBody = "Лиса съела ещё один орешек" });
    store.store("1776311400", std::valarray<double> { 1.0, 0.02 },
                EmbeddingStore::fingerprint(Diary::embeddingInput("Лиса съела ещё один орешек")));
    f.diary.reload();   // the diary cache is built lazily; the builder sees the file only after a reload

    EXPECT_THROW(f.run({}), AException);
}

// --llm/--model: the override reaches the mock's params — this run talks to the overridden endpoint and model and
// keeps the configured bearer key; the config itself is never written (the guard restores it below).
TEST(PyramidBuildTest, EndpointOverrideReachesTheMock) {
    Fixture f("pyramid_override_diary");
    f.saveEntries();

    // a sentinel on the configured diary endpoint: the override must carry this key over
    struct LlmDiaryGuard {
        EndpointAndModel saved = config().llmDiary;

        LlmDiaryGuard() { const_cast<Config&>(config()).llmDiary.endpoint.bearerKey = "sentinel-key"; }
        ~LlmDiaryGuard() { const_cast<Config&>(config()).llmDiary = saved; }
    } guard;

    AVector<EndpointAndModel> configs;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(2)
        .WillRepeatedly(Invoke([&](IOpenAIChat::Params params, IOpenAIChat::Session messages) {
            configs << params.config;
            return makeStreamingResponse(digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    auto options = pyramid::BuildOptions {};
    options.llmOverride = EndpointAndModel { .endpoint = { .baseUrl = "http://localhost:9999/v1/" },
                                             .model = "test-model" };
    const auto result = f.run(std::move(options));
    EXPECT_EQ(result.built, 2);
    ASSERT_EQ(configs.size(), 2);
    for (const auto& used : configs) {
        EXPECT_EQ(used.endpoint.baseUrl, "http://localhost:9999/v1/");
        EXPECT_EQ(used.model, "test-model");
        EXPECT_EQ(used.endpoint.bearerKey, "sentinel-key");   // the configured key stays
    }
}

// --abort-after: once a completed digest has failed with no success behind it, no new digest is launched (the
// first one burned all its attempts, the second is never started); the run reports the abort and a later one
// resumes as usual.
// Requests that get no answer (the dead endpoint the guard was meant for) abort the run after --abort-after of
// them in a row; an answer that came back and was rejected does not count.
TEST(PyramidBuildTest, TransportFailuresAbortAfterConsecutiveFailures) {
    MaintenanceJournalGuard guard("maintenance_log/pyramid_transport_abort.jsonl");
    Fixture f("pyramid_abort_diary");
    f.saveEntries();

    bool endpointDead = true;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return endpointDead ? makeNoAnswerResponse() : makeStreamingResponse(digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    auto options = pyramid::BuildOptions {};
    options.abortAfter = 1;
    const auto first = f.run(options);
    EXPECT_EQ(first.built, 0);
    EXPECT_EQ(first.failed, 1);             // digest 0001, after its three dead requests
    EXPECT_EQ(first.failedTransport, 1);
    EXPECT_EQ(first.failedFormat, 0);
    EXPECT_EQ(first.abortedAfterFailures, 1);
    EXPECT_FALSE(first.budgetStopped);
    EXPECT_FALSE(first.limitReached);
    EXPECT_EQ(f.noteCount(), 0);

    // the later run: the endpoint is back, the pyramid is built as usual
    endpointDead = false;
    const auto second = f.run(options);
    EXPECT_EQ(second.built, 2);
    EXPECT_EQ(second.failed, 0);
    EXPECT_EQ(second.abortedAfterFailures, 0);
    EXPECT_EQ(f.noteCount(), 2);
}

// An answer that came back and was rejected — no heading, unparsable, a stub — is a content failure: it proves
// the endpoint alive and must never trip the guard, not even one made of nothing else.
TEST(PyramidBuildTest, ContentFailuresNeverAbort) {
    Fixture f("pyramid_content_no_abort_diary");
    f.saveEntries();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(6)   // two clusters, three temperature-0 attempts each: nothing stops the run
        .WillRepeatedly(Invoke([](auto, auto) {
            return makeStreamingResponse(AString("просто текст без заголовка и без пунктов"));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    auto options = pyramid::BuildOptions {};
    options.abortAfter = 1;
    const auto result = f.run(std::move(options));
    EXPECT_EQ(result.built, 0);
    EXPECT_EQ(result.failed, 2);
    EXPECT_EQ(result.failedTransport, 0);
    EXPECT_EQ(result.failedFormat, 2);
    EXPECT_EQ(result.abortedAfterFailures, 0);
    EXPECT_EQ(f.noteCount(), 0);
}

// "In a row" means no answered digest among the last n completed outcomes: a success resets the count, so an
// isolated failure does not abort a run with --abort-after 2.
TEST(PyramidBuildTest, SuccessResetsTheConsecutiveFailureCount) {
    Fixture f("pyramid_reset_diary");
    f.saveEntries();

    int chatCalls = 0;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            ++chatCalls;
            // digest 0001 burns its three attempts, digest 0002 is built
            return chatCalls <= 3 ? makeNoAnswerResponse() : makeStreamingResponse(digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    auto options = pyramid::BuildOptions {};
    options.abortAfter = 2;
    const auto result = f.run(std::move(options));
    EXPECT_EQ(result.built, 1);
    EXPECT_EQ(result.failed, 1);
    EXPECT_EQ(result.failedTransport, 1);
    EXPECT_EQ(result.abortedAfterFailures, 0);
    EXPECT_EQ(chatCalls, 4);   // both clusters were attempted
    EXPECT_EQ(f.noteCount(), 1);
}

// --abort-after 0 never aborts: even when every digest fails, the run walks the whole level.
TEST(PyramidBuildTest, ZeroAbortAfterNeverAborts) {
    Fixture f("pyramid_no_abort_diary");
    f.saveEntries();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(6)   // two clusters, three temperature-0 attempts each
        .WillRepeatedly(Return(makeStreamingResponse(AString("просто текст без заголовка и без пунктов"))));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    auto options = pyramid::BuildOptions {};
    options.abortAfter = 0;
    const auto result = f.run(std::move(options));
    EXPECT_EQ(result.built, 0);
    EXPECT_EQ(result.failed, 2);
    EXPECT_EQ(result.abortedAfterFailures, 0);
    EXPECT_FALSE(result.limitReached);
    EXPECT_FALSE(result.budgetStopped);
}

// ---------------------------------------------------------------- the maintenance journal

/**
 * @brief The journal events of one run (the session.begin line skipped), in order.
 */
AVector<AJson> journalEvents(const MaintenanceJournalGuard& guard) {
    auto lines = readMaintenanceJournal(guard.file);
    if (!lines.empty() && lines.first()["event"].asString() == "session.begin") {
        lines.erase(lines.begin());
    }
    return lines;
}

/**
 * @brief The events of one kind, in order.
 */
AVector<AJson> eventsOf(const AVector<AJson>& events, AStringView name) {
    AVector<AJson> result;
    for (const auto& event : events) {
        if (event["event"].asString() == name) {
            result << event;
        }
    }
    return result;
}

// Entries whose body is empty (a header-only note: the migration cleaned the leaked tool-call markup away) have
// no record in the embedding store by design, and no embedding could fix it: they are counted in entries_empty,
// not in entries_skipped, so that "skipped" means only what an embedding could fix.
TEST(PyramidBuildTest, EmptyBodiesAreCountedSeparatelyFromSkipped) {
    MaintenanceJournalGuard guard("maintenance_log/pyramid_empty.jsonl");
    Fixture f("pyramid_empty_diary");
    f.saveEntries();
    // one entry with a body but no sidecar (an embedding could fix it) and one header-only note (no record by
    // design, Diary::embedMissing never embeds an empty body)
    f.diary.save(Diary::EntryEx { .id = "1776310500", .freeformBody = "Запись без сайдкара" });
    f.diary.save(Diary::EntryEx { .id = "1776310600", .freeformBody = "" });
    f.diary.reload();

    const auto result = f.runIncremental(pyramid::BuildOptions { .dryRun = true });

    EXPECT_EQ(result.entriesSkipped, 1);
    EXPECT_EQ(result.entriesEmpty, 1);
    const auto events = journalEvents(guard);
    ASSERT_FALSE(events.empty());
    const auto plan = events.first();
    EXPECT_EQ(plan["event"].asString(), "pyramid.plan");
    EXPECT_EQ(plan["entries_skipped"].asLongInt(), 1);
    EXPECT_EQ(plan["entries_empty"].asLongInt(), 1);
}

// The build journals its run through the session it was given: the level 1 plan, one pyramid.digest per digest,
// one pyramid.level_done per level, and a pyramid.done whose counts match the BuildResult.
TEST(PyramidBuildTest, JournalsPlanDigestsAndDone) {
    MaintenanceJournalGuard guard("maintenance_log/pyramid_build.jsonl");
    Fixture f("pyramid_journals_diary");
    f.saveEntries();
    f.savePages();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(3)
        .WillRepeatedly(Invoke([&](IOpenAIChat::Params, IOpenAIChat::Session messages) {
            // the model writes one link itself and leaves another page's name bare: links_model and links_code
            // are told apart in the journal
            AString answer = "# Тестовая тема\n";
            for (const auto& id : idsFromPrompt(messages)) {
                answer += "- источник {} помнится хорошо\n"_format(id);
            }
            answer += "- [[Лиса]] и Белка Хитрюга гуляли\n";
            return makeStreamingResponse(std::move(answer));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 3.0, 4.0 });
    }));

    const auto session = maintenance_log::begin("sleep");
    auto options = pyramid::BuildOptions {};
    options.topNotes = 1;   // two levels: level_done fires twice
    options.session = session;
    const auto result = f.run(std::move(options));
    ASSERT_EQ(result.built, 3);
    ASSERT_EQ(result.levels, 2);

    const auto events = journalEvents(guard);
    ASSERT_EQ(events.size(), 3u /* digest */ + 2u /* level_done */ + 1u /* plan */ + 1u /* done */);
    const auto plan = events.first();
    EXPECT_EQ(plan["event"].asString(), "pyramid.plan");
    EXPECT_EQ(plan["entries_used"].asLongInt(), 10);
    EXPECT_EQ(plan["entries_skipped"].asLongInt(), 0);
    EXPECT_EQ(plan["clusters"].asLongInt(), 2);
    EXPECT_EQ(plan["trigger"].asString(), "sleep");
    EXPECT_EQ(plan["session"].asString(), session.id);

    // one line per digest: outcome built, the link counters tell the model's links from the code's
    for (const auto& digest : eventsOf(events, "pyramid.digest")) {
        EXPECT_EQ(digest["outcome"].asString(), "built");
        EXPECT_EQ(digest["attempts"].asLongInt(), 1);
        EXPECT_EQ(digest["links_model"].asLongInt(), 1);   // the [[Лиса]] the model wrote itself
        EXPECT_EQ(digest["links_code"].asLongInt(), 1);    // Белка Хитрюга was bare: added by code
        EXPECT_EQ(digest["links_repaired"].asLongInt(), 0);
        EXPECT_TRUE(digest["seconds"].isNumber());
    }

    const auto levelDones = eventsOf(events, "pyramid.level_done");
    ASSERT_EQ(levelDones.size(), 2u);
    EXPECT_EQ(levelDones[0]["level"].asLongInt(), 1);
    EXPECT_EQ(levelDones[0]["built"].asLongInt(), 2);
    EXPECT_EQ(levelDones[0]["failed"].asLongInt(), 0);
    EXPECT_EQ(levelDones[0]["kept"].asLongInt(), 0);
    EXPECT_EQ(levelDones[0]["digests"].asLongInt(), 2);
    EXPECT_EQ(levelDones[1]["level"].asLongInt(), 2);
    EXPECT_EQ(levelDones[1]["built"].asLongInt(), 1);
    EXPECT_EQ(levelDones[1]["digests"].asLongInt(), 1);

    const auto done = eventsOf(events, "pyramid.done");
    ASSERT_EQ(done.size(), 1u);
    EXPECT_EQ(done.first()["built"].asLongInt(), 3);
    EXPECT_EQ(done.first()["failed"].asLongInt(), 0);
    EXPECT_EQ(done.first()["kept"].asLongInt(), 0);
    EXPECT_EQ(done.first()["levels"].asLongInt(), 2);
    EXPECT_EQ(done.first()["entries_used"].asLongInt(), 10);
    EXPECT_EQ(done.first()["entries_skipped"].asLongInt(), 0);
    EXPECT_EQ(done.first()["stopped_by"].asString(), "complete");
    EXPECT_TRUE(done.first()["seconds"].isNumber());
}

// A dry run journals the plan only: no digest events, no pyramid.done.
TEST(PyramidBuildTest, DryRunJournalsPlanOnly) {
    MaintenanceJournalGuard guard("maintenance_log/pyramid_dry.jsonl");
    Fixture f("pyramid_journals_dry_diary");
    f.saveEntries();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_)).Times(0);
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).Times(0);

    const auto session = maintenance_log::begin("cli");
    auto options = pyramid::BuildOptions {};
    options.dryRun = true;
    options.session = session;
    const auto result = f.run(std::move(options));
    EXPECT_EQ(result.entriesUsed, 10);
    maintenance_log::end(session, { .outcome = "done", .seconds = 0.1 });

    const auto events = journalEvents(guard);
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0]["event"].asString(), "pyramid.plan");
    EXPECT_EQ(events[0]["clusters"].asLongInt(), 2);
    EXPECT_EQ(events[1]["event"].asString(), "session.end");
    EXPECT_EQ(events[1]["outcome"].asString(), "done");
}

// Without a session the events still go out: an empty session, trigger "pyramid-build".
TEST(PyramidBuildTest, NoSessionStillJournalsUnderPyramidBuildTrigger) {
    MaintenanceJournalGuard guard("maintenance_log/pyramid_no_session.jsonl");
    Fixture f("pyramid_journals_bare_diary");
    f.saveEntries();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(2)
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    const auto result = f.run({});
    ASSERT_EQ(result.built, 2);

    const auto events = journalEvents(guard);
    ASSERT_GE(events.size(), 2u);
    for (const auto& event : events) {
        EXPECT_EQ(event["trigger"].asString(), "pyramid-build");
        EXPECT_EQ(event["session"].asString(), "");
    }
}

// A digest whose answer never parses journals as failed, with the attempts it burned.
TEST(PyramidBuildTest, JournalsFailedDigests) {
    MaintenanceJournalGuard guard("maintenance_log/pyramid_failed.jsonl");
    Fixture f("pyramid_journals_failed_diary");
    f.saveEntries();

    int chatCalls = 0;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(++chatCalls <= 3 ? AString("просто текст без заголовка и без пунктов")
                                                          : digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    const auto session = maintenance_log::begin("sleep");
    auto options = pyramid::BuildOptions {};
    options.session = session;
    const auto result = f.run(std::move(options));
    ASSERT_EQ(result.built, 1);
    ASSERT_EQ(result.failed, 1);

    const auto events = journalEvents(guard);
    const auto digests = eventsOf(events, "pyramid.digest");
    ASSERT_EQ(digests.size(), 2u);
    // the first digest burned its three temperature-0 attempts and failed: a content failure — the endpoint
    // answered every time, so the reason is format, not transport
    EXPECT_EQ(digests[0]["outcome"].asString(), "failed");
    EXPECT_EQ(digests[0]["reason"].asString(), "format");
    EXPECT_EQ(digests[0]["attempts"].asLongInt(), 3);
    EXPECT_EQ(digests[0]["id"].asString(), "digest-L1-0001");
    EXPECT_EQ(digests[1]["outcome"].asString(), "built");

    const auto done = eventsOf(events, "pyramid.done");
    ASSERT_EQ(done.size(), 1u);
    EXPECT_EQ(done.first()["built"].asLongInt(), 1);
    EXPECT_EQ(done.first()["failed"].asLongInt(), 1);
    EXPECT_EQ(done.first()["failed_transport"].asLongInt(), 0);
    EXPECT_EQ(done.first()["failed_format"].asLongInt(), 1);
    EXPECT_EQ(done.first()["stopped_by"].asString(), "complete");
}

// The journal tells a dead endpoint from a rejected answer: a failed pyramid.digest carries reason=transport
// when the requests got no answer.
TEST(PyramidBuildTest, JournalsTransportFailures) {
    MaintenanceJournalGuard guard("maintenance_log/pyramid_transport_abort.jsonl");
    Fixture f("pyramid_journals_transport_diary");
    f.saveEntries();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_)).WillRepeatedly(Invoke([](auto, auto) {
        return makeNoAnswerResponse();
    }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    const auto session = maintenance_log::begin("sleep");
    auto options = pyramid::BuildOptions {};
    options.session = session;
    const auto result = f.run(std::move(options));
    ASSERT_EQ(result.failed, 2);   // no --abort-after: both clusters burn their attempts
    ASSERT_EQ(result.failedTransport, 2);

    const auto events = journalEvents(guard);
    const auto digests = eventsOf(events, "pyramid.digest");
    ASSERT_EQ(digests.size(), 2u);
    EXPECT_EQ(digests[0]["outcome"].asString(), "failed");
    EXPECT_EQ(digests[0]["reason"].asString(), "transport");
    EXPECT_EQ(digests[0]["attempts"].asLongInt(), 3);

    const auto done = eventsOf(events, "pyramid.done");
    ASSERT_EQ(done.size(), 1u);
    EXPECT_EQ(done.first()["failed_transport"].asLongInt(), 2);
    EXPECT_EQ(done.first()["failed_format"].asLongInt(), 0);
}

// ---------------------------------------------------------------- the nightly build (buildIncremental)

TEST(PyramidIncrementalTest, VerifiedMailUpdateRebuildsTheDependentBranchAcrossRestart) {
    Fixture f("pyramid_memory_updates");
    const AString old = "Ira plays the violin.";
    f.diary.pages().save({ .title = "Ira", .properties = { { "id", "200" } }, .note = old });
    f.diary.pages().save({ .title = "Another Ira", .aliases = { "Ira" }, .properties = { { "id", "201" } }, .note = old });
    f.diary.save({ .id = "1776310400", .users = { 200 }, .freeformBody = old + " Ira restores old clocks." });
    f.diary.save({ .id = "1776310500", .users = { 201 }, .freeformBody = old });
    const auto dir = f.diaryDir / "digests";
    dir.makeDirs();
    const auto leaf = dir / "digest-L1-0001 Ira.md";
    const auto parent = dir / "digest-L2-0001 Evening.md";
    const auto other = dir / "digest-L1-0002 Another Ira.md";
    AFileOutputStream(leaf) << "# Ira\n\n- " + old + "\n\n## Sources\n- [[1776310400]]\n";
    AFileOutputStream(parent) << "# Evening\n\n- Ira is a violinist.\n\n## Sources\n- [[digest-L1-0001 Ira]]\n";
    AFileOutputStream(other) << "# Another Ira\n\n- " + old + "\n\n## Sources\n- [[1776310500]]\n";
    const auto otherBytes = AByteBuffer::fromStream(AFileInputStream(other));

    const AString replace =
        R"(Update: {"page_id":200,"source":"mail:letter-7","target":"digest-L1-0001","relation":"replaces","old":"Ira plays the violin.","quote":"I don't play the violin."})";
    const AString supplement =
        R"(Update: {"page_id":200,"source":"mail:letter-7","target":"digest-L1-0001","relation":"supplements","old":"","quote":"I repair pocket watches."})";
    const AString namesake =
        R"(Update: {"page_id":200,"source":"mail:letter-7","target":"digest-L1-0002","relation":"replaces","old":"Ira plays the violin.","quote":"I don't play the violin."})";
    const memory_update::SourceChannel mail { .verify = [](const memory_update::Update& update) {
        return AFuture<bool>::fromValue(update.pageId == 200 && update.source == "mail:letter-7" &&
            AStringView("I don't play the violin. I repair pocket watches.").contains(update.quote));
    } };
    const auto entries = util::await_synchronously(util::diarySaveEntries(
        f.diary, replace + "\n---\n" + supplement + "\n---\n" + namesake, {}, {}, mail));
    ASSERT_EQ(entries.size(), 2);
    const auto persisted = memory_update::fromProperty(entries[0].extraFrontmatter.front());
    ASSERT_TRUE(persisted);
    EXPECT_EQ(persisted->sourceEntries, AStringVector { "1776310400" });
    f.diary.reload();
    const auto otherPage = f.diary.pages().byId(201);
    ASSERT_TRUE(otherPage);
    EXPECT_FALSE(page_tools::renderPageFull(f.diary, *otherPage).contains(entries[0].fileName));

    const auto readParent = [](Diary& diary) {
        auto read = tools::diaryRead(diary);
        OpenAITools actions {};
        return util::await_synchronously(read.handler({ .tools = actions,
            .args = AJson::Object { { "note", "digest-L2-0001" } },
            .temporaryContext = emptySession(), .allToolCalls = noToolCalls() }));
    };
    const auto stale = readParent(f.diary);
    EXPECT_TRUE(stale.contains("awaits rebuild"));
    EXPECT_TRUE(stale.contains("I don't play the violin."));
    EXPECT_TRUE(stale.contains("I repair pocket watches."));
    EXPECT_TRUE(stale.contains(entries[0].fileName));
    EXPECT_FALSE(stale.contains("Ira is a violinist."));

    bool endpointAvailableForParent = false;
    AStringVector rebuiltFrom;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            const auto ids = idsFromPrompt(messages);
            EXPECT_EQ(ids.size(), 1);
            if (ids.empty()) {
                return makeNoAnswerResponse();
            }
            rebuiltFrom << ids.front();
            EXPECT_TRUE(messages.last().content.contains("I don't play the violin."));
            EXPECT_TRUE(messages.last().content.contains("I repair pocket watches."));
            EXPECT_FALSE(messages.last().content.contains(old));
            if (ids.front() == "digest-L1-0001" && !endpointAvailableForParent) {
                return makeNoAnswerResponse("HTTP 500");
            }
            return makeStreamingResponse("# Updated notes\n- Ira restores old clocks.\n- Ira repairs pocket watches.");
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).Times(2)
        .WillRepeatedly(Invoke([](auto&&...) {
            return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 1.0, 0.0 });
        }));

    const auto first = f.runIncremental({});
    EXPECT_EQ(first.built, 1);
    EXPECT_EQ(first.failedTransport, 1);
    EXPECT_EQ(first.pendingUpdates, 1);
    EXPECT_TRUE(readParent(f.diary).contains("awaits rebuild"));

    Diary reopened({ .diaryDir = f.diaryDir, .openAI = f.openAI });
    EXPECT_TRUE(readParent(reopened).contains("awaits rebuild"));
    endpointAvailableForParent = true;
    rebuiltFrom.clear();
    const auto options = pyramid::BuildOptions { .diaryDir = f.diaryDir, .openAI = f.openAI };
    const auto second = util::await_synchronously(pyramid::buildIncremental(options, reopened));
    EXPECT_EQ(second.built, 1);
    EXPECT_EQ(second.pendingUpdates, 0);
    EXPECT_EQ(rebuiltFrom, AStringVector { "digest-L1-0001" });
    const auto current = readParent(reopened);
    EXPECT_FALSE(current.contains("awaits rebuild"));
    EXPECT_FALSE(current.contains("Ira is a violinist."));
    EXPECT_TRUE(current.contains("I don't play the violin."));
    EXPECT_TRUE(current.contains("I repair pocket watches."));
    EXPECT_TRUE(current.contains(entries[0].fileName));
    EXPECT_EQ(AByteBuffer::fromStream(AFileInputStream(other)), otherBytes);
    EXPECT_TRUE(parent.isRegularFileExists());
    EXPECT_TRUE(leaf.isRegularFileExists());
    EXPECT_EQ(f.noteCount(), 3);
    EXPECT_EQ(util::await_synchronously(pyramid::buildIncremental(options, reopened)).built, 0);
    EXPECT_EQ(rebuiltFrom.size(), 1);
}

// A clean slate: every entry lands in exactly one level-1 digest, numbering starts at 1, and a second run with
// no new entries makes zero model calls.
TEST(PyramidIncrementalTest, CoversEveryEntryOnceAndSecondRunDoesNothing) {
    Fixture f("pyramid_incremental_clean_diary");
    f.saveEntries();

    int chatCalls = 0;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            ++chatCalls;
            return makeStreamingResponse(incrementalDigestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 3.0, 4.0 });
    }));

    const auto first = f.runIncremental({});
    EXPECT_EQ(first.built, 2);
    EXPECT_EQ(first.failed, 0);
    EXPECT_EQ(first.entriesUsed, 10);
    EXPECT_EQ(first.entriesSkipped, 0);
    EXPECT_EQ(first.levels, 1);
    EXPECT_EQ(f.noteCount(), 2);

    Digests digests({ .diaryDir = f.diaryDir });
    const auto all = digests.list();
    ASSERT_EQ(all.size(), 2u);
    ASet<AString> coveredIds;
    for (const auto& digest : all) {
        EXPECT_EQ(digest.level, 1);
        EXPECT_TRUE(digest.id == "digest-L1-0001" || digest.id == "digest-L1-0002") << digest.id;
        for (const auto& source : Digests::classifySources(f.diary, all, digest)) {
            EXPECT_EQ(source.kind, Digests::Source::Kind::ENTRY);
            coveredIds.insert(source.id);
        }
    }
    // every entry exactly once
    EXPECT_EQ(coveredIds.size(), 10u);

    // the second run: nothing due, no requests at all
    const auto second = f.runIncremental({});
    EXPECT_EQ(second.built, 0);
    EXPECT_EQ(second.failed, 0);
    EXPECT_EQ(second.entriesUsed, 0);
    EXPECT_EQ(second.levels, 0);
    EXPECT_EQ(chatCalls, 2);
    EXPECT_EQ(f.noteCount(), 2);
}

// New entries: only new digests are written, numbering continues, and the old digest files are never rewritten
// (byte-identical content, unchanged modification time).
TEST(PyramidIncrementalTest, NewEntriesContinueNumberingWithoutRewritingOldDigests) {
    Fixture f("pyramid_incremental_grow_diary");
    f.saveEntries();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(incrementalDigestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    ASSERT_EQ(f.runIncremental({}).built, 2);

    const auto digestsDir = f.diaryDir / "digests";
    struct NoteSnapshot {
        AString fileName;
        AString text;
        time_t modifiedAt;
    };
    AVector<NoteSnapshot> before;
    for (const auto& path : digestsDir.listDir()) {
        before << NoteSnapshot { .fileName = path.filename(),
                                 .text = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(path))),
                                 .modifiedAt = APathView(path).fileModifyTime() };
    }
    ASSERT_EQ(before.size(), 2u);

    // ten new entries arrive (with sidecars, as the app would have written them — fingerprints included): two
    // more digests
    EmbeddingStore store(f.diaryDir / ".kuni" / "embeddings");
    for (int i = 0; i < 10; ++i) {
        const auto id = "{}"_format(1'776'310'400L + 10'000 + i * 100);
        const auto body = i < 5 ? "Лиса снова гуляла по парку номер {}"_format(i)
                                : "Белка снова собирала орехи номер {}"_format(i);
        f.diary.save(Diary::EntryEx {
          .id = id,
          .freeformBody = body,
        });
        store.store(id, i < 5 ? std::valarray<double> { 1.0, 0.05 } : std::valarray<double> { 0.05, 1.0 },
                    EmbeddingStore::fingerprint(Diary::embeddingInput(body)));
    }
    f.diary.reload();

    const auto second = f.runIncremental({});
    EXPECT_EQ(second.built, 2);
    EXPECT_EQ(f.noteCount(), 4);

    Digests digests({ .diaryDir = f.diaryDir });
    EXPECT_TRUE(digests.find("digest-L1-0003").hasValue());
    EXPECT_TRUE(digests.find("digest-L1-0004").hasValue());
    // the old notes are untouched
    for (const auto& snapshot : before) {
        const auto path = digestsDir / snapshot.fileName;
        ASSERT_TRUE(path.isRegularFileExists());
        EXPECT_EQ(AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(path))), snapshot.text)
          << snapshot.fileName;
        EXPECT_EQ(APathView(path).fileModifyTime(), snapshot.modifiedAt) << snapshot.fileName;
    }
}

TEST(PyramidIncrementalTest, SeedTakesCoherentUncoveredNeverCovered) {
    Fixture f("pyramid_incremental_coverage_diary");
    EmbeddingStore store(f.diaryDir / ".kuni" / "embeddings");
    AVector<std::pair<AString, std::valarray<double>>> entries = {
        { "1776310400", std::valarray<double> { 1.0, 0.01 } },   // Лиса — covered
        { "1776310500", std::valarray<double> { 1.0, 0.02 } },   // Лиса — covered
        { "1776310600", std::valarray<double> { 0.98, 0.03 } },  // near the covered pair, but uncovered
        { "1776310700", std::valarray<double> { 0.02, 0.99 } },  // far away
        { "1776310800", std::valarray<double> { 0.97, 0.04 } },
        { "1776310900", std::valarray<double> { 0.96, 0.05 } },
    };
    for (const auto& [id, vector] : entries) {
        const auto body = "Лиса и Белка отмечены в записи {}"_format(id);
        f.diary.save(Diary::EntryEx { .id = id, .freeformBody = body });
        store.store(id, vector, EmbeddingStore::fingerprint(Diary::embeddingInput(body)));
    }
    // the note names of the two covered entries, as the diary named the files
    AStringVector coveredNoteNames;
    for (const auto& id : { AString("1776310400"), AString("1776310500") }) {
        for (const auto& entry : f.diary.list()) {
            if (entry.id == id) {
                coveredNoteNames << entry.fileStemOrId();
            }
        }
    }
    ASSERT_EQ(coveredNoteNames.size(), 2u);
    writeDigestNote(f.diaryDir / "digests", "digest-L1-0001", "Покрытая тема",
                    { coveredNoteNames[0], coveredNoteNames[1] });

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(1)
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(incrementalDigestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    const auto result = f.runIncremental({});
    ASSERT_EQ(result.built, 1);
    EXPECT_THAT(sourceIdsOf(f.diary, f.diaryDir, "digest-L1-0002"),
                testing::UnorderedElementsAre("1776310600", "1776310800", "1776310900"));
}

TEST(PyramidIncrementalTest, UncoveredPairWaitsForRelatedEntryFromAnotherDate) {
    Fixture f("pyramid_incremental_wait_for_related_diary");
    EmbeddingStore store(f.diaryDir / ".kuni" / "embeddings");
    const auto save = [&](AString id, AString body) {
        f.diary.save(Diary::EntryEx { .id = id, .freeformBody = body });
        store.store(id, std::valarray<double> { 1.0, 0.0 }, EmbeddingStore::fingerprint(Diary::embeddingInput(body)));
    };
    save("1776310400", "Незнакомец спросил дорогу");
    save("1776310500", "Незнакомцу объяснили, как пройти к парку");
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_)).Times(0);
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).Times(0);
    EXPECT_EQ(f.runIncremental({}).built, 0);
    EXPECT_EQ(f.noteCount(), 0);
    EXPECT_EQ(f.diary.list().size(), 2u);
    ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(&*f.openAI));

    save("1798000000", "Незнакомец вернулся и рассказал, что нашёл парк");
    f.diary.reload();
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(1)
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(incrementalDigestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillOnce(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 1.0, 0.0 });
    }));
    ASSERT_EQ(f.runIncremental({}).built, 1);
    EXPECT_THAT(sourceIdsOf(f.diary, f.diaryDir, "digest-L1-0001"),
                testing::UnorderedElementsAre("1776310400", "1776310500", "1798000000"));
}

// The seed picker: with a seeded engine the seed is the most recent item in the 0.8 branch and a random one
// otherwise — and both branches do occur.
TEST(PyramidIncrementalTest, SeedPickerFollowsTheOwnerRule) {
    bool recentBranch = false;
    bool randomBranch = false;
    for (unsigned seed = 0; seed < 200; ++seed) {
        std::default_random_engine engine(seed);
        std::default_random_engine mirror(seed);   // replays the draws to compute the expected index
        const auto picked = pyramid::pickSeedIndex(7, engine);
        const auto roll = std::uniform_real_distribution<>(0.0, 1.0)(mirror);
        std::size_t expected;
        if (roll < pyramid::MOST_RECENT_SEED_PROBABILITY) {
            expected = 6;   // the most recent of seven (the items arrive oldest first)
            recentBranch = true;
        } else {
            expected = std::uniform_int_distribution<std::size_t>(0, 6)(mirror);
            randomBranch = true;
        }
        ASSERT_EQ(picked, expected) << "seed " << seed;
    }
    EXPECT_TRUE(recentBranch);
    EXPECT_TRUE(randomBranch);
    // a single uncovered item is always the seed
    std::default_random_engine engine(0);
    EXPECT_EQ(pyramid::pickSeedIndex(1, engine), 0u);
}

// The pure selection: the seed plus its nearest uncovered neighbours, up to the target, then the rest.
TEST(PyramidIncrementalTest, SelectionClustersNearestFirst) {
    pyramid_cluster::VectorMatrix matrix { .dimension = 2 };
    const auto append = [&matrix](std::valarray<double> vector) {
        const auto norm = std::sqrt((vector * vector).sum());
        for (std::size_t i = 0; i < matrix.dimension; ++i) {
            matrix.cells << static_cast<float>(vector[i] / norm);
        }
    };
    append({ 1.0, 0.0 });
    append({ 0.99, 0.02 });
    append({ 0.98, 0.04 });
    append({ 0.02, 0.99 });
    append({ 0.04, 0.98 });
    append({ 0.06, 0.97 });

    const auto clusters = pyramid::coherentClusters(matrix, [](auto) { return std::size_t { 0 }; }, 3);
    ASSERT_EQ(clusters.size(), 2u);
    EXPECT_EQ((AVector<std::size_t> { clusters[0].begin(), clusters[0].end() }),
              (AVector<std::size_t> { 0, 1, 2 }));
    EXPECT_EQ((AVector<std::size_t> { clusters[1].begin(), clusters[1].end() }),
              (AVector<std::size_t> { 3, 4, 5 }));
}

TEST(PyramidIncrementalTest, CosineFloorIsInclusiveAndAppliesToEveryPair) {
    const pyramid_cluster::VectorMatrix matrix {
        .dimension = 2,
        .cells = { 1.f, 0.f, 0.60f, 0.80f, 0.60f, -0.80f, 0.60f, 0.80f },
    };
    // Both sides meet the seed at exactly the floor, but the two sides are unrelated to each other.
    const auto clusters = pyramid::coherentClusters(matrix, [](auto) { return std::size_t { 0 }; });
    ASSERT_EQ(clusters.size(), 1u);
    EXPECT_THAT(clusters.front(), testing::ElementsAre(0, 1, 3));
}

TEST(PyramidIncrementalTest, UnsuccessfulSeedLeavesItsNeighbourAvailable) {
    const pyramid_cluster::VectorMatrix matrix {
        .dimension = 2,
        .cells = { 1.f, 0.f, 0.60f, 0.80f, 0.f, 1.f, 0.f, 1.f },
    };
    const auto clusters = pyramid::coherentClusters(matrix, [](auto) { return std::size_t { 0 }; });
    ASSERT_EQ(clusters.size(), 1u);
    EXPECT_THAT(clusters.front(), testing::ElementsAre(1, 2, 3));
}

/**
 * @brief Writes `count` level-1 digest notes with sidecar vectors and no sources (nothing above them), so they
 *       are all uncovered at the climb.
 */
void writeUncoveredLevelOneDigests(const APath& digestsDir, EmbeddingStore& store, int count) {
    for (int i = 1; i <= count; ++i) {
        const auto id = "digest-L1-{:04}"_format(i);
        writeDigestNote(digestsDir, id, "Тема", {});
        // as the builder writes it: the record knows its input (the visible title, a newline, the text)
        store.store(id, std::valarray<double> { 1.0, 0.01 * i },
                    EmbeddingStore::fingerprint("Тема\n- пункт темы {}"_format(id)));
    }
}

// Roll-ups at an intermediate level: fewer than six uncovered level-1 digests wait; six roll up into one
// level-2 digest, which cites six level-1 digests and leaves the rest untouched.
TEST(PyramidIncrementalTest, FewerThanSixUncoveredWait) {
    Fixture f("pyramid_incremental_rollup_five_diary");
    auto digestsDir = f.diaryDir / "digests";
    EmbeddingStore store(f.diaryDir / ".kuni" / "embeddings");
    writeUncoveredLevelOneDigests(digestsDir, store, 6);
    // the level-2 digest covers digest-L1-0001: five level-1 digests stay uncovered — fewer than six, they wait
    writeDigestNote(f.diaryDir / "digests", "digest-L2-0001", "Верхняя тема", { "digest-L1-0001" });

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_)).Times(0);
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).Times(0);

    const auto result = f.runIncremental({});
    EXPECT_EQ(result.built, 0);
    EXPECT_EQ(result.levels, 0);
    EXPECT_EQ(f.noteCount(), 7);   // six level-1 + one level-2, nothing added
}

TEST(PyramidIncrementalTest, SixUncoveredRollUpIntoOneLevelTwoDigest) {
    Fixture f("pyramid_incremental_rollup_six_diary");
    auto digestsDir = f.diaryDir / "digests";
    EmbeddingStore store(f.diaryDir / ".kuni" / "embeddings");
    writeUncoveredLevelOneDigests(digestsDir, store, 7);
    writeDigestNote(digestsDir, "digest-L2-0001", "Верхняя тема", { "digest-L1-0001" });

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(1)
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(incrementalDigestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    const auto result = f.runIncremental({});
    ASSERT_EQ(result.built, 1);
    EXPECT_EQ(result.levels, 2);

    Digests digests({ .diaryDir = f.diaryDir });
    const auto rolled = digests.find("digest-L2-0002");
    ASSERT_TRUE(rolled.hasValue());
    const auto sources = sourceIdsOf(f.diary, f.diaryDir, "digest-L2-0002");
    ASSERT_EQ(sources.size(), 6u);
    // digest-L1-0001 is already covered by digest-L2-0001: it is never a member of the new roll-up
    EXPECT_EQ(std::count(sources.begin(), sources.end(), AString("digest-L1-0001")), 0);

    // the climb stops at the new level 2: two digests uncovered, nothing above, fewer than the top allowance
    const auto second = f.runIncremental({});
    EXPECT_EQ(second.built, 0);
    EXPECT_EQ(f.noteCount(), 9);
}

// Roll-ups at the top level, where nothing sits above: a level of 51 uncovered digests builds a level above
// (one digest, the rest stays below the allowance), a level of 50 stays as it is.
TEST(PyramidIncrementalTest, TopLevelOf51BuildsAboveOf50DoesNot) {
    {
        Fixture f("pyramid_incremental_top_fifty_diary");
        EmbeddingStore store(f.diaryDir / ".kuni" / "embeddings");
        writeUncoveredLevelOneDigests(f.diaryDir / "digests", store, 50);
        EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_)).Times(0);
        EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).Times(0);
        const auto result = f.runIncremental({});
        EXPECT_EQ(result.built, 0);
        EXPECT_EQ(result.levels, 0);
        EXPECT_EQ(f.noteCount(), 50);
    }
    {
        Fixture f("pyramid_incremental_top_fiftyone_diary");
        EmbeddingStore store(f.diaryDir / ".kuni" / "embeddings");
        writeUncoveredLevelOneDigests(f.diaryDir / "digests", store, 51);
        EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
            .Times(1)
            .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
                return makeStreamingResponse(incrementalDigestAnswerFor(messages));
            }));
        EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
            return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
        }));
        const auto result = f.runIncremental({});
        ASSERT_EQ(result.built, 1);
        EXPECT_EQ(result.levels, 2);
        const auto sources = sourceIdsOf(f.diary, f.diaryDir, "digest-L2-0001");
        ASSERT_EQ(sources.size(), 6u);
        EXPECT_EQ(f.noteCount(), 52);
    }
}

TEST(PyramidIncrementalTest, UnrelatedDigestsAndPairsDoNotCreateAnotherLevel) {
    Fixture f("pyramid_incremental_unrelated_rollup_diary");
    const auto digestsDir = f.diaryDir / "digests";
    EmbeddingStore store(f.diaryDir / ".kuni" / "embeddings");
    for (int i = 1; i <= 5; ++i) {
        const auto id = "digest-L1-{:04}"_format(i);
        writeDigestNote(digestsDir, id, "Тема", {});
        std::valarray<double> vector(0.0, 3);
        vector[(i - 1) / 2] = 1.0;
        store.store(id, vector, EmbeddingStore::fingerprint("Тема\n- пункт темы {}"_format(id)));
    }

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_)).Times(0);
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).Times(0);
    const auto result = f.runIncremental({ .topNotes = 4 });
    EXPECT_EQ(result.built, 0);
    EXPECT_EQ(result.levels, 0);
    EXPECT_EQ(f.noteCount(), 5);
}

TEST(PyramidIncrementalTest, HigherLevelCanRollUpWhileLowerLevelWaits) {
    Fixture f("pyramid_incremental_existing_upper_diary");
    const auto digestsDir = f.diaryDir / "digests";
    writeDigestNote(digestsDir, "digest-L1-0001", "Тема", {});
    EmbeddingStore store(f.diaryDir / ".kuni" / "embeddings");
    for (int i = 1; i <= 3; ++i) {
        const auto id = "digest-L2-{:04}"_format(i);
        writeDigestNote(digestsDir, id, "Тема", { "digest-L1-0001" });
        store.store(id, std::valarray<double> { 1.0, 0.0 },
                    EmbeddingStore::fingerprint("Тема\n- пункт темы {}"_format(id)));
    }

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .WillOnce(Invoke([](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(incrementalDigestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillOnce(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 1.0, 0.0 });
    }));
    const auto result = f.runIncremental({ .topNotes = 2 });
    EXPECT_EQ(result.built, 1);
    EXPECT_EQ(result.levels, 3);
    EXPECT_THAT(sourceIdsOf(f.diary, f.diaryDir, "digest-L3-0001"),
                testing::UnorderedElementsAre("digest-L2-0001", "digest-L2-0002", "digest-L2-0003"));
}

/**
 * @brief Twenty entries in four tight groups of five: four clusters, so the abort guard has something to stop.
 */
void saveFourGroups(Fixture& f) {
    EmbeddingStore store(f.diaryDir / ".kuni" / "embeddings");
    for (int i = 0; i < 20; ++i) {
        const auto id = "{}"_format(1'776'310'400L + i * 100);
        const auto body = "Лиса, Белка, Незнакомец и Lara в записи номер {}"_format(i);
        f.diary.save(Diary::EntryEx {
          .id = id,
          .freeformBody = body,
        });
        const auto fingerprint = EmbeddingStore::fingerprint(Diary::embeddingInput(body));
        switch (i / 5) {
            case 0: store.store(id, std::valarray<double> { 1.0, 0.01 }, fingerprint); break;
            case 1: store.store(id, std::valarray<double> { 0.01, 1.0 }, fingerprint); break;
            case 2: store.store(id, std::valarray<double> { -1.0, 0.01 }, fingerprint); break;
            case 3: store.store(id, std::valarray<double> { 0.01, -1.0 }, fingerprint); break;
            default: break;
        }
    }
}

// Three digests whose requests get no answer in a row stop the night: nothing more is launched, and a later run
// resumes where it stopped. Rejected answers (the endpoint answering) do not stop it — the nightly build always
// runs to the end.
TEST(PyramidIncrementalTest, TransportFailuresAbortAndALaterRunResumes) {
    Fixture f("pyramid_incremental_abort_diary");
    saveFourGroups(f);

    bool endpointDead = true;
    int chatCalls = 0;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            ++chatCalls;
            return endpointDead ? makeNoAnswerResponse() : makeStreamingResponse(incrementalDigestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    auto options = pyramid::BuildOptions {};
    options.abortAfter = 3;
    const auto first = f.runIncremental(options);
    EXPECT_EQ(first.built, 0);
    EXPECT_EQ(first.failed, 3);            // three digests, each after its three dead requests
    EXPECT_EQ(first.failedTransport, 3);
    EXPECT_EQ(first.failedFormat, 0);
    EXPECT_EQ(first.abortedAfterFailures, 3);
    EXPECT_EQ(first.levels, 0);
    EXPECT_EQ(chatCalls, 9);               // the fourth cluster was never launched
    EXPECT_EQ(f.noteCount(), 0);

    endpointDead = false;
    const auto second = f.runIncremental(options);
    EXPECT_EQ(second.built, 4);
    EXPECT_EQ(second.failed, 0);
    EXPECT_EQ(second.abortedAfterFailures, 0);
    EXPECT_EQ(f.noteCount(), 4);
}

// The night the rehearsal vault actually had: every request answered, the answers for the indigestible clusters
// rejected, three (or more) of them in a row — and the build still walks every cluster to the end. The
// abort-after guard is for a dead endpoint only.
TEST(PyramidIncrementalTest, ContentFailuresNeverStopTheNight) {
    Fixture f("pyramid_incremental_content_diary");
    saveFourGroups(f);

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(12)   // four clusters, three temperature-0 attempts each: every cluster gets its chance
        .WillRepeatedly(Invoke([](auto, auto) {
            return makeStreamingResponse(AString("просто текст без заголовка и без пунктов"));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    auto options = pyramid::BuildOptions {};
    options.abortAfter = 3;
    const auto result = f.runIncremental(std::move(options));
    EXPECT_EQ(result.built, 0);
    EXPECT_EQ(result.failed, 4);
    EXPECT_EQ(result.failedFormat, 4);
    EXPECT_EQ(result.failedTransport, 0);
    EXPECT_EQ(result.abortedAfterFailures, 0);
    EXPECT_EQ(f.noteCount(), 0);
}

/**
 * @brief Twelve entries in two tight groups of six: whatever entry seeds a cluster, the seed's five nearest
 *       neighbours are its own group, so every night clusters the same two memberships no matter which entry the
 *       (deterministic, engine-state-dependent) seed picker starts from. The give-up cache keys on exactly that.
 */
void saveTwoGroupsOfSix(Fixture& f) {
    EmbeddingStore store(f.diaryDir / ".kuni" / "embeddings");
    for (int i = 0; i < 12; ++i) {
        const auto id = "{}"_format(1'776'310'400L + i * 100);
        const bool lisa = i < 6;
        const auto body =
          lisa ? "Лиса гуляла по парку номер {}"_format(i) : "Белка собирала орехи номер {}"_format(i);
        f.diary.save(Diary::EntryEx {
          .id = id,
          .freeformBody = body,
        });
        store.store(id, lisa ? std::valarray<double> { 1.0, 0.01 * (i + 1) }
                             : std::valarray<double> { 0.01 * (i - 5), 1.0 },
                    EmbeddingStore::fingerprint(Diary::embeddingInput(body)));
    }
}

/**
 * @brief The give-up state on disk: the failed nights summed over every cluster of the vault.
 */
int sumFails(const APath& diaryDir) {
    int sum = 0;
    for (const auto& [key, record] : pyramid_failed::load(diaryDir).clusters) {
        sum += record.fails;
    }
    return sum;
}

// Clusters that fail with a content failure three nights running are given up: journaled, counted, reported by
// the dry run, no request goes out — until --retry-given-up retries them once, and a success clears the counter.
TEST(PyramidIncrementalTest, GivenUpAfterThreeFailedNights) {
    MaintenanceJournalGuard guard("maintenance_log/pyramid_give_up.jsonl");
    Fixture f("pyramid_incremental_give_up_diary");
    saveTwoGroupsOfSix(f);

    // every re-arm also re-arms the embeddings: the digests that get built need their sidecar vectors
    const auto rearmChat = [&](bool healthy, int* callCounter = nullptr) {
        testing::Mock::VerifyAndClearExpectations(&*f.openAI);
        EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
            .WillRepeatedly(Invoke([&, healthy, callCounter](auto, IOpenAIChat::Session messages) {
                if (callCounter != nullptr) {
                    *callCounter += 1;
                }
                return healthy ? makeStreamingResponse(incrementalDigestAnswerFor(messages))
                               : makeStreamingResponse(AString("просто текст без заголовка и без пунктов"));
            }));
        EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
            return AFuture<std::valarray<double>>(std::valarray<double> { 3.0, 4.0 });
        }));
    };
    rearmChat(false);

    // three nights: every due cluster earns one content failure per night (the clustering is deterministic, so
    // the same clusters come back night after night — exactly the rehearsal vault's situation)
    for (int night = 1; night <= 3; ++night) {
        const auto result = f.runIncremental({});
        EXPECT_EQ(result.built, 0);
        EXPECT_EQ(result.failed, 2);
        EXPECT_EQ(result.failedFormat, 2);
        EXPECT_EQ(result.givenUp, 0);
        EXPECT_EQ(sumFails(f.diaryDir), 2 * night);
    }

    // the fourth night: the clusters are skipped without a single request
    {
        int chatCalls = 0;
        rearmChat(false, &chatCalls);
        const auto result = f.runIncremental({});
        EXPECT_EQ(result.built, 0);
        EXPECT_EQ(result.failed, 0);
        EXPECT_EQ(result.givenUp, 2);
        EXPECT_EQ(chatCalls, 0);           // given up: no request goes out
        EXPECT_EQ(f.noteCount(), 0);

        const auto digests = eventsOf(journalEvents(guard), "pyramid.digest");
        int givenUpJournaled = 0;
        for (const auto& digest : digests) {
            if (digest["outcome"].asString() == "given_up") {
                ++givenUpJournaled;
                EXPECT_EQ(digest["attempts"].asLongInt(), 0);
            }
        }
        EXPECT_EQ(givenUpJournaled, 2);
    }

    // --retry-given-up retries the written-off clusters once; still unhealthy, the counters grow past the
    // threshold and later nights keep skipping
    {
        rearmChat(false);
        const auto result = f.runIncremental({ .retryGivenUp = true });
        EXPECT_EQ(result.failed, 2);
        EXPECT_EQ(result.givenUp, 0);
        EXPECT_EQ(sumFails(f.diaryDir), 8);
    }

    // the repair: the endpoint is healthy, the retry builds everything and clears the counters
    {
        rearmChat(true);
        const auto result = f.runIncremental({ .retryGivenUp = true });
        EXPECT_EQ(result.built, 2);
        EXPECT_EQ(result.failed, 0);
        EXPECT_EQ(f.noteCount(), 2);
        EXPECT_EQ(sumFails(f.diaryDir), 0);   // a success clears the counter
    }

    // nothing is due anymore: not a single request
    {
        int calls = 0;
        rearmChat(true, &calls);
        const auto result = f.runIncremental({});
        EXPECT_EQ(result.built, 0);
        EXPECT_EQ(result.givenUp, 0);
        EXPECT_EQ(calls, 0);
    }
}

// A night whose requests get no answer leaves the give-up counters alone: a dead endpoint is nobody's fault,
// and the nights it wasted do not push the clusters closer to being written off.
TEST(PyramidIncrementalTest, TransportFailuresNeverTouchTheGiveUpCounter) {
    Fixture f("pyramid_incremental_give_up_transport_diary");
    saveTwoGroupsOfSix(f);

    bool endpointDead = false;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .WillRepeatedly(Invoke([&](auto, auto) {
            return endpointDead ? makeNoAnswerResponse()
                                : makeStreamingResponse(AString("просто текст без заголовка и без пунктов"));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 3.0, 4.0 });
    }));

    // night 1: content failures (one counter tick per cluster); night 2: the endpoint is down (no ticks)
    EXPECT_EQ(f.runIncremental({}).failedFormat, 2);
    EXPECT_EQ(sumFails(f.diaryDir), 2);
    endpointDead = true;
    const auto second = f.runIncremental({});
    EXPECT_EQ(second.failedTransport, 2);
    EXPECT_EQ(sumFails(f.diaryDir), 2);   // untouched
}

// The give-up key is the cluster's membership: the same members in any order are one key, a changed membership
// is a new one.
TEST(PyramidFailedCacheTest, ClusterKeyIsTheMembership) {
    const auto key = pyramid_failed::clusterKey(AVector<AString> { "b", "aaa", "cc" });
    EXPECT_EQ(key, pyramid_failed::clusterKey(AVector<AString> { "aaa", "cc", "b" }));
    EXPECT_NE(key, pyramid_failed::clusterKey(AVector<AString> { "b", "aaa", "cc", "d" }));
    EXPECT_NE(key, pyramid_failed::clusterKey(AVector<AString> { "b", "aaa" }));
    EXPECT_EQ(pyramid_failed::clusterKey(AVector<AString> {}),
              pyramid_failed::clusterKey(AVector<AString> {}));
}

/**
 * @brief The prose the rehearsal night actually got: substantive, two sentences, no heading, no bullets (the
 *       fiction of the incident, minus the real names).
 */
AString proseAnswer() {
    return "Куни весь день чинила прожектор в клубе. Потом спорила с Белкой из-за орехов, а Лиса принесла чай.";
}

// A substantive answer that never grew a heading gets one more attempt at temperature 0.1 with the format
// instruction made explicit; an answer that comes back still heading-less but substantive is taken with a
// conservative title — the first sentence — and the rest as the body.
TEST(PyramidIncrementalTest, HeadingFallbackKeepsSubstantiveProseWithAConservativeTitle) {
    MaintenanceJournalGuard guard("maintenance_log/pyramid_title_fallback.jsonl");
    Fixture f("pyramid_incremental_prose_diary");
    f.saveEntries();

    AVector<float> temperatures;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(8)   // two clusters: three temperature-0 attempts and one heated retry each
        .WillRepeatedly(Invoke([&](IOpenAIChat::Params params, auto) {
            temperatures << params.temperature.valueOr(-1.f);
            return makeStreamingResponse(proseAnswer());
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 3.0, 4.0 });
    }));

    const auto result = f.runIncremental({});
    ASSERT_EQ(result.built, 2);
    EXPECT_EQ(result.failed, 0);
    EXPECT_EQ(f.noteCount(), 2);
    ASSERT_EQ(temperatures.size(), 8u);
    for (std::size_t i = 0; i < temperatures.size(); ++i) {
        EXPECT_FLOAT_EQ(temperatures[i], (i % 4) == 3 ? 0.1f : 0.f) << i;   // only the fallback retry heats
    }

    // the conservative title is the first sentence, the body is what is left of it
    Digests digests({ .diaryDir = f.diaryDir });
    const auto all = digests.list();
    ASSERT_EQ(all.size(), 2u);
    for (const auto& digest : all) {
        EXPECT_EQ(digest.title, "Куни весь день чинила прожектор в клубе");
        EXPECT_EQ(digest.text, "Потом спорила с Белкой из-за орехов, а Лиса принесла чай.");
    }

    const auto done = eventsOf(journalEvents(guard), "pyramid.digest");
    ASSERT_EQ(done.size(), 2u);
    for (const auto& digest : done) {
        EXPECT_EQ(digest["outcome"].asString(), "built");
        EXPECT_EQ(digest["title_fallback"].asLongInt(), 1);
        EXPECT_EQ(digest["attempts"].asLongInt(), 4);
    }
}

// When the heated retry parses, the digest goes the ordinary way — no conservative title.
TEST(PyramidIncrementalTest, HeadingFallbackRetryThatParsesIsKeptNormally) {
    Fixture f("pyramid_incremental_prose_retry_diary");
    f.saveEntries();

    int chatCalls = 0;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(++chatCalls % 4 == 0 ? incrementalDigestAnswerFor(messages)
                                                              : proseAnswer());
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 3.0, 4.0 });
    }));

    const auto result = f.runIncremental({});
    EXPECT_EQ(result.built, 2);
    EXPECT_EQ(result.failed, 0);
    EXPECT_EQ(chatCalls, 8);

    Digests digests({ .diaryDir = f.diaryDir });
    for (const auto& digest : digests.list()) {
        EXPECT_EQ(digest.title, "Тестовая тема");
    }
}

// A stub — an answer shorter than the substantive bar — stays a content failure and gets no extra request; an
// answer that has a heading never reaches the fallback either (its problem is the missing second bullet).
TEST(PyramidIncrementalTest, StubsAndHeadedAnswersStayContentFailures) {
    Fixture f("pyramid_incremental_stubs_diary");
    f.saveEntries();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(6)   // two clusters, three temperature-0 attempts each: nothing more
        .WillRepeatedly(Invoke([](auto, auto) {
            return makeStreamingResponse(AString("просто текст без заголовка и без пунктов"));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));
    EXPECT_EQ(f.runIncremental({}).failed, 2);
    EXPECT_EQ(f.noteCount(), 0);

    {
        Fixture g("pyramid_incremental_one_bullet_diary");
        g.saveEntries();
        EXPECT_CALL(*g.openAI, chatStreaming(testing::_, testing::_))
            .Times(6)   // a headed answer with a single bullet: the fallback does not fire for it
            .WillRepeatedly(Invoke([](auto, auto) {
                return makeStreamingResponse(AString("# Тема\n- источник один-единственный"));
            }));
        EXPECT_CALL(*g.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
            return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
        }));
        const auto result = g.runIncremental({});
        EXPECT_EQ(result.failed, 2);
        EXPECT_EQ(result.failedFormat, 2);
        EXPECT_EQ(g.noteCount(), 0);
    }
}

// --limit stops the run after the given number of digests; --dry-run calls no model and writes nothing, but
// reports the uncovered entries and the per-level due counts.
TEST(PyramidIncrementalTest, LimitAndDryRun) {
    {
        Fixture f("pyramid_incremental_limit_diary");
        f.saveEntries();
        EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
            .Times(1)
            .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
                return makeStreamingResponse(incrementalDigestAnswerFor(messages));
            }));
        EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
            return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
        }));
        auto options = pyramid::BuildOptions {};
        options.limit = 1;
        const auto result = f.runIncremental(std::move(options));
        EXPECT_EQ(result.built, 1);
        EXPECT_TRUE(result.limitReached);
        EXPECT_EQ(f.noteCount(), 1);
    }
    {
        Fixture f("pyramid_incremental_dry_diary");
        f.saveEntries();
        EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_)).Times(0);
        EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).Times(0);

        auto options = pyramid::BuildOptions {};
        options.dryRun = true;
        const auto result = f.runIncremental(std::move(options));
        EXPECT_EQ(result.built, 0);
        EXPECT_EQ(result.entriesUsed, 10);
        EXPECT_EQ(result.estimatedClusters, 2);
        // no digests exist yet: no level has uncovered digests to report, and the entries are all due
        EXPECT_TRUE(result.dueByLevel.empty());
        EXPECT_FALSE((f.diaryDir / "digests").isDirectoryExists());
    }
}

// The nightly build journals the plan, the digests, the level and the done line through the session it was
// given, and the counts match the result.
TEST(PyramidIncrementalTest, JournalsPlanDigestsAndDone) {
    MaintenanceJournalGuard guard("maintenance_log/pyramid_incremental.jsonl");
    Fixture f("pyramid_incremental_journals_diary");
    f.saveEntries();

    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .Times(2)
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(incrementalDigestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 3.0, 4.0 });
    }));

    const auto session = maintenance_log::begin("sleep");
    auto options = pyramid::BuildOptions {};
    options.session = session;
    const auto result = f.runIncremental(std::move(options));
    ASSERT_EQ(result.built, 2);
    maintenance_log::end(session, { .outcome = "done", .seconds = 0.2 });

    const auto events = journalEvents(guard);
    ASSERT_EQ(events.size(),
              2u /* digest */ + 1u /* level_done */ + 1u /* plan */ + 1u /* done */ + 1u /* session.end */);
    const auto plan = events.first();
    EXPECT_EQ(plan["event"].asString(), "pyramid.plan");
    EXPECT_EQ(plan["entries_used"].asLongInt(), 10);
    EXPECT_EQ(plan["entries_skipped"].asLongInt(), 0);
    EXPECT_EQ(plan["clusters"].asLongInt(), 2);
    EXPECT_EQ(plan["trigger"].asString(), "sleep");
    EXPECT_EQ(plan["session"].asString(), session.id);

    for (const auto& digest : eventsOf(events, "pyramid.digest")) {
        EXPECT_EQ(digest["outcome"].asString(), "built");
        EXPECT_EQ(digest["attempts"].asLongInt(), 1);
        EXPECT_TRUE(digest["seconds"].isNumber());
    }
    const auto levelDone = eventsOf(events, "pyramid.level_done");
    ASSERT_EQ(levelDone.size(), 1u);
    EXPECT_EQ(levelDone.first()["level"].asLongInt(), 1);
    EXPECT_EQ(levelDone.first()["built"].asLongInt(), 2);
    EXPECT_EQ(levelDone.first()["failed"].asLongInt(), 0);
    EXPECT_EQ(levelDone.first()["kept"].asLongInt(), 0);
    EXPECT_EQ(levelDone.first()["digests"].asLongInt(), 2);

    const auto done = eventsOf(events, "pyramid.done");
    ASSERT_EQ(done.size(), 1u);
    EXPECT_EQ(done.first()["built"].asLongInt(), 2);
    EXPECT_EQ(done.first()["failed"].asLongInt(), 0);
    EXPECT_EQ(done.first()["kept"].asLongInt(), 0);
    EXPECT_EQ(done.first()["levels"].asLongInt(), 1);
    EXPECT_EQ(done.first()["stopped_by"].asString(), "complete");
    EXPECT_TRUE(done.first()["seconds"].isNumber());
}

// A run without an LLM client is refused before anything happens — the full build and the nightly build alike:
// the CLI regression of 11 Dec 2026 passed pyramid-build no client, the first digest died on a null reference,
// and dry runs never reached it.
TEST(PyramidBuildTest, NoLlmClientThrows) {
    Fixture f("pyramid_no_client_diary");
    f.saveEntries();

    auto options = pyramid::BuildOptions {};   // no openAI: the regression
    EXPECT_THROW(util::await_synchronously(pyramid::build(std::move(options), f.diary)), AException);
    EXPECT_EQ(f.noteCount(), 0);

    auto incremental = pyramid::BuildOptions {};
    EXPECT_THROW(util::await_synchronously(pyramid::buildIncremental(std::move(incremental), f.diary)), AException);
    EXPECT_EQ(f.noteCount(), 0);
}

TEST(PyramidIncrementalTest, CommonParticipantDoesNotOutrankSharedTopics) {
    const pyramid_cluster::VectorMatrix matrix {
        .dimension = 2,
        .cells = { 1.f, 0.f, 1.f, 0.f, 1.f, 0.f, 1.f, 0.f, 1.f, 0.f, 1.f, 0.f },
    };
    const AVector<AStringView> texts {
        "[[Host]] [[optics]]", "[[Host]] [[garden]]", "[[Host]] [[optics]]",
        "[[Host]] [[garden]]", "[[Host]] [[optics]]", "[[Host]] [[garden]]",
    };
    const auto groups = pyramid::coherentClusters(matrix, [](auto) { return std::size_t { 0 }; }, 3, texts);
    ASSERT_EQ(groups.size(), 2);
    EXPECT_THAT(groups[0], testing::ElementsAre(0, 2, 4));
    EXPECT_THAT(groups[1], testing::ElementsAre(1, 3, 5));
}
