//
// SleepConsolidation: the sleep tool's night — the drawn sleep and, next to it, the maintenance work. The sleep is
// never shortened; a consolidator that is still working when the drawn minutes are over extends it, and that is
// journaled. See SleepConsolidation.h.
//

#include "SleepConsolidation.h"

#include "Diary.h"
#include "DiaryOrganizer.h"
#include "IOpenAIChat.h"
#include "PageLifecycle.h"
#include "PyramidBuild.h"
#include "config.h"
#include "util/context_dedup.h"

#include <AUI/Common/ASet.h>
#include <AUI/Json/AJson.h>
#include <AUI/Logging/ALogger.h>
#include <AUI/Thread/AThread.h>

static constexpr auto LOG_TAG = "Sleep";

namespace sleep_consolidation {

namespace {

AStringVector pageFileStems(const AStringVector& titles) {
    AStringVector files;
    files.reserve(titles.size());
    for (const auto& title : titles) {
        files << Diary::sanitizeFileName(title);
    }
    return files;
}

AString renderWakeMemory(const Outcome& outcome, std::chrono::minutes slept) {
    constexpr std::size_t MAX_REFERENCES = 8;
    const auto hours = std::chrono::duration_cast<std::chrono::hours>(slept).count();
    const auto minutes = (slept % std::chrono::hours(1)).count();
    auto text = "You slept for {} hour{} and {} minute{}.\n"_format(
        hours, hours == 1 ? "" : "s", minutes, minutes == 1 ? "" : "s");
    const auto& memory = outcome.memory;
    AStringVector digestCounts;
    std::size_t totalDigests = 0;
    for (const auto& [level, files] : memory.writtenDigests) {
        digestCounts << "L{}={}"_format(level, files.size());
        totalDigests += files.size();
    }
    auto summary = "Diary changes (consolidation: {}). Pages created: {}. Pages rebuilt: {}. Digests written: {}."_format(
        outcome.journalOutcome, memory.createdPages.size(), memory.rebuiltPages.size(), totalDigests);
    if (!digestCounts.empty()) {
        summary += " Digest levels: {}."_format(digestCounts.join(", "));
    }
    if (outcome.organizerStoppedBy) {
        const auto status = outcome.organizerCompleted ? "finished" : "left work pending";
        summary += " Page editor {} ({})."_format(status, *outcome.organizerStoppedBy);
    }
    if (memory.empty()) {
        return text + "No dream notes were recorded.\n\n" + summary;
    }

    struct Group {
        AString label;
        AStringView folder;
        std::reference_wrapper<const AStringVector> files;
    };
    AVector<Group> groups {
        { .label = "New page", .folder = "pages/", .files = std::cref(memory.createdPages) },
        { .label = "Rebuilt page", .folder = "pages/", .files = std::cref(memory.rebuiltPages) },
    };
    for (auto it = memory.writtenDigests.rbegin(); it != memory.writtenDigests.rend(); ++it) {
        groups << Group { .label = "L{} digest"_format(it->first), .folder = "digests/", .files = std::cref(it->second) };
    }

    text += "You had these dreams:";
    ASet<AString> shown;
    for (std::size_t i = 0; shown.size() < MAX_REFERENCES; ++i) {
        bool haveMore = false;
        for (const auto& [label, folder, stems] : groups) {
            const auto& files = stems.get();
            if (i >= files.size()) {
                continue;
            }
            haveMore = true;
            const auto path = folder + files[i];
            if (shown.insert(path).second) {
                text += "\n- {}: {}"_format(label, AJson::toString(AJson(path)));
            }
            if (shown.size() == MAX_REFERENCES) {
                break;
            }
        }
        if (!haveMore) {
            break;
        }
    }
    text += "\n\nYou can revisit any dream with #diary_read by passing its path in the note argument.\n";
    text += summary;
    return text;
}

}   // namespace

AFuture<> asyncSleeper(std::chrono::minutes time) {
    co_await AThread::asyncSleep(time);
}

AFuture<AString> sleep(SleepParams params, Consolidator consolidator) {
    const auto startedAt = std::chrono::steady_clock::now();
    const auto session = maintenance_log::begin("sleep");
    const auto planned = params.duration;
    maintenance_log::log(session, "sleep.begin", { .sleepMinutes = static_cast<int>(planned.count()) });
    ALogger::info(LOG_TAG) << "Sleeping for {} minutes; the consolidation runs next to it"_format(planned.count());

    // a consolidator that throws before it even returns a future must not escape either
    AFuture<Outcome> consolidation = [&]() -> AFuture<Outcome> {
        try {
            return consolidator(session);
        } catch (const AException& e) {
            ALogger::warn(LOG_TAG) << "the consolidator failed to start: " << e.getMessage();
            return AFuture<Outcome>::fromValue(Outcome { .journalOutcome = "failed", .error = e.getMessage() });
        }
    }();

    co_await params.sleeper(planned);
    const bool extended = !consolidation.hasResult();
    const auto extensionStartedAt = std::chrono::steady_clock::now();
    if (extended) {
        // the drawn minutes are over and the consolidation is still going: she sleeps on until it is done
        maintenance_log::log(session, "sleep.extended", { .waitedMinutes = static_cast<int>(planned.count()) });
        ALogger::info(LOG_TAG) << "The consolidation is still running; extending the sleep";
    }

    Outcome outcome;
    try {
        outcome = co_await consolidation;
    } catch (const AException& e) {
        outcome = Outcome { .journalOutcome = "failed", .error = e.getMessage() };
    }

    // the extension is measured in whole minutes; without one she slept exactly the planned time
    const auto extendedMinutes =
      extended ? std::chrono::duration_cast<std::chrono::minutes>(std::chrono::steady_clock::now() -
                                                                  extensionStartedAt)
               : std::chrono::minutes { 0 };
    const auto slept = planned + extendedMinutes;
    maintenance_log::log(session, "sleep.end", { .sleepMinutes = static_cast<int>(planned.count()),
                                                 .sleptMinutes = static_cast<int>(slept.count()),
                                                 .extendedMinutes = static_cast<int>(extendedMinutes.count()) });
    maintenance_log::end(session, { .outcome = outcome.journalOutcome,
                                    .error = outcome.error.empty() ? AOptional<AString> {}
                                                                   : AOptional<AString> { outcome.error },
                                    .organizerStoppedBy = outcome.organizerStoppedBy,
                                    .organizerCompleted = outcome.organizerStoppedBy
                                        ? AOptional<bool>(outcome.organizerCompleted) : AOptional<bool> {},
                                    .seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                                             startedAt)
                                               .count() });
    ALogger::info(LOG_TAG) << "Woke up after {} minutes (extended by {}); consolidation: {}"_format(
      slept.count(), extendedMinutes.count(), outcome.journalOutcome);
    const auto memory = renderWakeMemory(outcome, slept);
    if (params.onWake) {
        params.onWake(outcome.memory.empty() ? AStringView {} : AStringView(memory));
    }
    co_return "{}\n\nCurrent time: {} UTC\n{}"_format(
        memory, std::chrono::system_clock::now(), context_dedup::DIARY_VIEWS_REFRESHED);
}

AFuture<Outcome> consolidateDiary(Diary& diary, _<IOpenAIChat> openAI, maintenance_log::Session session) {
    // Alex2772 (13 Dec 2026): the pyramid's diaryDir used to be the literal "data/diary" in App while the page
    // stages take diary().directory(). AppBase builds the diary at <workingDir>/diary with workingDir "data"
    // (App::App), so the two spellings are one and the same path - the directory comes from the diary now, to
    // keep the single source of the path and to let the tests run the night against a scratch diary.
    // Alex2772 (14 Dec 2026): the session used to be a `const Session&` parameter. A coroutine parameter that is
    // a reference dangles the way a reference member of a lambda does: the eager start copies nothing, and the
    // caller's temporary (the tests passed `maintenance_log::Session { ... }` inline) dies before the first
    // resume. Every post-suspension read of it - `.session = session` into BuildOptions, into RefreshOptions,
    // the maintenance.error catch - then answers from dead stack bytes: GCC's frame layout happened to keep the
    // temporary intact (all 664 tests passed), CI's Clang 22 read garbage that turned into std::bad_alloc, and
    // the local Clang 22 crashed on the same copy. The session is owned by this frame now.
    const auto diaryDir = diary.directory();
    Outcome outcome;
    const auto useOrganizer = config().diaryPageOrganizer;
    bool draftsPending = false;
    try {
        const auto pass = co_await page_lifecycle::runPass(
          page_lifecycle::PassOptions { .diaryDir = diaryDir, .openAI = openAI, .session = session,
                                        .draftWithOrganizer = useOrganizer }, diary);
        draftsPending = pass.draftsPending > 0;
        outcome.memory.createdPages = pageFileStems(pass.createdTitles);
    } catch (const AException& e) {
        maintenance_log::log(session, "maintenance.error", { .stage = "pages.pass", .what = e.getMessage() });
    }

    auto options = pyramid::BuildOptions {
      .diaryDir = diaryDir,
      .openAI = openAI,
      .abortAfter = 3,
      .session = session,
    };
    try {
        auto result = co_await pyramid::buildIncremental(std::move(options), diary);
        outcome.memory.writtenDigests = std::move(result.writtenDigests);
        // Alex2772 (13 Dec 2026): the pyramid wrote digest notes overnight: their links are part of the
        // all-notes link index the search ranks by, and the index built before the sleep answers for the
        // pyramid as it was then. The page refresh below drops the index again through every page write.
        diary.invalidateLinkIndex();
        // Alex2772 (13 Dec 2026): the refresh runs after the pyramid, over the digests this night wrote; a
        // refresh that fails does not fail the sleep.

        try {
            if (useOrganizer) {
                const auto organized = co_await diary_organizer::run(diary, diary_organizer::Options {
                    .openAI = openAI,
                    .session = session,
                    .apply = true,
                    .scheduleStructures = true,
                });
                outcome.memory.createdPages << pageFileStems(organized.createdTitles);
                outcome.memory.rebuiltPages = pageFileStems(organized.updatedTitles);
                outcome.organizerStoppedBy = organized.stoppedBy;
                outcome.organizerCompleted = organized.completed;
                if (organized.completed && !organized.createdTitles.empty()) {
                    const auto updates = co_await diary_organizer::run(diary, diary_organizer::Options {
                        .openAI = openAI, .session = session, .apply = true, .updatesOnly = true,
                    });
                    outcome.memory.rebuiltPages << pageFileStems(updates.updatedTitles);
                    if (!updates.completed) {
                        outcome.organizerStoppedBy = updates.stoppedBy;
                        outcome.organizerCompleted = false;
                    }
                }
                if (draftsPending && outcome.organizerCompleted) {
                    outcome.organizerStoppedBy = "drafts-pending";
                    outcome.organizerCompleted = false;
                }
            } else {
                const auto refresh = co_await page_lifecycle::refreshPages(
                  page_lifecycle::RefreshOptions { .diaryDir = diaryDir,
                                                   .apply = true,
                                                   .all = true,
                                                   .session = session,
                                                   .openAI = openAI },
                  diary);
                outcome.memory.rebuiltPages = pageFileStems(refresh.rebuiltTitles);
            }
        } catch (const AException& e) {
            if (useOrganizer) {
                outcome.organizerStoppedBy = "error";
                outcome.organizerCompleted = false;
            }
            maintenance_log::log(session, "maintenance.error",
                                 { .stage = "pages.refresh", .what = e.getMessage() });
        }
        outcome.journalOutcome = result.abortedAfterFailures > 0 ? "aborted"
                                 : result.pendingUpdates > 0 || !outcome.organizerCompleted ? "pending"
                                                                                           : "done";
    } catch (const AException& e) {
        outcome.journalOutcome = "failed";
        outcome.error = e.getMessage();
    }
    co_return outcome;
}

}   // namespace sleep_consolidation
