//
// Tests for the digest pyramid builder (kuni pyramid-build): the written notes parse back through the reader,
// the sidecars carry the mock's vectors, the link guard retries at temperature 0.1 and repairs mechanically, and
// the dry run, the resume, the budget, a failing digest, the endpoint override and the abort after consecutive
// failures behave. Offline: mocks only.
//

#include <Digests.h>
#include <Diary.h>
#include <EmbeddingStore.h>
#include <PyramidBuild.h>
#include <config.h>

#include "OpenAIMock.h"
#include "common.h"
#include "util/await_synchronously.h"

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
            diary.save(Diary::EntryEx {
              .id = id,
              .freeformBody =
                lisa ? "Лиса гуляла по парку номер {}"_format(i) : "Белка собирала орехи номер {}"_format(i),
            });
            if (i != withoutSidecar) {
                store.store(id, lisa ? std::valarray<double> { 1.0, 0.01 * (i + 1) }
                                     : std::valarray<double> { 0.01 * (i - 4), 1.0 });
            }
        }
    }

    void savePages() {
        diary.pages().save(Pages::Page { .title = "Лиса",
                                         .id = 123456789,
                                         .aliases = AStringVector { "Пётр Смирнов", "FoxRunner" },
                                         .note = "Соседка сверху, любит кошек." });
        diary.pages().save(Pages::Page { .title = "Белка Хитрюга", .note = "Воровала корм с балкона." });
    }

    pyramid::BuildResult run(pyramid::BuildOptions options) {
        options.diaryDir = diaryDir;
        options.openAI = openAI;
        return util::await_synchronously(pyramid::build(std::move(options), diary));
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

    // a new entry arrives (with its sidecar, as the app would have written it)
    EmbeddingStore store(f.diaryDir / ".kuni" / "embeddings");
    f.diary.save(Diary::EntryEx { .id = "1776311400", .freeformBody = "Лиса съела ещё один орешек" });
    store.store("1776311400", std::valarray<double> { 1.0, 0.02 });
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
TEST(PyramidBuildTest, AbortAfterConsecutiveFailures) {
    Fixture f("pyramid_abort_diary");
    f.saveEntries();

    bool endpointBroken = true;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            return makeStreamingResponse(endpointBroken ? AString("просто текст без заголовка и без пунктов")
                                                        : digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    auto options = pyramid::BuildOptions {};
    options.abortAfter = 1;
    const auto first = f.run(options);
    EXPECT_EQ(first.built, 0);
    EXPECT_EQ(first.failed, 1);   // digest 0001, after its three temperature-0 attempts
    EXPECT_EQ(first.abortedAfterFailures, 1);
    EXPECT_FALSE(first.budgetStopped);
    EXPECT_FALSE(first.limitReached);
    EXPECT_EQ(f.noteCount(), 0);

    // the later run: the endpoint is back, the pyramid is built as usual
    endpointBroken = false;
    const auto second = f.run(options);
    EXPECT_EQ(second.built, 2);
    EXPECT_EQ(second.failed, 0);
    EXPECT_EQ(second.abortedAfterFailures, 0);
    EXPECT_EQ(f.noteCount(), 2);
}

// "In a row" means no success among the last n completed outcomes: a success resets the count, so an isolated
// failure does not abort a run with --abort-after 2.
TEST(PyramidBuildTest, SuccessResetsTheConsecutiveFailureCount) {
    Fixture f("pyramid_reset_diary");
    f.saveEntries();

    int chatCalls = 0;
    EXPECT_CALL(*f.openAI, chatStreaming(testing::_, testing::_))
        .WillRepeatedly(Invoke([&](auto, IOpenAIChat::Session messages) {
            ++chatCalls;
            // digest 0001 burns its three attempts, digest 0002 is built
            return makeStreamingResponse(chatCalls <= 3 ? AString("просто текст без заголовка и без пунктов")
                                                        : digestAnswerFor(messages));
        }));
    EXPECT_CALL(*f.openAI, embedding(testing::_, testing::_)).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0 });
    }));

    auto options = pyramid::BuildOptions {};
    options.abortAfter = 2;
    const auto result = f.run(std::move(options));
    EXPECT_EQ(result.built, 1);
    EXPECT_EQ(result.failed, 1);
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
    // the first digest burned its three temperature-0 attempts and failed
    EXPECT_EQ(digests[0]["outcome"].asString(), "failed");
    EXPECT_EQ(digests[0]["attempts"].asLongInt(), 3);
    EXPECT_EQ(digests[0]["id"].asString(), "digest-L1-0001");
    EXPECT_EQ(digests[1]["outcome"].asString(), "built");

    const auto done = eventsOf(events, "pyramid.done");
    ASSERT_EQ(done.size(), 1u);
    EXPECT_EQ(done.first()["built"].asLongInt(), 1);
    EXPECT_EQ(done.first()["failed"].asLongInt(), 1);
    EXPECT_EQ(done.first()["stopped_by"].asString(), "complete");
}

// A run without an LLM client is refused before anything happens: the CLI regression of 11 Dec 2026 passed
// pyramid-build no client, the first digest died on a null reference, and dry runs never reached it.
TEST(PyramidBuildTest, NoLlmClientThrows) {
    Fixture f("pyramid_no_client_diary");
    f.saveEntries();

    auto options = pyramid::BuildOptions {};   // no openAI: the regression
    EXPECT_THROW(util::await_synchronously(pyramid::build(std::move(options), f.diary)), AException);
    EXPECT_EQ(f.noteCount(), 0);
}
