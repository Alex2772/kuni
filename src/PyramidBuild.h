#pragma once

#include "IOpenAIChat.h"
#include "MaintenanceLog.h"
#include "PyramidCluster.h"

#include <AUI/Common/AString.h>
#include <AUI/IO/APath.h>
#include <AUI/Thread/AFuture.h>

#include <cstdint>

class Diary;

namespace pyramid {

/**
 * @brief Options of a full pyramid build ({@link build}).
 */
struct BuildOptions {
    /**
     * @brief The diary vault: entries and pages are read from it, embedding sidecars written into it.
     */
    APath diaryDir;

    /**
     * @brief The digests folder to build into; `<diaryDir>/digests` when empty.
     */
    APath digestsDir;

    /**
     * @brief The LLM client (chat goes to `general.llm_diary`, embeddings to `general.embedding`).
     */
    _<IOpenAIChat> openAI;

    /**
     * @brief Overrides the chat endpoint and model of this run (`general.llm_diary` when empty). This run only:
     *       the config is never written, and the configured bearer key is kept ({@link effectiveLlm}).
     */
    AOptional<EndpointAndModel> llmOverride;

    /**
     * @brief Stop after this many digests built in this run (0 = no limit): a knob for smoke runs.
     */
    int limit = 0;

    /**
     * @brief Hard budget of summed chat request time, seconds; the run stops cleanly when it is spent
     *       (0 = unlimited).
     */
    double budgetSeconds = 0.0;

    /**
     * @brief Stop launching new digests once this many completed digests in a row have failed (0 = never abort);
     *       the digests in flight finish.
     * @details
     * "In a row" means: no success among the last `abortAfter` completed outcomes of the run. A digest that gave
     * up after its temperature-0 attempts is one failure, the budget-stop outcome (nothing spent) counts as
     * neither, and every success resets the count. The run stops cleanly and a later one resumes as usual: an
     * endpoint that went away must not burn the whole budget.
     */
    int abortAfter = 0;

    /**
     * @brief Cluster and report only: no model calls, nothing written.
     */
    bool dryRun = false;

    /**
     * @brief A level with this many digests or fewer is the top of the pyramid.
     */
    int topNotes = 50;

    /**
     * @brief The clustering seed; a resumed build relies on it being the same as the previous run's.
     */
    std::uint64_t seed = pyramid_cluster::DEFAULT_SEED;

    /**
     * @brief The desired cluster size (see pyramid_cluster::TARGET).
     */
    int target = pyramid_cluster::TARGET;

    /**
     * @brief The maintenance journal session of the run (`kuni pyramid-build` and the sleep pass their session here).
     *       Without one the pyramid events go out with an empty session and `trigger = "pyramid-build"`.
     */
    AOptional<maintenance_log::Session> session;
};

/**
 * @brief Counters of a finished (or stopped) build.
 */
struct BuildResult {
    /**
     * @brief Entries that took part in level 1: they carry a stored embedding.
     */
    int entriesUsed = 0;

    /**
     * @brief Entries skipped: no stored embedding in the sidecar store (the app embeds such an entry lazily; the
     *       builder never embeds entries).
     */
    int entriesSkipped = 0;

    /**
     * @brief Digests written by this run.
     */
    int built = 0;

    /**
     * @brief Digests whose answer could not be turned into a note; logged, the run goes on without them.
     */
    int failed = 0;

    /**
     * @brief Digests whose note already existed in the output folder and was kept, not rebuilt.
     */
    int kept = 0;

    /**
     * @brief The level the run stopped on (1-based; the top of the pyramid included).
     */
    int levels = 0;

    /**
     * @brief The budget ran out before the pyramid was complete.
     */
    bool budgetStopped = false;

    /**
     * @brief The per-run limit was reached before the pyramid was complete.
     */
    bool limitReached = false;

    /**
     * @brief The run stopped because this many digests in a row had failed ({@link BuildOptions::abortAfter});
     *       0 = no abort.
     */
    int abortedAfterFailures = 0;
};

/**
 * @brief The chat endpoint this run talks to: the override with the configured bearer key, else
 *       `general.llm_diary`.
 */
EndpointAndModel effectiveLlm(const BuildOptions& options);

/**
 * @brief Builds the whole digest pyramid over the diary of the working directory: level 1 from clusters of
 *       entries, level n+1 from clusters of the level-n digests.
 * @details
 * For every cluster one request to the diary LLM endpoint with the same parameters the Python builder used
 * (temperature 0, reasoning effort none, max_tokens 800); the answer is parsed into title + bullets, its
 * `[[markup]]` is guarded (a broken answer gets one retry at temperature 0.1, then a conservative mechanical
 * repair), the links are normalised against the pages, the visible text is embedded and the note is written next
 * to its sidecar embedding. Resumable: a digest whose note already exists in the output folder is kept, not
 * rebuilt; a resumed note whose sources contradict the fresh clustering (the diary changed since the previous
 * run) makes the build throw — use a fresh output folder. The command never touches entries or pages: it writes
 * only into the digests folder and the embedding sidecar store. Incremental maintenance during sleep is planned,
 * not implemented: every run is a full build over what the output folder lacks.
 */
AFuture<BuildResult> build(BuildOptions options, Diary& diary);

}   // namespace pyramid
