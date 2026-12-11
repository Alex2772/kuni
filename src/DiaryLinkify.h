#pragma once

#include "MaintenanceLog.h"

#include <AUI/Common/AString.h>
#include <AUI/Common/AStringVector.h>
#include <AUI/Common/AVector.h>
#include <AUI/IO/APath.h>

#include <cstddef>
#include <utility>

/**
 * @brief `kuni diary-linkify`: the mechanical migration of the notes that already exist to the code-added linking
 *       the save path performs (see page_tools::normalizeLinks and page_tools::linkifyPageTitles).
 * @details
 * The save path links every occurrence of an existing page's title when a piece is written (aliases behind
 * `misc.linkify_page_aliases`); the notes written before that rule stayed unlinked. This command runs the same two
 * functions over the vault, in place. The notes' own headers stay byte for byte — the frontmatter (a legacy one-line
 * JSON header included), a digest's title heading and its `## Sources` section, a page's `# <title>` line — only the
 * prose is rewritten, and the newline style survives (the transform never touches a `\r`).
 *
 * Entries are the default scope; `--digests` adds the text part of the digest notes and `--pages` the page bodies
 * below their header lines. Dry run by default: the run reports and writes nothing until `--apply` is given.
 * Idempotent: a second `--apply` changes nothing.
 *
 * // Alex2772 (11 Dec 2026): the one deliberate exception to "diary entries are append-or-delete; never edit an
 * entry in place". The linkify is mechanical — it wraps the names the notes already carry into `[[]]` and changes
 * no word — so it cannot drift the facts the way an LLM rewrite of memory does; documented in AGENTS.md.
 */
namespace diary_linkify {

struct Options {
    /**
     * @brief Directory of the diary vault (the working directory's `data/diary`).
     */
    APath diaryDir;

    /**
     * @brief Also process the text part of the digest notes (`digests/`, between the title heading and `## Sources`).
     */
    bool digests = false;

    /**
     * @brief Also process the page bodies below their header lines (`pages/`).
     */
    bool pages = false;

    /**
     * @brief Write the changes; without it the run only reports (dry run).
     */
    bool apply = false;

    /**
     * @brief Also wrap unambiguous aliases (`[[<title>|<alias>]]`), not only titles: the `--with-aliases` flag, for
     *       measuring that mode for one run. The standing choice is the config knob `misc.linkify_page_aliases`,
     *       which the command reads on top of this flag.
     */
    bool linkAliases = false;

    /**
     * @brief The maintenance journal session of the run (`kuni diary-linkify` passes its `cli` session here).
     *       Without one the `linkify.done` event goes out with an empty session and `trigger = "diary-linkify"`.
     */
    AOptional<maintenance_log::Session> session;
};

/**
 * @brief Per-page counters of a run: the links added, and the declension forms the exact matching misses.
 */
struct PageStat {
    AString title;

    AStringVector aliases;

    /**
     * @brief Links pointing at this page that the run adds (`[[Title]]` or `[[Title|alias]]` insertions).
     */
    std::size_t links = 0;

    /**
     * @brief Occurrences of a declension form of the title or an alias: a word that starts with the name minus its
     *       last one or two letters (a stem of at least 3 codepoints) and is not the name itself. Words standing
     *       inside an existing `[[…]]` are not counted (already linked, nothing is missed there). Case-sensitive,
     *       exactly like the exact matching it measures.
     */
    std::size_t declensions = 0;

    /**
     * @brief The most frequent declension forms with their counts, most frequent first, at most five.
     */
    AVector<std::pair<AString, std::size_t>> topForms;
};

struct Report {
    /**
     * @brief The mode the run ran in: true when aliases were wrapped too — `--with-aliases`, or the standing
     *       `misc.linkify_page_aliases` knob.
     */
    bool linkAliases = false;

    /**
     * @brief Entry notes (the vault root): scanned and changed. "Changed" is what `--apply` would write.
     */
    std::size_t scanned = 0;
    std::size_t changed = 0;

    /**
     * @brief Digest notes (`--digests`): scanned and changed.
     */
    std::size_t scannedDigests = 0;
    std::size_t changedDigests = 0;

    /**
     * @brief Page notes (`--pages`): scanned and changed.
     */
    std::size_t scannedPages = 0;
    std::size_t changedPages = 0;

    /**
     * @brief Links to add in total, over all scopes.
     */
    std::size_t links = 0;

    /**
     * @brief The same links broken out per scope (`links` is their sum), for the maintenance journal.
     */
    std::size_t linksEntries = 0;
    std::size_t linksDigests = 0;
    std::size_t linksPages = 0;

    /**
     * @brief Per-page counters, in the pages-folder order.
     */
    AVector<PageStat> pageStats;
};

Report run(const Options& options);

}   // namespace diary_linkify
