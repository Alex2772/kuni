#pragma once

#include "IOpenAIChat.h"
#include "MaintenanceLog.h"
#include "PyramidCluster.h"

#include <AUI/Common/AString.h>
#include <AUI/Common/AMap.h>
#include <AUI/Common/AStringVector.h>
#include <AUI/Common/AVector.h>
#include <AUI/IO/APath.h>
#include <AUI/Thread/AFuture.h>

#include <cstdint>
#include <functional>
#include <random>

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
     * @brief Stop launching new digests once this many completed digests in a row got no answer from the
     *       endpoint (0 = never abort); the digests in flight finish.
     * @details
     * The guard is for a dead endpoint, and it counts transport failures only: a request that threw (timeout,
     * connection, HTTP error) with no answer. An answer that came back and was rejected — no heading, unparsable,
     * a stub, broken links beyond repair — proves the endpoint alive: it is a content failure, it never counts
     * here and never stops the night (indigestible clusters are the give-up cache's business). "In a row" means:
     * no answered digest among the last `abortAfter` completed outcomes of the run; the budget-stop outcome
     * (nothing spent) counts as neither. The run stops cleanly and a later one resumes as usual: an endpoint
     * that went away must not burn the whole budget.
     */
    int abortAfter = 0;

    /**
     * @brief Cluster and report only: no model calls, nothing written.
     */
    bool dryRun = false;

    /**
     * @brief Retry the clusters the give-up cache has written off ({@link pyramid_failed}): a run for repairs.
     *       Without it a cluster with {@link pyramid_failed::GIVE_UP_AFTER} failed nights is skipped outright.
     */
    bool retryGivenUp = false;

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
 * @brief One row of {@link BuildResult::dueByLevel}: the dry-run report of a pyramid level's roll-up.
 */
struct IncrementalLevelDue {
    /**
     * @brief The level whose uncovered digests are counted (its roll-up would produce level + 1).
     */
    int level = 0;

    /**
     * @brief Digests of this level no digest of the level above names.
     */
    int uncovered = 0;

    /**
     * @brief True when the level sits under a level above (an intermediate level): the roll-up runs as soon as
     *       {@link pyramid_cluster::TARGET} uncovered digests have accumulated. False for the top level: there the
     *       roll-up runs only past {@link BuildOptions::topNotes}.
     */
    bool rollUpDue = false;

    /**
     * @brief True when nothing sits above this level yet (see {@link rollUpDue}).
     */
    bool top = false;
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
     *       builder never embeds entries). An embedding could fix every one of them; an empty body could not —
     *       those are counted in {@link entriesEmpty}.
     */
    int entriesSkipped = 0;

    /**
     * @brief Entries whose body is empty (a header-only note): the embedding store deliberately holds no record
     *       for them, and no embedding could fix it — not a miss, counted separately from
     *       {@link entriesSkipped}.
     */
    int entriesEmpty = 0;

    /**
     * @brief Digests written by this run.
     */
    int built = 0;

    /**
     * @brief Digests whose answer could not be turned into a note; logged, the run goes on without them.
     */
    int failed = 0;

    /**
     * @brief Of {@link failed}: the requests got no answer (timeout, connection, HTTP error). Only these count
     *       toward {@link BuildOptions::abortAfter}.
     */
    int failedTransport = 0;

    /**
     * @brief Of {@link failed}: an answer came back and was rejected (no heading, unparsable, a stub, broken
     *       links beyond repair). The endpoint answered: the abort guard ignores these.
     */
    int failedFormat = 0;

    /** Existing digests still waiting to incorporate diary updates. */
    int pendingUpdates = 0;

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
     * @brief The run stopped because this many digests in a row got no answer from the endpoint
     *       ({@link BuildOptions::abortAfter}); 0 = no abort.
     */
    int abortedAfterFailures = 0;

    /**
     * @brief Clusters skipped because the give-up cache has written them off ({@link pyramid_failed}; a dry run
     *       counts the ones it would skip). Their sources stay uncovered until `--retry-given-up` or the cache
     *       file is deleted.
     */
    int givenUp = 0;

    /**
     * @brief Dry run of {@link buildIncremental} only: the level-1 digests the uncovered entries would be built
     *       into ({@link entriesUsed} holds their count).
     */
    int estimatedClusters = 0;

    /**
     * @brief Dry run of {@link buildIncremental} only: per level, how many digests are uncovered and whether a
     *       roll-up is due. Empty for a real run.
     */
    AVector<IncrementalLevelDue> dueByLevel;

    /** File stems of the digests this run successfully wrote, grouped by level. */
    AMap<int, AStringVector> writtenDigests;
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
 * repair; a heading-less but substantive answer gets the same one retry with the format instruction made
 * explicit, and a still heading-less substantive answer is taken with a conservative title — a stub stays a
 * failure), the links are normalised against the pages, the visible text is embedded and the note is written next
 * to its sidecar embedding. Resumable: a digest whose note already exists in the output folder is kept, not
 * rebuilt; a resumed note whose sources contradict the fresh clustering (the diary changed since the previous
 * run) makes the build throw — use a fresh output folder. The command never touches entries or pages: it writes
 * only into the digests folder and the embedding sidecar store. Incremental maintenance during sleep is planned,
 * not implemented: every run is a full build over what the output folder lacks.
 */
AFuture<BuildResult> build(BuildOptions options, Diary& diary);

/**
 * @brief The seed picker of the nightly build: the most recent item with probability
 *       {@link MOST_RECENT_SEED_PROBABILITY}, a uniform random one otherwise — the rule the retired
 *       `Diary::sleepingConsolidation` picked its target entry by.
 * @details
 * `count` is the number of uncovered items; they arrive in id order (oldest first), so the most recent one is the
 * last. Returns an index in `[0, count)`.
 */
constexpr double MOST_RECENT_SEED_PROBABILITY = 0.8;

std::size_t pickSeedIndex(std::size_t count, std::default_random_engine& random);

/**
 * @brief Picks a seed among `count` uncovered items, an index in `[0, count)`. The nightly build uses
 *       {@link pickSeedIndex} over `gRandomEngine`; tests plug their own.
 */
using SeedPicker = std::function<std::size_t(std::size_t count)>;

/**
 * @brief Minimum number of sources for a new nightly digest at any level.
 */
constexpr int MIN_NIGHTLY_SOURCES = 3;

/**
 * @brief Inclusive pairwise floor on raw cosine [-1, 1], before the diary search transform (cos + 1) / 2.
 */
constexpr float MIN_NIGHTLY_PAIR_COSINE = 0.60f;

/**
 * @brief Clusters uncovered items starting from a seed and trying its nearest neighbours first. Every pair in
 *       a group must meet the cosine floor. Groups below the minimum source count stay uncovered.
 * @details
 * Greedy selection over unit vectors, without a time window or an all-pairs matrix. Callers run it on the
 * thread pool ({@link buildIncremental} does).
 */
AVector<AVector<std::size_t>> coherentClusters(const pyramid_cluster::VectorMatrix& vectors,
                                              const SeedPicker& picksSeed, int target = pyramid_cluster::TARGET,
                                              const AVector<AStringView>& texts = {});

/**
 * @brief What one sleep consolidates: the incremental pyramid build over what the digests folder does not cover
 *       yet, always to the end, never rewriting an existing digest.
 * @details
 * Level 1: the entries with a stored embedding that no level-1 digest names as a source are clustered the
 * same way ({@link coherentClusters}) at every level. Uncovered sources stay readable and are eligible for
 * grouping on a later sleep. The digests of level n that no digest of level n+1 names may be rolled up at an
 * intermediate level while at least {@link pyramid_cluster::TARGET} of them have accumulated, and at the top
 * level only while more than {@link BuildOptions::topNotes} are uncovered. Numbering continues after the highest
 * existing number of the level.
 *
 * No time budget of its own: the sleep passes `budgetSeconds = 0` and the run takes as long as it takes. The only
 * guard that stops it is {@link BuildOptions::abortAfter} (the sleep passes 3): when that many requests in a row
 * got no answer from the endpoint, the run stops cleanly and the rest waits for the next sleep — a rejected
 * answer never counts. A cluster the give-up cache has written off ({@link pyramid_failed}) is skipped without a
 * request unless {@link BuildOptions::retryGivenUp} asks for one more attempt. `limit` (a smoke run) and `dryRun`
 * (the plan and the per-level due counts, no model calls, nothing written) work as in {@link build}.
 *
 * The journal goes through {@link BuildOptions::session} (the sleep passes its session, so the pyramid events land
 * in it): `pyramid.plan`, per level `pyramid.level_done`, per digest `pyramid.digest`, and `pyramid.done` with
 * `stopped_by` = `complete` / `limit` / `aborted`. Entries without a stored embedding are counted
 * ({@link BuildResult::entriesSkipped}) and skipped, never embedded; entries whose body is empty are counted in
 * {@link BuildResult::entriesEmpty} — the store deliberately holds no record for them, and no embedding could
 * fix that.
 */
AFuture<BuildResult> buildIncremental(BuildOptions options, Diary& diary);

}   // namespace pyramid
