#pragma once

#include <Diary.h>
#include <IOpenAIChat.h>
#include <MaintenanceLog.h>
#include <Pages.h>

#include <AUI/Common/AOptional.h>
#include <AUI/Common/AString.h>
#include <AUI/Common/AStringVector.h>
#include <AUI/Common/AVector.h>
#include <AUI/IO/APath.h>
#include <AUI/Json/AJson.h>
#include <AUI/Thread/AFuture.h>

#include <cstdint>

/**
 * @brief The page lifecycle: how pages come into being and grow without the character's hands.
 * @details
 * During sleep the harness runs an entity pass over the entries it has not seen yet: a self-hosted LLM lists the
 * entities an entry mentions, and code compares them with the existing pages. A name that {@link PAGE_ENTRIES_MIN}
 * or more entries mention and that has no page gets one — created by the harness from a draft the LLM writes in the
 * character's own voice; the harness writes a page only at creation and never overwrites a page file, which alone
 * keeps hand-edited pages safe (no flag needed). Names with one or two entries are not pages: they are candidates,
 * listed for the character in the tail of the next dump so she decides herself. A page with
 * {@link PAGE_GROWN_NEW_ENTRIES} or more linked entries newer than its file is listed as grown and she rewrites it
 * herself — the harness never rewrites an existing page.
 *
 * Name resolution is conservative: case- and whitespace-folded, a spelling matches a page title or alias, or it
 * does not. Names are never merged by similarity, containment or an LLM call — only spellings identical after that
 * folding are one name. A miss costs a missing page; a false merge puts one person's facts on another's page.
 *
 * The state is one rebuildable cache file, `<diaryDir>/.kuni/pages_state.json`: it derives entirely from the diary
 * and is rebuilt by `kuni pages-bootstrap` (no model calls). Written atomically (temporary file, then rename) by
 * every pass.
 *
 * Everything is journaled through {@link maintenance_log}: `pages.pass`, `pages.list_enqueued`,
 * `pages.list_delivered` (the dump that carried the tail), `pages.list_acted` (what she wrote of the listed pages)
 * and `page.written` per page the pass created.
 */
namespace page_lifecycle {

/**
 * @brief The numbers of the lifecycle. // Alex2772 (11 Dec 2026): constants, not config knobs — the owner set them
 *       himself (3 entries = a page, 10 new entries = grown, 5 pages per kind in one list, one listing a day,
 *       seven days between listings of a candidate, 50 pages a pass, five failed requests stop the pass). Ask for a
 *       knob instead of changing one here.
 */
constexpr int PAGE_ENTRIES_MIN = 3;              ///< entries that mention a name before it becomes a page.
constexpr int PAGE_GROWN_NEW_ENTRIES = 10;       ///< new linked entries since the page was written before it is grown.
constexpr std::size_t LIST_MAX_PER_KIND = 5;     ///< at most this many grown pages and this many candidates in one list.
constexpr std::int64_t LISTED_TODAY_SECONDS = 86'400;         ///< a page or name is listed at most once a day.
constexpr std::int64_t CANDIDATE_LIST_COOLDOWN = 7 * 86'400;  ///< a candidate is not listed again within seven days.
constexpr std::size_t MAX_PAGES_PER_PASS = 50;   ///< page creations in one pass; the rest wait for the next sleep.
constexpr int MAX_CONSECUTIVE_FAILURES = 5;      ///< failed requests in a row that stop the pass (`maintenance.error`).
constexpr int MAX_ATTEMPTS = 2;                  ///< one request plus one retry of an unparsable answer.
constexpr int ENTRY_GIVE_UP_AFTER = 3;           ///< failed passes before an entry is given up for good.
constexpr int DRAFT_GIVE_UP_AFTER = 3;           ///< failed passes before a name's page draft is given up for good.
constexpr std::size_t MIN_ALIAS_CODEPOINTS = 3;  ///< a shorter spelling is noise, never an alias.
constexpr std::size_t NOTE_MIN_CODEPOINTS = 80;  ///< a shorter draft note is junk.
constexpr std::size_t NOTE_MAX_CODEPOINTS = 3'000;  ///< a longer draft note is a digest, not a page.
constexpr std::size_t DRAFT_OPENING_CODEPOINTS = 600;   ///< the opening of one entry in the draft prompt.
constexpr std::size_t DRAFT_BUDGET_CODEPOINTS = 8'000;  ///< the total budget of the entries in the draft prompt.
constexpr std::size_t EXTRACT_BODY_CODEPOINTS = 4'000;  ///< the body cap of one entry in the extraction prompt.
constexpr int ABOUT_CHECK_MAX_TOKENS = 120;           ///< the model check's answer is one small JSON object.
constexpr int ABOUT_OTHER_NAME_MAX = 3;               ///< occurrences of another page's name that reject a draft.
constexpr std::size_t ABOUT_NAME_MIN_CODEPOINTS = 3;  ///< one- and two-letter names never count in the about check.

/**
 * @brief One entity item the extraction returned: the name as the entry spells it and the other spellings of the
 *       same entity within this entry (the model's explicit claim, the only cross-spelling link the lifecycle
 *       accepts).
 */
struct EntityItem {
    AString name;
    AStringVector also;
};

/**
 * @brief A candidate of the pending list: an unmatched name and the entries that mention it, so she can look
 *       before deciding.
 */
struct ListCandidate {
    AString name;
    AStringVector entries;
};

/**
 * @brief The list waiting for the next dump: at most {@link LIST_MAX_PER_KIND} grown pages and as many candidates.
 */
struct PendingList {
    std::int64_t enqueuedAt = 0;   ///< unix seconds the pass enqueued it.

    struct Grown {
        AString title;
        int newEntries = 0;
    };

    AVector<Grown> grown;
    AVector<ListCandidate> candidates;

    [[nodiscard]] bool empty() const { return grown.empty() && candidates.empty(); }

    /**
     * @brief The titles of the grown pages, for the journal.
     */
    [[nodiscard]] AStringVector grownTitles() const {
        AStringVector result;
        for (const auto& page : grown) {
            result << page.title;
        }
        return result;
    }

    /**
     * @brief The names of the candidates, for the journal.
     */
    [[nodiscard]] AStringVector candidateNames() const {
        AStringVector result;
        for (const auto& candidate : candidates) {
            result << candidate.name;
        }
        return result;
    }

    /**
     * @brief The grown titles and the candidate names together: everything the tail asks her about
     *       (`pages.list_acted` is computed against this).
     */
    [[nodiscard]] AStringVector listedTitles() const {
        AStringVector result = grownTitles();
        for (const auto& candidate : candidates) {
            result << candidate.name;
        }
        return result;
    }
};

/**
 * @brief The rebuildable state of the lifecycle (`<diaryDir>/.kuni/pages_state.json`).
 * @details
 * Map keys are folded spellings ({@link foldSpelling}); the exact spellings ride in the values.
 */
struct State {
    struct Name {
        AStringVector spellings;   ///< every spelling met, in first-seen order; the most frequent becomes the title.
        AVector<int> spellingCounts;   ///< occurrences, parallel to `spellings`.
        ASet<AString> entries;     ///< note names mentioning the name.
        std::int64_t lastListed = 0;   ///< unix seconds it was last listed as a candidate; 0 = never.
        int draftFailures = 0;     ///< failed page-draft passes (a draft is given up after DRAFT_GIVE_UP_AFTER).
    };

    struct Page {
        AString title;
        std::int64_t mtime = 0;        ///< the page file's modification time, unix seconds.
        int newEntries = 0;            ///< linked entries newer than `mtime`, since the last reset.
        std::int64_t lastListed = 0;   ///< unix seconds it was last listed as grown; 0 = never.
    };

    ASet<AString> scanned;                    ///< note names the entity pass has processed.
    AMap<AString, int> entryFailures;         ///< note name -> failed passes in a row (extraction).
    AMap<AString, Name> names;                ///< unmatched names with the entries that mention them.
    AMap<AString, Page> pages;                ///< every existing page: its mtime and the count of new linked entries.
    PendingList pending;                      ///< the list waiting for the next dump (the newer one replaces it).
};

/**
 * @brief Case-, whitespace- and @-folded spelling: the only identity a name has here.
 * @details
 * The same folding the vault itself resolves by ({@link page_tools::foldName} + {@link Diary::foldedNoteName}):
 * «Лиса», «лиса» and «  Лиса  » are one name, «Пётр Смирнов» and «Пётр» are two — containment is not a match.
 */
AString foldSpelling(AStringView spelling);

/**
 * @brief Reads the state file; a missing or unreadable file is a fresh state (the cache is rebuildable).
 */
State readState(const APath& diaryDir);

/**
 * @brief Writes the state atomically: a temporary file, then a rename over the old one.
 */
void saveState(const APath& diaryDir, const State& state);

/**
 * @brief Rebuilds the state from the diary without any model call: every entry becomes scanned, every page starts
 *       with its current modification time and a zero count, no names, no list. A migration step: without it the
 *       first sleep of an existing instance would run the entity pass over the whole diary.
 */
struct BootstrapResult {
    int entriesScanned = 0;
    int pagesTracked = 0;
};

BootstrapResult bootstrap(Diary& diary, const APath& diaryDir, bool dryRun = false);

/**
 * @brief The options of one entity pass.
 */
struct PassOptions {
    APath diaryDir;

    /**
     * @brief The LLM client (chat goes to `general.llm_diary`, as the pyramid build does).
     */
    _<IOpenAIChat> openAI;

    /**
     * @brief The maintenance journal session of the run (the sleep passes its session). Without one the events go
     *       out with an empty session and `trigger = "pages-pass"`.
     */
    AOptional<maintenance_log::Session> session;

    /**
     * @brief Report only: no model calls, nothing written, nothing journaled.
     */
    bool dryRun = false;

    /**
     * @brief At most this many entries are processed this run (0 = no limit); a knob for smoke runs.
     */
    int limit = 0;

    /**
     * @brief Extract over every entry, not only the unscanned ones (`pages-bootstrap --discover`); the entries that
     *       failed extraction stay unscanned, so the nightly pass retries them.
     */
    bool discover = false;

    /**
     * @brief Failed requests in a row that stop the pass (0 = {@link MAX_CONSECUTIVE_FAILURES}).
     */
    int abortAfter = 0;

    /**
     * @brief The current unix time; tests pin it, a real run takes the clock.
     */
    AOptional<std::int64_t> now;
};

/**
 * @brief What one pass did.
 */
struct PassResult {
    int entriesScanned = 0;        ///< entries the pass processed (extracted or given up).
    int requests = 0;              ///< chat requests the pass made (extraction and drafts).
    int pagesCreated = 0;          ///< pages the harness created.
    AStringVector createdTitles;
    AStringVector grownTitles;     ///< pages enqueued as grown (the list, not the whole pool).
    AStringVector candidatesTitles;   ///< names enqueued as candidates (the list, not the whole pool).

    /**
     * @brief True when {@link MAX_CONSECUTIVE_FAILURES} (or `PassOptions::abortAfter`) failed requests in a row
     *       stopped the pass; journaled as `maintenance.error`, the pyramid stage runs anyway.
     */
    bool stoppedByFailures = false;
};

/**
 * @brief One entity pass: extraction over the unscanned entries, resolution, page creation for the names that
 *       reached {@link PAGE_ENTRIES_MIN}, the grown and candidate lists for the next dump.
 * @details
 * Runs to the end, no time budget (the sleep is extended until it returns); the only guards are the five failed
 * requests in a row (the pass stops cleanly, a later one resumes) and the per-entry give-up after
 * {@link ENTRY_GIVE_UP_AFTER} failed passes — a poison entry must not keep the sleep from ending. Up to
 * `misc.pyramid_build_streams` requests are in flight. The list replaces a pending one that was never delivered;
 * an empty new list leaves the pending one alone.
 */
AFuture<PassResult> runPass(PassOptions options, Diary& diary);

/**
 * @brief The tail of the next dump: the pending list rendered through `prompts/page_lists.md`, or an empty tail
 *       when nothing waits.
 * @details
 * Takes the list out of the state (it stops being pending) and journals `pages.list_delivered` — the handover, not
 * the model's answer. The caller passes the tail to {@link util::diarySaveEntries}, which journals
 * `pages.list_acted` after the dump is saved.
 */
struct DumpTail {
    AString prompt;               ///< the rendered tail; empty when there is no list.
    AStringVector listedTitles;   ///< the grown titles and candidate names the tail asks about.
};

DumpTail takeDumpTail(Diary& diary);

/**
 * @brief Renders the tail from the list (the same text {@link takeDumpTail} produces); public for tests.
 */
AString renderListTail(const PendingList& list);

/**
 * @brief The unix date of an entry, from its note name (`YYYY-MM-DD HH-MM-SS …`) or its id (unix seconds);
 *       nullopt when neither carries a date.
 */
AOptional<std::int64_t> entryDateUnix(const Diary::EntryEx& entry);

/**
 * @brief The mechanical about-subject check of a draft: whole-word counts of the subject's own names (its title
 *       and aliases) against every other page's titles and aliases, all folded the way the app folds names.
 * @details
 * Another page's name outnumbering the subject's own, or occurring more than {@link ABOUT_OTHER_NAME_MAX} times,
 * means the draft is about somebody else - a wrong page is worse than no page, and a page that swallowed a
 * stranger once cost a person his own page. One- and two-letter names ({@link ABOUT_NAME_MIN_CODEPOINTS}) never
 * count: too short to mean anybody.
 *
 * @return the rejection reason, nullopt when the draft passed.
 */
AOptional<AString> aboutRejectReason(AStringView note,
                                     const AStringVector& subjectNames,
                                     const AVector<Pages::Page>& otherPages);

/**
 * @brief The model check's verdict over the draft: is this page mainly about the subject of the title?
 * @details
 * The answer is the one JSON object `prompts/page_about_check` asks for, {"about": true|false}. The question is
 * whether, not whom: a first-person draft often never names its subject, and the judge describing the person by
 * their role is still a page about the subject. true accepts; false rejects; an answer that names a different
 * existing page rejects; an answer naming the subject or a role accepts; an answer that does not parse rejects.
 */
struct AboutVerdict {
    bool accepted = false;          ///< the draft may become the page.
    bool unparsable = false;        ///< the answer could not be parsed at all (the `model-unparsable` reason).
    AOptional<AString> name;        ///< when the judge answered with a name instead of the boolean.
};

/**
 * @brief Runs the model check's answer through the verdict rules above.
 */
AboutVerdict aboutCheckVerdict(AStringView answer,
                               const AString& title,
                               const AStringVector& subjectNames,
                               const AVector<Pages::Page>& otherPages);

}   // namespace page_lifecycle
