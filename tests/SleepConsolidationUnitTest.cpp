//
// Tests for the sleep tool's night (SleepConsolidation): the sleep is never shortened and the message carries the
// planned minutes when the consolidator is faster; a consolidator that is still working when the drawn minutes
// are over extends the sleep, and that is journaled; a throwing consolidator ends as failed and Kuni still wakes
// up. Offline: a fake sleeper, manual futures, no Telegram.
//

#include <SleepConsolidation.h>

#include <Diary.h>
#include <EmbeddingStore.h>
#include <config.h>
#include <prompts.h>

#include "OpenAIMock.h"
#include "common.h"
#include "tools/diary_read.h"
#include "util/await_synchronously.h"
#include "util/context_dedup.h"

#include <AUI/Thread/AEventLoop.h>
#include <AUI/Thread/AThread.h>

#include <gtest/gtest.h>

#include <utility>

using namespace std::chrono_literals;

namespace {

/**
 * @brief Runs the event loop until `until` is satisfied. The check comes first: `AEventLoop::iteration` blocks
 *       when no event is pending, and a resolver resume is delivered through the message queue, so a settled
 *       night must not be pumped at all.
 */
void pumpUntil(AEventLoop& loop, const std::function<bool()>& until, int maxIterations = 1000) {
    for (int i = 0; i < maxIterations && !until(); ++i) {
        loop.iteration();
        AThread::processMessages();
    }
}

/**
 * @brief A future the test completes by hand: the resolver is grabbed at creation (AFuture::create runs its body
 *       on the calling thread) and fired when the test says so.
 */
struct ManualSleeperGate {
    // nullptr: AFuture has no default constructor; the real future is assigned in the constructor body, after
    // mResolver is constructed (a default member initializer would run before it)
    AFuture<void> future = nullptr;
    AOptional<AFuture<void>::Resolver> mResolver;

    // the resolver is grabbed in the constructor body: a default member initializer would run before mResolver
    // is constructed
    ManualSleeperGate() {
        future = AFuture<void>::create([this](AFuture<void>::Resolver resolver) { mResolver = std::move(resolver); });
    }

    void complete() { mResolver->supplyValue(); }
};

/**
 * @brief The same for the consolidator's outcome.
 */
struct ManualOutcomeGate {
    AFuture<sleep_consolidation::Outcome> future = nullptr;
    AOptional<AFuture<sleep_consolidation::Outcome>::Resolver> mResolver;

    ManualOutcomeGate() {
        future = AFuture<sleep_consolidation::Outcome>::create([this](AFuture<sleep_consolidation::Outcome>::Resolver
                                                                        resolver) {
            mResolver = std::move(resolver);
        });
    }

    void complete(sleep_consolidation::Outcome value) { mResolver->supplyValue(std::move(value)); }
};

/**
 * @brief The parsed journal lines of the night, `session.begin` skipped.
 */
AVector<AJson> journalOf(const MaintenanceJournalGuard& guard) {
    AVector<AJson> lines;
    for (const auto& line : readMaintenanceJournal(guard.file)) {
        if (line["event"].asString() == "session.begin") {
            continue;
        }
        lines << line;
    }
    return lines;
}

const AJson* findEvent(const AVector<AJson>& lines, AStringView name) {
    for (const auto& line : lines) {
        if (line["event"].asString() == name) {
            return &line;
        }
    }
    return nullptr;
}

/**
 * @brief One night: the fake sleeper completes on the test's command, the consolidator runs next to it and gets
 *       the night's journal session.
 */
struct Night {
    explicit Night(AStringView journalName) : guard(journalName) {}

    MaintenanceJournalGuard guard;
    AEventLoop loop;
    IEventLoop::Handle loopHandle { &loop };
    ManualSleeperGate sleeper;                 // fired when the drawn minutes are over
    ManualOutcomeGate consolidation;
    bool consolidatorReady = true;             // the consolidator's future is pre-completed
    bool sleeperCalled = false;
    std::chrono::minutes gotDuration { 0 };
    AString consolidatorSessionId;

    AFuture<AString> start(sleep_consolidation::Outcome ready = { .journalOutcome = "done" }) {
        return sleep_consolidation::sleep(
          sleep_consolidation::SleepParams {
            .duration = 120min,
            .sleeper = [this](std::chrono::minutes time) -> AFuture<> {
                gotDuration = time;
                sleeperCalled = true;
                return sleeper.future;
            },
          },
          [this, ready](const maintenance_log::Session& session) -> AFuture<sleep_consolidation::Outcome> {
              // the session of the night reaches the consolidator: its pyramid events land in the same session
              consolidatorSessionId = session.id;
              if (consolidatorReady) {
                  return AFuture<sleep_consolidation::Outcome>::fromValue(ready);
              }
              return consolidation.future;
          });
    }

    /**
     * @brief The drawn minutes pass; the resolver resumes the awaiting coroutine on the calling thread.
     */
    void sleeperDone() { sleeper.complete(); }
};

}   // namespace

// A consolidator that finishes at once: the handler still waits the full planned time (the sleeper is awaited
// first), the message carries the planned minutes, and the journal has no sleep.extended.
TEST(SleepConsolidationTest, FastConsolidatorSleepsFullPlannedTime) {
    Night night("maintenance_log/sleep_fast.jsonl");
    auto handler = night.start();

    // the consolidator started next to the sleep and got the night's session; the handler waits on the sleeper
    ASSERT_TRUE(night.sleeperCalled);
    EXPECT_EQ(night.gotDuration, 120min);
    EXPECT_FALSE(night.consolidatorSessionId.empty());
    EXPECT_FALSE(handler.hasResult());

    night.sleeperDone();
    pumpUntil(night.loop, [&] { return handler.hasResult(); });
    const auto message = *handler;

    EXPECT_TRUE(message.startsWith("You slept for 2 hours and 0 minutes.\nNo dream notes were recorded.")) << message;
    EXPECT_TRUE(message.contains("Current time:")) << message;

    const auto events = journalOf(night.guard);
    ASSERT_EQ(events.size(), 3u);   // sleep.begin + sleep.end + session.end, no sleep.extended
    EXPECT_EQ(events[0]["event"].asString(), "sleep.begin");
    EXPECT_EQ(events[0]["sleep_minutes"].asLongInt(), 120);
    EXPECT_EQ(events[1]["event"].asString(), "sleep.end");
    EXPECT_EQ(events[1]["sleep_minutes"].asLongInt(), 120);
    EXPECT_EQ(events[1]["slept_minutes"].asLongInt(), 120);
    EXPECT_EQ(events[1]["extended_minutes"].asLongInt(), 0);
    EXPECT_EQ(events[2]["event"].asString(), "session.end");
    EXPECT_EQ(events[2]["outcome"].asString(), "done");
}

TEST(SleepConsolidationTest, WakeIndexCapsAndDeduplicatesFileReferences) {
    Night night("maintenance_log/sleep_index_budget.jsonl");
    sleep_consolidation::MemoryIndex memory {
        .createdPages = { "One page" },
        .rebuiltPages = { "One page", "Another page" },
    };
    for (int level = 1; level <= 4; ++level) {
        for (int n = 1; n <= 3; ++n) {
            memory.writtenDigests[level] << "digest-L{}-{:04}"_format(level, n);
        }
    }

    auto handler = night.start({ .journalOutcome = "done", .memory = std::move(memory) });
    night.sleeperDone();
    pumpUntil(night.loop, [&] { return handler.hasResult(); });
    const auto wake = *handler;
    const auto lines = wake.split('\n');

    EXPECT_TRUE(wake.startsWith("You slept for 2 hours and 0 minutes.\nYou had these dreams:\n- ")) << wake;
    EXPECT_EQ(std::ranges::count_if(lines, [](AStringView line) { return line.startsWith("- "); }), 8);
    EXPECT_EQ(std::ranges::count_if(lines, [](AStringView line) { return line.contains("\"pages/One page\""); }), 1);
    EXPECT_TRUE(wake.contains("Digest levels: L1=3, L2=3, L3=3, L4=3."));
    EXPECT_TRUE(wake.contains("\"digests/digest-L4-0001\""));
    EXPECT_TRUE(wake.contains("\"digests/digest-L1-0001\""));
    EXPECT_TRUE(wake.endsWith(context_dedup::DIARY_VIEWS_REFRESHED));
}

// A consolidator that is released only after the sleeper returned: the handler returns after the release, the
// sleep is extended, and sleep.extended / sleep.end are journaled with the extended minutes.
TEST(SleepConsolidationTest, StillRunningConsolidatorExtendsTheSleep) {
    Night night("maintenance_log/sleep_extended.jsonl");
    night.consolidatorReady = false;   // the consolidation does not finish inside the drawn minutes
    auto handler = night.start();

    night.sleeperDone();
    // the resume is delivered through the message queue: let the handler reach the extension decision (the
    // sleep.extended line) before the consolidator is released, or the decision would see the release already done
    pumpUntil(night.loop,
              [&] { return findEvent(journalOf(night.guard), "sleep.extended") != nullptr; });
    // the consolidation is still running: the handler does not wake with the drawn minutes
    EXPECT_FALSE(handler.hasResult());

    night.consolidation.complete(sleep_consolidation::Outcome { .journalOutcome = "done" });
    pumpUntil(night.loop, [&] { return handler.hasResult(); });
    const auto message = *handler;

    const auto events = journalOf(night.guard);
    ASSERT_EQ(events.size(), 4u);   // sleep.begin + sleep.extended + sleep.end + session.end
    EXPECT_EQ(events[1]["event"].asString(), "sleep.extended");
    EXPECT_EQ(events[1]["waited_minutes"].asLongInt(), 120);
    EXPECT_EQ(events[2]["event"].asString(), "sleep.end");
    EXPECT_EQ(events[2]["sleep_minutes"].asLongInt(), 120);
    EXPECT_EQ(events[2]["extended_minutes"].asLongInt() + 120, events[2]["slept_minutes"].asLongInt());
    const auto sleptMinutes = events[2]["slept_minutes"].asLongInt();
    const auto remainder = sleptMinutes % 60;
    EXPECT_TRUE(message.startsWith("You slept for {} hours and {} minute{}."_format(
        sleptMinutes / 60, remainder, remainder == 1 ? "" : "s"))) << message;
    EXPECT_EQ(events[3]["outcome"].asString(), "done");
}

// A consolidator that throws: the outcome is failed, and the message is still returned — Kuni wakes up.
TEST(SleepConsolidationTest, ThrowingConsolidatorFailsAndKuniStillWakes) {
    Night night("maintenance_log/sleep_throw.jsonl");
    auto handler = sleep_consolidation::sleep(
      sleep_consolidation::SleepParams {
        .duration = 200min,
        .sleeper = [&](auto) { return night.sleeper.future; },
      },
      [&](const maintenance_log::Session&) -> AFuture<sleep_consolidation::Outcome> {
          throw AException("the model endpoint is gone");
      });

    EXPECT_FALSE(night.sleeper.future.hasResult());
    night.sleeperDone();
    pumpUntil(night.loop, [&] { return handler.hasResult(); });

    const auto message = *handler;
    EXPECT_TRUE(message.startsWith("You slept for 3 hours and 20 minutes.")) << message;

    const auto events = journalOf(night.guard);
    const auto* sessionEnd = findEvent(events, "session.end");
    ASSERT_NE(sessionEnd, nullptr);
    EXPECT_EQ((*sessionEnd)["outcome"].asString(), "failed");
    EXPECT_TRUE((*sessionEnd)["error"].asString().contains("model endpoint is gone"));
    // sleep.end was journaled all the same
    EXPECT_NE(findEvent(events, "sleep.end"), nullptr);
}

// The consolidator's own outcome lands in the session: aborted, from the abort guard of the pyramid build.
TEST(SleepConsolidationTest, ConsolidatorOutcomeIsJournaled) {
    Night night("maintenance_log/sleep_aborted.jsonl");
    auto handler = night.start(sleep_consolidation::Outcome { .journalOutcome = "aborted" });

    night.sleeperDone();
    pumpUntil(night.loop, [&] { return handler.hasResult(); });

    const auto message = *handler;
    EXPECT_TRUE(message.startsWith("You slept for 2 hours and 0 minutes.")) << message;
    const auto events = journalOf(night.guard);
    ASSERT_EQ(events.size(), 3u);   // sleep.begin + sleep.end + session.end
    EXPECT_EQ(events[0]["event"].asString(), "sleep.begin");
    EXPECT_EQ(events[0]["sleep_minutes"].asLongInt(), 120);
    EXPECT_EQ(events[1]["event"].asString(), "sleep.end");
    const auto* sessionEnd = findEvent(events, "session.end");
    ASSERT_NE(sessionEnd, nullptr);
    EXPECT_EQ((*sessionEnd)["outcome"].asString(), "aborted");
}

// ---------------------------------------------------------------- the night's work (consolidateDiary)

namespace {

/**
 * @brief 2033: every entry id the tests save is newer than any page file the test machine writes right now, so
 *       the "new for the page" comparison never depends on the wall clock of the runner (the same pin as in
 *       PageLifecycleUnitTest).
 */
constexpr std::int64_t NIGHT_BASE = 2'000'000'000;

bool isExtractionPrompt(const IOpenAIChat::Params& params) { return params.systemPrompt.contains("Выпиши из записи"); }

_<IOpenAIChat::StreamingResponse> makeStreamingResponse(AString content) {
    auto result = _new<IOpenAIChat::StreamingResponse>();
    IOpenAIChat::Message message;
    message.role = IOpenAIChat::Message::Role::ASSISTANT;
    message.content = std::move(content);
    IOpenAIChat::Response response;
    response.choices = { IOpenAIChat::Response::Choice {
      .index = 0, .message = std::move(message), .finish_reason = "stop" } };
    result->response.raw = std::move(response);
    result->completed = AFuture<>::fromValue();
    return result;
}

/**
 * @brief The ids the pyramid builder put into the user message: one per "### источник <id>" header.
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
 * @brief The clean digest answer the mock gives, naming [[Лиса]] so the night's refresh has a digest set that
 *       changed: the parser keeps a note only with at least two bullets, a lone source gets an extra one.
 */
AString nightDigestAnswerFor(const IOpenAIChat::Session& messages) {
    AString answer = "# Тестовая тема\n";
    for (const auto& id : idsFromPrompt(messages)) {
        answer += "- [[Лиса]] источник {} помнится хорошо\n"_format(id);
    }
    if (idsFromPrompt(messages).size() < 2) {
        answer += "- источник {} помнится подробно\n"_format(idsFromPrompt(messages).empty()
                                                               ? AString("неизвестно")
                                                               : idsFromPrompt(messages).first());
    }
    return answer;
}

APath makeNightDiaryDir(AStringView name) {
    auto dir = APath("test_data") / AString(name);
    if (dir.isDirectoryExists()) {
        dir.removeDirContentsRecursive();
    } else {
        dir.makeDirs();
    }
    return dir;
}

/**
 * @brief One night's diary fixture: a scratch diary, a chat mock the test answers per request (an unset one
 *       fails the request the way a gone endpoint does) and an embedding mock.
 */
struct NightDiary {
    APath diaryDir;
    _<OpenAIMock> openAI = _new<OpenAIMock>();
    Diary diary;
    std::function<AString(const IOpenAIChat::Params&, const IOpenAIChat::Session&)> onChat;

    explicit NightDiary(AStringView name)
      : diaryDir(makeNightDiaryDir(name)), diary(Diary::Init { .diaryDir = diaryDir, .openAI = openAI }) {
        ON_CALL(*openAI, chatStreaming)
            .WillByDefault([&](IOpenAIChat::Params params,
                               IOpenAIChat::Session messages) -> _<IOpenAIChat::StreamingResponse> {
                if (!onChat) {
                    throw AException("no handler: unexpected chat request");
                }
                return makeStreamingResponse(onChat(params, messages));
            });
        ON_CALL(*openAI, embedding).WillByDefault([](auto&&...) {
            return AFuture<std::valarray<double>>(std::valarray<double>(0.0, 3));
        });
    }

    /**
     * @brief `count` entries about Лиса and Белка with embedding sidecars. The pyramid clusters by spherical
     *       k-means with k = ceil(count / 6), so ten entries make two digest requests and eighteen make three -
     *       enough to run into its abort guard of three failures in a row.
     */
    void saveEntries(std::size_t count = 10) {
        EmbeddingStore store(diaryDir / ".kuni" / "embeddings");
        for (std::size_t i = 0; i < count; ++i) {
            const auto id = "{}"_format(NIGHT_BASE + std::int64_t(i) * 100);
            const bool lisa = i < count / 2;
            const auto body =
              lisa ? "Лиса гуляла по парку номер {}"_format(i) : "Белка собирала орехи номер {}"_format(i);
            diary.save(Diary::EntryEx { .id = id, .freeformBody = body });
            // the sidecar vector decides the pyramid's clustering: the two directions group Лиса and Белка
            // apart, the noise keeps the vectors from being parallel
            std::valarray<double> vector(0.01 * double(i + 1), 4);
            vector[i % 2] = 1.0;
            store.store(id, std::move(vector), EmbeddingStore::fingerprint(Diary::embeddingInput(body)));
        }
        // Diary::save only writes the file: the cached listing must be invalidated, or the pass would not see
        // the entries (in production the dump path reloads).
        diary.reload();
    }

    AFuture<sleep_consolidation::Outcome> run() {
        return sleep_consolidation::consolidateDiary(
          diary, openAI, maintenance_log::Session { .id = "night-test", .trigger = "test" });
    }
};

}   // namespace

// The night's work runs the three stages in order and journals them: the pass extracts the pages (the digests
// written the same night link the pages created that night), the pyramid digests over it, the refresh rebuilds
// the harness-owned page whose digest set changed.
TEST(SleepConsolidationTest, ConsolidateDiaryRunsTheThreeStagesInOrder) {
    NightDiary f("sleep_night_diary");
    f.saveEntries();
    int modelCalls = 0;
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session& messages) -> AString {
        ++modelCalls;
        if (isExtractionPrompt(params)) {
            return messages.last().content.contains("Лиса") ? R"([{"name": "Лиса"}])" : R"([{"name": "Белка"}])";
        }
        if (params.systemPrompt == prompts().pageEvidence) {
            return R"({"picks":[1]})";
        }
        return nightDigestAnswerFor(messages);
    };
    MaintenanceJournalGuard guard("maintenance_log/sleep_night.jsonl");

    AString proactiveIndex;
    const auto wake = util::await_synchronously(sleep_consolidation::sleep(
        { .duration = 0min,
          .sleeper = [](auto) { return AFuture<>::fromValue(); },
          .onWake = [&](AStringView index) { proactiveIndex = index; } },
        [&](const maintenance_log::Session& session) {
            return sleep_consolidation::consolidateDiary(f.diary, f.openAI, session);
        }));

    EXPECT_TRUE(wake.contains("(consolidation: done)"));
    EXPECT_TRUE(wake.contains("Pages created: 2."));
    EXPECT_TRUE(wake.contains("Digests written: 2. Digest levels: L1=2."));
    EXPECT_TRUE(wake.contains("\"pages/Лиса\""));
    EXPECT_TRUE(wake.endsWith(context_dedup::DIARY_VIEWS_REFRESHED));
    ASSERT_FALSE(proactiveIndex.empty());
    EXPECT_TRUE(proactiveIndex.startsWith("You slept for 0 hours and 0 minutes.\nYou had these dreams:\n- "));
    EXPECT_TRUE(wake.startsWith(proactiveIndex));
    EXPECT_EQ(modelCalls, 14);   // Ten entity extractions, two digests and two page evidence requests.

    // stage one: the pass built both pages
    ASSERT_EQ(f.diary.pages().list().size(), 2);
    // stage two: the pyramid wrote digest notes overnight
    const auto digestsDir = f.diaryDir / "digests";
    ASSERT_TRUE(digestsDir.isDirectoryExists());
    EXPECT_GT(digestsDir.listDir().size(), std::size_t { 0 });
    const auto digestList = f.diary.digests().list();
    ASSERT_FALSE(digestList.empty());
    const auto path = "digests/" + digestList.first().fileName;
    EXPECT_TRUE(wake.contains(AJson::toString(AJson(path))));
    OpenAITools tools {};
    auto read = tools::diaryRead(f.diary);
    const auto opened = util::await_synchronously(read.handler({
        .tools = tools,
        .args = AJson::Object { { "note", path } },
        .temporaryContext = emptySession(),
        .allToolCalls = noToolCalls(),
    }));
    EXPECT_TRUE(opened.contains(digestList.first().title));
    EXPECT_EQ(modelCalls, 14);   // Neither the index nor diary_read needs inference.

    // the journal: pass, then pyramid, then the refresh of the page the digests now name
    const auto events = journalOf(guard);
    const auto indexOf = [&](AStringView name) -> AOptional<std::size_t> {
        for (std::size_t i = 0; i < events.size(); ++i) {
            if (events[i]["event"].asString() == name) {
                return i;
            }
        }
        return std::nullopt;
    };
    const auto passIdx = indexOf("pages.pass");
    const auto pyramidIdx = indexOf("pyramid.done");
    ASSERT_TRUE(passIdx.hasValue());
    ASSERT_TRUE(pyramidIdx.hasValue());
    EXPECT_LT(*passIdx, *pyramidIdx);

    bool lisaRebuilt = false;
    for (const auto& line : events) {
        if (line["event"].asString() == "page.rebuilt" && line["title"].asString() == "Лиса") {
            lisaRebuilt = true;
        }
    }
    EXPECT_TRUE(lisaRebuilt) << "the refresh never rebuilt the page the night's digest named";
}

// A failing stage does not prevent the next one: the endpoint is gone, so the pass stops on its five-in-a-row
// guard and the pyramid on its three-in-a-row abort - journaled all the same, the outcome is `aborted` (the
// night did not crash) and Kuni wakes up.
TEST(SleepConsolidationTest, FailingPassDoesNotPreventThePyramid) {
    NightDiary f("sleep_night_dead_endpoint_diary");
    // k = ceil(19 / 6) = 4 clusters: the third failed request in a row trips the abort guard while the fourth
    // cluster still waits, so the night ends aborted rather than complete
    f.saveEntries(19);
    // onChat unset: every chat request fails the way a gone endpoint does
    MaintenanceJournalGuard guard("maintenance_log/sleep_night_failed.jsonl");

    auto outcome = util::await_synchronously(f.run());

    EXPECT_EQ(outcome.journalOutcome, "aborted");
    EXPECT_TRUE(outcome.error.empty());

    const auto events = journalOf(guard);
    const auto indexOf = [&](AStringView name) -> AOptional<std::size_t> {
        for (std::size_t i = 0; i < events.size(); ++i) {
            if (events[i]["event"].asString() == name) {
                return i;
            }
        }
        return std::nullopt;
    };
    // the pass failed and was journaled, the pyramid ran anyway - after it, not instead of it
    const auto errorIdx = indexOf("maintenance.error");
    const auto passIdx = indexOf("pages.pass");
    const auto pyramidIdx = indexOf("pyramid.done");
    ASSERT_TRUE(errorIdx.hasValue());
    ASSERT_TRUE(passIdx.hasValue());
    ASSERT_TRUE(pyramidIdx.hasValue());
    EXPECT_EQ(events[*errorIdx]["stage"].asString(), "pages.pass");
    EXPECT_LT(*passIdx, *pyramidIdx);
}

TEST(SleepConsolidationTest, FailedPageOrganizerLeavesTheNightPending) {
    NightDiary f("sleep_night_organizer_failure");
    f.diary.pages().save({ .title = "Large", .note = AString(std::string(4'900, 'a')) });
    auto& organizerEnabled = const_cast<Config&>(config()).diaryPageOrganizer;
    const auto previous = std::exchange(organizerEnabled, true);
    AUI_DEFER { organizerEnabled = previous; };
    MaintenanceJournalGuard guard("maintenance_log/sleep_organizer_failed.jsonl");

    const auto wake = util::await_synchronously(sleep_consolidation::sleep(
        { .duration = 0min, .sleeper = [](auto) { return AFuture<>::fromValue(); } },
        [&](const maintenance_log::Session& session) {
            return sleep_consolidation::consolidateDiary(f.diary, f.openAI, session);
        }));

    EXPECT_TRUE(wake.contains("(consolidation: pending)"));
    EXPECT_TRUE(wake.contains("Page editor left work pending (model-error)."));
    const auto events = journalOf(guard);
    const auto* ending = findEvent(events, "session.end");
    ASSERT_TRUE(ending);
    EXPECT_EQ((*ending)["outcome"].asString(), "pending");
    EXPECT_EQ((*ending)["organizer_stopped_by"].asString(), "model-error");
    EXPECT_FALSE((*ending)["organizer_completed"].asBool());
}
