#pragma once

#include <AUI/Common/AOptional.h>
#include <AUI/Common/AString.h>
#include <AUI/Common/AStringVector.h>
#include <AUI/Common/AVector.h>
#include <AUI/IO/APath.h>
#include <AUI/Json/AJson.h>

#include <cstdint>

/**
 * @brief The maintenance journal (`logs/maintenance.jsonl`): the nightly work (digest pyramid, pages, sleep) leaves
 *       a complete, parseable trace here, so the production logs can answer, per run: did it run and how did it
 *       end, what the pyramid did, which pages were written, what went wrong.
 * @details
 * Append-only JSONL: one JSON object per line, created on first write, thread-safe (the pyramid builder runs
 * several digests concurrently). Opt-in per process: {@link enable()} is called by `main.cpp` in every mode; until
 * then {@link log()} only mirrors the line into `ALogger::info("maintenance")` and writes no file. The journal never
 * throws: a line that cannot be written is warned about once and the run carries on — logging must never break
 * maintenance.
 *
 * Every line carries `ts` (UTC, ISO 8601 with milliseconds), `session` (the run id, empty for events outside a
 * maintenance run), `trigger`, `event`, then the event's fields. Events outside a maintenance run (the context dump
 * of the main model) use an empty session and `trigger = "dump"`.
 *
 * The event vocabulary is the contract between the writer and `eval/maintenance_report.py`:
 *
 * - `session.begin` {trigger}; `session.end` {seconds, outcome, error?} — `outcome` is one of `done`, `failed`,
 *   `aborted`, `limit`, `budget`;
 * - `pyramid.plan` {entries_used, entries_skipped, entries_empty, clusters} — level 1's plan; `pyramid.level_done`
 *   {level, built, failed, kept, digests}; `pyramid.digest` {level, id, outcome, reason?, attempts, links_retried,
 *   links_code, links_model, links_repaired, title_fallback, seconds} — one line per digest, `outcome` is `built`
 *   or `failed` (then `reason` tells `transport` — the endpoint gave no answer — from `format` — an answer came
 *   back and was rejected); `pyramid.done` {built, failed, failed_transport, failed_format, given_up, kept, levels,
 *   entries_used, entries_skipped, entries_empty, seconds, stopped_by} — `stopped_by` is one of `complete`,
 *   `limit`, `budget`, `aborted`;
 * - `linkify.done` {applied, mode, scanned_entries, changed_entries, links_entries, scanned_pages, changed_pages,
 *   links_pages, seconds} — `mode` is `titles` or `titles+aliases`; a dry run is journaled too, with
 *   `applied: false`;
 * - `page.written` {title, created, entries_linked?, dropped_aliases?} — each page the save path writes in a
 *   dump, `dropped_aliases` naming what the collision rule stripped;
 *   `page.rebuilt` {title, body_before, body_after} — a harness-owned page the refresh rebuilt (the nightly
 *   refresh after the pyramid step, or `kuni pages-rebuild --apply`);
 *   `page.rebuild` {title, reason, applied?} — a page the refresh did not rebuild: `reason` is `hand-made`,
 *   `hand-edited`, `digest-set-unchanged`, or `digest-set-changed` (the latter with `applied: false` for a dry
 *   run — the page would be rebuilt);
 *   `dump.saved` {entries, pages_created, pages_updated, pieces_rejected} — once per dump, at the end;
 * - `maintenance.error` {stage, what} — anything caught that the run survives;
 * - the sleep events (`sleep.begin`, `sleep.end`, `sleep.extended`) and the page-list events (`pages.pass`,
 *   `pages.list_enqueued`, `pages.list_delivered`, `pages.list_acted`) belong to the later maintenance tasks; their
 *   fields already sit in {@link Fields}, so the tasks only fill them.
 */
namespace maintenance_log {

/**
 * @brief A maintenance run. The id is the start of the run in local time (`20261211-024012`), so a human comparing
 *       with the local night logs finds the run; `ts` stays UTC.
 */
struct Session {
    AString id;
    AString trigger;
};

/**
 * @brief The payload fields of an event; whatever is left unset is not written. The member order is the key order of
 *       the written line and the order every call site initializes the fields in (designated initializers require
 *       it), so `seconds` closes the line.
 */
struct Fields {
    AOptional<int> level;    ///< pyramid.*: the level the digest belongs to.
    AOptional<AString> id;   ///< pyramid.digest: the digest id (`digest-L1-0001`).

    /**
     * @brief pyramid.digest: `built` / `failed`; session.end: `done` / `failed` / `aborted` / `limit` / `budget`.
     */
    AOptional<AString> outcome;

    AOptional<int> attempts;   ///< pyramid.digest: requests spent on the digest (the heated retry included).

    /**
     * @brief pyramid.digest, outcome `failed`: `transport` (the endpoint gave no answer) or `format` (an answer
     *       came back and was rejected).
     */
    AOptional<AString> reason;

    AOptional<int> built;             ///< digests (or pages) written by this run / this level.
    AOptional<int> failed;            ///< digests whose answer never became a note.
    AOptional<int> failedTransport;   ///< of `failed`: the requests got no answer (a dead endpoint's count).
    AOptional<int> failedFormat;      ///< of `failed`: an answer came back and was rejected.
    AOptional<int> pendingUpdates;    ///< existing digests awaiting a rebuild after a memory update.
    AOptional<int> givenUp;           ///< clusters skipped: the give-up cache has written them off.
    AOptional<int> kept;              ///< digests kept from previous runs.
    AOptional<int> digests;           ///< pyramid.level_done: digests the level holds after the run.
    AOptional<int> levels;            ///< pyramid.done: the level the run stopped on.
    AOptional<int> entriesUsed;       ///< entries that took part in level 1.

    /**
     * @brief pyramid.plan, pyramid.done: the entries that did not take part in level 1, by reason.
     * @details
     * `entries_skipped` — no stored embedding (an embedding could fix it: the app embeds such an entry lazily).
     * `entries_empty` — an empty body: the store deliberately holds no record for it, and no embedding could fix
     * that. Counted separately, so that "skipped" means only what an embedding could fix.
     */
    AOptional<int> entriesSkipped;    ///< entries without a stored embedding (an embedding could fix it).
    AOptional<int> entriesEmpty;      ///< entries whose body is empty — no embedding could fix that.
    AOptional<int> clusters;          ///< pyramid.plan: level 1's cluster count.
    AOptional<int> entries;           ///< dump.saved: entries saved by the dump.
    AOptional<AString> title;         ///< page.written: the title of the page.

    /**
     * @brief page.written: no page with that title or id existed before the save.
     */
    AOptional<bool> created;

    AOptional<int> entriesLinked;   ///< page.written: the page note's [[wikilinks]] that name an existing entry.

    /**
     * @brief page.rebuilt: the body's codepoints before the rebuild.
     */
    AOptional<int> bodyBefore;

    /**
     * @brief page.rebuilt: the body's codepoints after the rebuild.
     */
    AOptional<int> bodyAfter;

    /**
     * @brief page.written: the aliases the collision rule dropped (the names another page already claims).
     */
    AOptional<AStringVector> droppedAliases;

    AOptional<int> pagesCreated;     ///< dump.saved: pages the dump created.
    AOptional<int> pagesUpdated;     ///< dump.saved: pages the dump replaced.
    AOptional<int> piecesRejected;   ///< dump.saved: pieces not stored (junk, rejected page pieces, plagiarism).
    AOptional<int> linksRetried;     ///< pyramid.digest: digests whose kept text came from the heated retry (0/1).
    AOptional<int> linksModel;       ///< pyramid.digest: links the model wrote.
    AOptional<int> linksCode;        ///< pyramid.digest: links the code added over the model's.
    AOptional<int> linksRepaired;    ///< pyramid.digest: broken fragments the mechanical repair fixed.
    AOptional<int> titleFallback;    ///< pyramid.digest: a heading-less but substantive answer kept with a conservative
                                     ///< title (0/1).

    /**
     * @brief linkify.done: false for a dry run.
     */
    AOptional<bool> applied;

    /**
     * @brief linkify.done: `titles` / `titles+aliases`.
     */
    AOptional<AString> mode;

    AOptional<int> scannedEntries;   ///< linkify.done per scope.
    AOptional<int> changedEntries;   ///< linkify.done per scope.
    AOptional<int> linksEntries;     ///< linkify.done per scope.
    AOptional<int> scannedPages;     ///< linkify.done per scope.
    AOptional<int> changedPages;     ///< linkify.done per scope.
    AOptional<int> linksPages;       ///< linkify.done per scope.

    /**
     * @brief pyramid.done: `complete` / `limit` / `budget` / `aborted`.
     */
    AOptional<AString> stoppedBy;

    /**
     * @brief maintenance.error: what was going on when it was caught.
     */
    AOptional<AString> stage;

    /**
     * @brief maintenance.error: the message.
     */
    AOptional<AString> what;

    /**
     * @brief session.end: the message of a failed run.
     */
    AOptional<AString> error;

    AOptional<int> sleepMinutes;      ///< sleep.begin (a later task).
    AOptional<int> sleptMinutes;      ///< sleep.end (a later task).
    AOptional<int> extendedMinutes;   ///< sleep.end (a later task).
    AOptional<int> waitedMinutes;     ///< sleep.extended (a later task).
    AOptional<int> entriesScanned;    ///< pages.pass (a later task).

    /**
     * @brief pages.pass: entries whose extraction failed this pass (a dead endpoint's request or an unparsable
     *       answer). The pass's outcome stays `done`: the failed ones wait for the next pass.
     */
    AOptional<int> extractionFailures;

    /**
     * @brief pages.pass: entries left for the next pass — the extraction failed or the failure guard stopped the
     *       pass before the entry was attempted; the given-up entries are scanned and are not counted.
     */
    AOptional<int> entriesLeft;

    /**
     * @brief pages.pass: entries given up in this pass (three failed passes each, `ENTRY_GIVE_UP_AFTER` in
     *       PageLifecycle.h): scanned, never retried, their names never reach a page. So `entries_left = 0` is
     *       never read as "everything extracted" when entries were dropped.
     */
    AOptional<int> entriesGivenUp;

    /**
     * @brief pages.state_pruned: page records dropped on load because their key is no page's own title fold —
     *       a phantom a previous refresh minted by looking, or a record from an older shape of this code.
     */
    AOptional<int> orphansDropped;

    // ---- title lists (the later page-list tasks)
    AOptional<AStringVector> createdTitles;
    AOptional<AStringVector> grownTitles;
    AOptional<AStringVector> candidatesTitles;
    AOptional<AStringVector> writtenTitles;
    AOptional<AStringVector> notWrittenTitles;

    AOptional<AString> tool;
    AOptional<int> toolCalls;
    AOptional<std::int64_t> tokens;
    AOptional<int> accepted;
    AOptional<int> rejected;
    AOptional<int> citationsWritten;
    AOptional<AString> organizerStoppedBy;   ///< session.end: reason the page editor stopped.
    AOptional<bool> organizerCompleted;     ///< session.end: the editor had no work or finished its assigned work.

    AOptional<double> seconds;   ///< how long the digest / run / dump took.

    /**
     * @brief The fields as a JSON object, unset ones left out, in declaration order.
     */
    [[nodiscard]] AJson toJson() const;
};

/**
 * @brief Points the journal at `file` (`logs/maintenance.jsonl` in the working directory by default). Tests pass a
 *       scratch path.
 */
void enable(APath file = APath("logs") / "maintenance.jsonl");

/**
 * @brief Back to the disabled state: {@link log} mirrors only. Tests use it to isolate themselves.
 */
void disable();

/**
 * @brief Starts a run: makes the session id and writes `session.begin`.
 */
Session begin(AStringView trigger);

/**
 * @brief Writes one event line of the run and mirrors it into the logger.
 */
void log(const Session& session, AStringView event, Fields fields = {});

/**
 * @brief Writes `session.end` ({@link Fields#seconds}, {@link Fields#outcome}, optional {@link Fields#error}).
 */
void end(const Session& session, Fields fields = {});

}   // namespace maintenance_log
