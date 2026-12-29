#include "App.h"
#include "DiaryLinkify.h"
#include "DiaryOrganizer.h"
#include "IPlugin.h"
#include "MaintenanceLog.h"
#include "PageLifecycle.h"
#include "PyramidBuild.h"

#include "tools/diary_overview.h"
#include "tools/diary_grep.h"
#include "tools/diary_search.h"
#include "tools/diary_find_pages.h"
#include "tools/proxy_tool_set.h"
#include "tools/sleep.h"

#include <AUI/Common/AByteBuffer.h>
#include <AUI/IO/AFileInputStream.h>

using namespace std::chrono_literals;

namespace {

constexpr auto LOG_TAG = "main";

AEventLoop gEventLoop;
}   // namespace

AArc<IPlugin> __attribute__((weak)) kuni_private_plugin_init(App& app) {
    // this is a mechanism allowing to non-intrusively modify kuni's kernel code without affecting kernel's code itself.
    // this allows you to easily sync with mainline public kuni kernel code while making exclusive features.
    //
    // usage:
    // 1. create a kuni-private dir alongside kuni/ repo:
    // - kuni/
    // - kuni-private/
    //
    // 2. in that dir, create a CMakeLists.txt with the following contents:
    //
    // file(GLOB_RECURSE SRCS src/*.cpp)
    // target_sources(kuni PRIVATE ${SRCS})
    // target_include_directories(kuni PRIVATE src)
    //
    // 3. create kuni-private/src/plugin.cpp:
    // #include <App.h>
    // class KuniPrivatePlugin: public IPlugin {
    // public:
    //    KuniPrivate(App& app) {
    //      // do whatever shit you want here
    //    }
    // };
    // AArc<IPlugin> kuni_private_plugin_init(App& app) {
    //    return _new<KuniPrivatePlugin>(app);
    // }
    //

    // this function is a weak stub, i.e., an external cpp defining this function will override implementation.
    return nullptr;
}

/**
 * @brief "database-query" mode: prints diary entries (md files) related to the query to stdout and exits.
 * @details
 * Read-only: usage counters and scores of the entries are not touched. Intended for external tools (i.e., Claude Code)
 * to look into kuni's diary.
 */
static int databaseQuery(const AString& query) {
    IEventLoop::Handle h(&gEventLoop);
    try {
        auto openAI = _new<OpenAIChatImpl>();
        Diary diary(Diary::Init { .diaryDir = "data/diary", .openAI = _<IOpenAIChat>(openAI) });
        auto future = diary.query(query, {});
        while (!future.hasResult()) {
            gEventLoop.iteration();
        }
        auto entries = *future;
        if (entries.empty()) {
            std::cout << "No data was found\n";
            return 0;
        }
        for (const auto& e : entries) {
            std::cout << "===== " << Diary::displayName(*e.entry) << " (relatedness=" << e.relatedness << ") =====\n"
                      << e.entry->freeformBody.toStdString() << "\n\n";
        }
        return 0;
    } catch (const AException& e) {
        std::cerr << "database-query failed: " << e.getMessage().toStdString() << std::endl;
        return 1;
    }
}

/**
 * @brief Re-embeds the entries whose legacy embeddings the migration dropped (the cleaned ones), so the diary is
 *        query-ready when the command ends.
 * @details
 * Without this step the first query after the migration embeds such entries one by one through the lazy path
 * (measured on a rehearsal: 1,352 entries took 365 seconds). Runs the event loop while the requests are in flight,
 * as databaseQuery does. A per-entry failure is not fatal: the entry is retried by the first query, as the lazy
 * path does.
 */
static Diary::EmbedMissingResult embedCleanedEntries(const AVector<AString>& ids) {
    IEventLoop::Handle h(&gEventLoop);
    auto openAI = _new<OpenAIChatImpl>();
    Diary diary(Diary::Init { .diaryDir = "data/diary", .openAI = _<IOpenAIChat>(openAI) });
    auto future = diary.embedMissing(ids);
    while (!future.hasResult()) {
        gEventLoop.iteration();
    }
    return *future;
}

/**
 * @brief "diary-migrate" mode: converts a legacy diary directory (<unix-seconds>.md, one-line JSON headers) in place.
 * @details
 * Each legacy entry gets the block-YAML header, its embedding moved into the sidecar store (stamped with the
 * fingerprint of the migrated text) and a new `YYYY-MM-DD HH-MM-SS <title>.md` name built from `--titles <json>` (a
 * flat `{"<id>": "<title>"}` object; the same object as a file with `--titles-file <path>`, for a diary too large
 * for one command-line argument), else from the first line of its body. Leaked tool-call markup is cleaned from the
 * body; a cleaned entry loses its legacy embedding (it was computed over the dirty text), and the entries that lost
 * theirs this way are re-embedded right away, so the diary is query-ready when the command ends. `--no-embed` skips
 * that step (for a machine without the embedding endpoint): the cleaned entries are then re-embedded lazily by the
 * first query, as before. After the conversion the sidecar records of the old format (written by an older binary,
 * before the records carried a fingerprint of their input) are adopted without any embedding request: the records
 * whose note has not changed since the record was written are stamped with the fingerprint of the note's current
 * text, the rest are left for the first query to re-embed. Idempotent and safe to re-run.
 */
static int diaryMigrateCmd(AStringVector args) {
    AOptional<AString> titlesJson;
    bool dryRun = false;
    bool noEmbed = false;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--titles" && i + 1 < args.size()) {
            titlesJson = args[++i];
        } else if (args[i] == "--titles-file" && i + 1 < args.size()) {
            titlesJson = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(args[++i])));
        } else if (args[i] == "--dry-run") {
            dryRun = true;
        } else if (args[i] == "--no-embed") {
            noEmbed = true;
        } else {
            std::cerr << "unknown option: " << args[i].toStdString() << "\n"
                      << "usage: kuni diary-migrate [--titles <json> | --titles-file <path>] [--dry-run] [--no-embed]"
                      << std::endl;
            return 2;
        }
    }
    try {
        const auto result = Diary::diaryMigrate("data/diary", titlesJson, dryRun);
        Diary::EmbedMissingResult embeddings;
        if (!dryRun && !noEmbed && !result.cleanedEntryIds.empty()) {
            try {
                embeddings = embedCleanedEntries(result.cleanedEntryIds);
            } catch (const AException& e) {
                // the migration itself is done; the cleaned entries stay for the first query, as they would with
                // --no-embed
                std::cerr << "re-embedding failed: " << e.getMessage().toStdString() << std::endl;
                embeddings.failed = result.cleanedEntryIds.size();
            }
        }
        AString summary = "{}{} entr{}"_format(dryRun ? "would migrate " : "migrated ", result.migrated,
                                               result.migrated == 1 ? "y" : "ies");
        if (!dryRun && result.stampedRecords > 0) {
            // the adoption of the pre-fingerprint records: no embedding request was made for them
            summary += ", stamped {} record{}"_format(result.stampedRecords, result.stampedRecords == 1 ? "" : "s");
        }
        if (!dryRun && !result.cleanedEntryIds.empty()) {
            summary += ", cleaned {}"_format(result.cleanedEntryIds.size());
            if (!noEmbed) {
                summary += ", re-embedded {}"_format(embeddings.embedded);
                if (embeddings.failed > 0) {
                    summary += " ({} left for the first query)"_format(embeddings.failed);
                }
            }
        }
        std::cout << summary << "\n";
        return 0;
    } catch (const AException& e) {
        std::cerr << "diary-migrate failed: " << e.getMessage().toStdString() << std::endl;
        return 1;
    }
}

/**
 * @brief "diary-embed" mode: rebuilds the embedding sidecar store — embeds every entry, digest and page that has
 *       no current record ({@link EmbeddingStore::isCurrent}: a record is missing, unreadable, or was computed
 *       over an older text of the note).
 * @details
 * The store is a rebuildable cache; this command is the rebuild. The migration re-embeds only the entries it
 * cleaned in that run, and the lazy path embeds a note only when a query touches it — after a mass invalidation
 * (the migration of an old-format store whose notes changed since, a switch of the embedding model) the first
 * query would otherwise pay for tens of thousands of embeddings at once. Entries go through the same {@link
 * Diary::embedMissing} the migration runs for its cleaned entries; digests through {@link
 * Diary::embedMissingDigests}; at most 4 requests are in flight (the shared gate). Writes only the embedding
 * sidecar: the notes of the vault are rewritten byte for byte (what a save does), digest notes are not touched.
 * Failed requests are counted, not retried — a second run picks them up. `--dry-run` scans and reports, sends
 * nothing. `--entries` / `--digests` / `--pages` restrict the kinds; `--all` and the default (no flag) mean all three.
 * `--diary <path>` names the diary directory (the application's working directory is not always the diary's); the
 * default is `data/diary` next to the config of the working directory. `--in-flight <n>` narrows how many embedding
 * requests run at once (at most 4): on a host where a large generative model lives next to the embedding model,
 * four in flight make the server swap the models for every request, and one at a time is faster.
 */
static int diaryEmbedCmd(AStringVector args) {
    bool dryRun = false;
    bool doEntries = false;
    bool doDigests = false;
    bool doPages = false;
    AOptional<AString> diaryDir;
    int inFlight = 0;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--dry-run") {
            dryRun = true;
        } else if (args[i] == "--entries") {
            doEntries = true;
        } else if (args[i] == "--digests") {
            doDigests = true;
        } else if (args[i] == "--pages") {
            doPages = true;
        } else if (args[i] == "--all") {
            doEntries = true;
            doDigests = true;
            doPages = true;
        } else if (args[i] == "--diary" && i + 1 < args.size()) {
            diaryDir = args[++i];
        } else if (args[i] == "--in-flight" && i + 1 < args.size()) {
            inFlight = args[++i].toInt().valueOr(0);
        } else {
            std::cerr
                << "unknown option: " << args[i].toStdString() << "\n"
                << "usage: kuni diary-embed [--dry-run] [--entries|--digests|--pages|--all]"
                   " [--diary <path>] [--in-flight <n>]"
                << std::endl;
            return 2;
        }
    }
    if (!doEntries && !doDigests && !doPages) {
        doEntries = true;
        doDigests = true;
        doPages = true;
    }
    if (inFlight < 0) {
        std::cerr << "--in-flight must be a positive number" << std::endl;
        return 2;
    }
    // 0 means the default; anything above the cap narrows back down to it
    const auto inFlightLimit =
      inFlight == 0 ? Diary::MAX_LAZY_EMBEDDINGS_IN_FLIGHT
                    : std::min<std::size_t>(inFlight, Diary::MAX_LAZY_EMBEDDINGS_IN_FLIGHT);
    IEventLoop::Handle h(&gEventLoop);
    try {
        auto openAI = _new<OpenAIChatImpl>();
        Diary diary(Diary::Init {
          .diaryDir = diaryDir.valueOr("data/diary"),
          .openAI = _<IOpenAIChat>(openAI),
          .maxEmbeddingsInFlight = inFlightLimit,
        });

        const auto missing = diary.findEmbeddingsMissing(doEntries, doDigests, doPages);
        AString scanned;
        if (doEntries) {
            scanned += "{} entr{} ({} current)"_format(missing.scannedEntries,
                                                       missing.scannedEntries == 1 ? "y" : "ies",
                                                       missing.currentEntries);
        }
        if (doEntries && doDigests) {
            scanned += " and ";
        }
        if (doDigests) {
            scanned += "{} digest{} ({} current)"_format(missing.scannedDigests,
                                                         missing.scannedDigests == 1 ? "" : "s",
                                                         missing.currentDigests);
        }
        if (doPages) {
            if (!scanned.empty()) {
                scanned += " and ";
            }
            scanned += "{} page{} ({} current)"_format(
                missing.scannedPages, missing.scannedPages == 1 ? "" : "s", missing.currentPages);
        }
        const auto toEmbed = missing.entryIds.size() + missing.digests.size() + missing.scannedPages - missing.currentPages;
        const auto inFlightLimit =
          inFlight == 0 ? Diary::MAX_LAZY_EMBEDDINGS_IN_FLIGHT
                        : std::min<std::size_t>(inFlight, Diary::MAX_LAZY_EMBEDDINGS_IN_FLIGHT);
        std::cout << "diary-embed: scanned " << scanned << "; in-flight " << inFlightLimit << "\n";
        if (dryRun) {
            std::cout << "diary-embed (dry run): would embed " << toEmbed << ", nothing sent\n";
            return 0;
        }
        if (toEmbed == 0) {
            std::cout << "diary-embed: nothing to embed\n";
            return 0;
        }

        Diary::EmbedMissingResult result;
        if (!missing.entryIds.empty()) {
            auto future = diary.embedMissing(missing.entryIds);
            while (!future.hasResult()) {
                gEventLoop.iteration();
            }
            const auto r = *future;
            result.embedded += r.embedded;
            result.failed += r.failed;
        }
        if (!missing.digests.empty()) {
            auto future = diary.embedMissingDigests(std::move(missing.digests));
            while (!future.hasResult()) {
                gEventLoop.iteration();
            }
            const auto r = *future;
            result.embedded += r.embedded;
            result.failed += r.failed;
        }
        if (missing.scannedPages != missing.currentPages) {
            auto future = diary.warmPageVectors();
            while (!future.hasResult()) {
                gEventLoop.iteration();
            }
            const auto r = *future;
            result.embedded += r.embedded;
            result.failed += r.failed;
        }

        AString summary = "diary-embed: embedded {}, failed {}"_format(result.embedded, result.failed);
        if (result.failed > 0) {
            summary += " (a second run picks the failed ones up)";
        }
        std::cout << summary << "\n";
        return result.failed > 0 && result.embedded == 0 ? 1 : 0;
    } catch (const AException& e) {
        std::cerr << "diary-embed failed: " << e.getMessage().toStdString() << std::endl;
        return 1;
    }
}

/**
 * @brief "pyramid-build" mode: the binary builds its own digest pyramid over the diary of the working directory.
 * @details
 * Level 1 from clusters of entries, level n+1 from clusters of the level-n digests (see PyramidBuild.h). Resumable:
 * a digest whose note already exists in the output folder is kept, not rebuilt, so an interrupted run continues.
 * Never touches entries or pages: it writes only into the digests folder and the embedding sidecar store.
 * `--digests-dir` redirects the output (a rehearsal builds into a scratch folder), `--hours` caps the summed
 * request time, `--limit` bounds the digests built this run (a smoke run), `--dry-run` clusters and reports
 * without calling the model. `--llm` and `--model` override the chat endpoint of this run only (the config is
 * never written, the configured bearer key stays), `--abort-after` stops launching new digests once that many
 * digests in a row have failed (a run left unattended must not burn the whole budget on an endpoint that went
 * away).
 *
 * `--incremental` runs instead what one sleep consolidates (pyramid::buildIncremental): only what the existing
 * digests do not cover yet, always to the end, never rewriting an existing digest; `--hours` does not apply — the
 * night has no time budget of its own. A cluster that failed with a content failure three nights running
 * (<diaryDir>/.kuni/pyramid_failed.json) is skipped as given up; `--retry-given-up` retries them once. With
 * `--dry-run` it prints what is due: the uncovered entries, the estimated level-1 digests, which of them are
 * given up, and per level the uncovered digests and whether a roll-up is due.
 */
static int pyramidBuildCmd(AStringVector args) {
    bool dryRun = false;
    bool incremental = false;
    bool retryGivenUp = false;
    int limit = 0;
    double hours = 0.0;
    AOptional<AString> digestsDir;
    AOptional<AString> llmBaseUrl;
    AOptional<AString> model;
    // three dead requests in a row means nine dead requests (every digest burns MAX_ATTEMPTS first): a transient
    // hiccup survives this, a gone endpoint does not burn the whole budget. Rejected answers never stop the run:
    // indigestible clusters are given up by the cache instead.
    constexpr int DEFAULT_ABORT_AFTER = 3;
    int abortAfter = DEFAULT_ABORT_AFTER;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--dry-run") {
            dryRun = true;
        } else if (args[i] == "--incremental") {
            incremental = true;
        } else if (args[i] == "--retry-given-up") {
            retryGivenUp = true;
        } else if (args[i] == "--limit" && i + 1 < args.size()) {
            limit = static_cast<int>(args[++i].toUInt().valueOr(0));
        } else if (args[i] == "--hours" && i + 1 < args.size()) {
            hours = args[++i].toDouble().valueOr(0.0);
        } else if (args[i] == "--digests-dir" && i + 1 < args.size()) {
            digestsDir = args[++i];
        } else if (args[i] == "--llm" && i + 1 < args.size()) {
            llmBaseUrl = args[++i];
        } else if (args[i] == "--model" && i + 1 < args.size()) {
            model = args[++i];
        } else if (args[i] == "--abort-after" && i + 1 < args.size()) {
            abortAfter = static_cast<int>(args[++i].toUInt().valueOr(0));
        } else {
            std::cerr << "unknown option: " << args[i].toStdString() << "\n"
                      << "usage: kuni pyramid-build [--incremental] [--dry-run] [--limit <n>] [--hours <h>]\n"
                         "                          [--digests-dir <path>] [--llm <base url>] [--model <model>]\n"
                         "                          [--abort-after <n>] [--retry-given-up]"
                      << std::endl;
            return 2;
        }
    }
    IEventLoop::Handle h(&gEventLoop);
    const auto session = maintenance_log::begin("cli");
    const auto startedAt = std::chrono::steady_clock::now();
    const auto journalSeconds = [&] {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - startedAt).count();
    };
    try {
        auto openAI = _new<OpenAIChatImpl>();
        pyramid::BuildOptions options {
          .diaryDir = "data/diary",
          .digestsDir = digestsDir.valueOr(""),
          .openAI = _<IOpenAIChat>(openAI),
          .llmOverride = (llmBaseUrl || model) ? AOptional<EndpointAndModel> { EndpointAndModel {
              .endpoint = { .baseUrl = llmBaseUrl.valueOr(config().llmDiary.endpoint.baseUrl) },
              .model = model.valueOr(config().llmDiary.model),
          } }
                                               : AOptional<EndpointAndModel> {},
          .limit = limit,
          // the incremental build has no time budget of its own (it runs next to the sleep for as long as it takes)
          .budgetSeconds = incremental ? 0.0 : hours * 3600.0,
          .abortAfter = abortAfter,
          .dryRun = dryRun,
          .retryGivenUp = retryGivenUp,
        };
        Diary diary(Diary::Init { .diaryDir = "data/diary", .openAI = _<IOpenAIChat>(openAI) });
        // the effective values of this run (the key is never printed)
        const auto llm = pyramid::effectiveLlm(options);
        std::cout << "pyramid-build: " << (incremental ? "incremental, " : "") << "endpoint "
                  << llm.endpoint.baseUrl.toStdString() << ", model " << llm.model.toStdString() << ", streams "
                  << config().pyramidBuildStreams << ", abort-after " << options.abortAfter << "\n";
        options.session = session;
        auto future = incremental ? pyramid::buildIncremental(options, diary) : pyramid::build(options, diary);
        while (!future.hasResult()) {
            gEventLoop.iteration();
        }
        const auto result = *future;
        if (dryRun && incremental) {
            std::cout << "dry run: {} uncovered entr{}, {} level-1 digest(s) would be built\n"_format(
              result.entriesUsed, result.entriesUsed == 1 ? "y" : "ies", result.estimatedClusters);
            if (result.givenUp > 0) {
                std::cout << "         {} cluster{} would be skipped as given up (--retry-given-up retries "
                             "them once)\n"_format(result.givenUp, result.givenUp == 1 ? "" : "s");
            }
            for (const auto& due : result.dueByLevel) {
                std::cout << "level {}: {} uncovered digest(s), {}{}\n"_format(
                  due.level, due.uncovered, due.rollUpDue ? "roll-up due" : "no roll-up due",
                  due.top ? " (top)" : "");
            }
            maintenance_log::end(session, { .outcome = "done", .seconds = journalSeconds() });
            return 0;
        }
        AString summary = "{} digest{} built over {} level{}"_format(
          result.built, result.built == 1 ? "" : "s", result.levels, result.levels == 1 ? "" : "s");
        if (result.kept > 0) {
            summary += ", {} kept"_format(result.kept);
        }
        if (result.failed > 0) {
            summary += ", {} failed ({} no answer, {} rejected)"_format(result.failed, result.failedTransport,
                                                                        result.failedFormat);
        }
        if (result.givenUp > 0) {
            summary += ", {} given up (--retry-given-up retries)"_format(result.givenUp);
        }
        summary += "; entries used {}, skipped {}"_format(result.entriesUsed, result.entriesSkipped);
        const auto outcome = [&] -> const char* {
            if (result.budgetStopped) {
                summary += "; stopped: budget exhausted (--hours)";
                return "budget";
            }
            if (result.abortedAfterFailures > 0) {
                summary += "; stopped: {} requests in a row got no answer (--abort-after)"_format(
                  result.abortedAfterFailures);
                return "aborted";
            }
            if (result.limitReached) {
                summary += "; stopped: limit reached (--limit)";
                return "limit";
            }
            return "done";
        }();
        std::cout << summary << "\n";
        maintenance_log::end(session, { .outcome = AString(outcome), .seconds = journalSeconds() });
        return 0;
    } catch (const AException& e) {
        maintenance_log::end(session, { .outcome = "failed", .error = e.getMessage(), .seconds = journalSeconds() });
        std::cerr << "pyramid-build failed: " << e.getMessage().toStdString() << std::endl;
        return 1;
    }
}

/**
 * @brief "diary-linkify" mode: the save-time linking applied to the notes that already exist, in place.
 * @details
 * Entries are the default scope; `--pages` adds the page bodies below their header lines (the flags combine).
 * Digests are not a scope: digests are never rewritten — every new digest gets its links when the pyramid builder
 * creates it. Dry run by default: the run reports and writes nothing until
 * `--apply` is given. The linking wraps exact page titles (aliases behind `misc.linkify_page_aliases`;
 * `--with-aliases` measures the alias mode for one run — the report line names the mode the run ran in). The report
 * also carries the declension measurement — per page, the words that start with the page's title or an alias minus
 * its last one or two letters and are not the name itself: what the exact matching the linking performs misses.
 * Links are made for exact forms only (`Пётр` matches, `Петра` does not); the owner decided against a stem rule
 * (2026-12-11).
 */
static int diaryLinkifyCmd(AStringVector args) {
    diary_linkify::Options options { .diaryDir = "data/diary" };
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--pages") {
            options.pages = true;
        } else if (args[i] == "--with-aliases") {
            options.linkAliases = true;
        } else if (args[i] == "--apply") {
            options.apply = true;
        } else {
            std::cerr << "unknown option: " << args[i].toStdString() << "\n"
                      << "usage: kuni diary-linkify [--pages] [--with-aliases] [--apply]" << std::endl;
            return 2;
        }
    }
    const auto session = maintenance_log::begin("cli");
    const auto startedAt = std::chrono::steady_clock::now();
    try {
        options.session = session;
        const auto report = diary_linkify::run(options);
        std::cout << "mode: {}"_format(report.linkAliases ? "titles + aliases" : "titles only") << "\n";
        std::cout << (options.apply ? "applied" : "dry run: nothing written; pass --apply to write") << "\n";
        const auto verb = options.apply ? "changed" : "would change";
        std::cout << "entries: {} scanned, {} {}"_format(report.scanned, report.changed, verb) << "\n";
        if (options.pages) {
            std::cout << "pages: {} scanned, {} {}"_format(report.scannedPages, report.changedPages, verb) << "\n";
        }
        std::cout << "links to add: {}\n"_format(report.links);

        auto byLinks = report.pageStats;
        std::stable_sort(byLinks.begin(), byLinks.end(),
                         [](const auto& a, const auto& b) { return a.links > b.links; });
        std::cout << "top pages:\n";
        std::size_t shown = 0;
        for (const auto& stat : byLinks) {
            if (stat.links == 0 || shown >= 30) {
                break;
            }
            const auto aliases =
              stat.aliases.empty() ? AString {} : " ({})"_format(stat.aliases.join(", "));
            std::cout << "  {}. [[{}]]{}: {}\n"_format(++shown, stat.title, aliases, stat.links);
        }
        if (shown == 0) {
            std::cout << "  none\n";
        }

        auto byDeclensions = report.pageStats;
        std::stable_sort(byDeclensions.begin(), byDeclensions.end(),
                         [](const auto& a, const auto& b) { return a.declensions > b.declensions; });
        std::cout << "declension top 30 (a word starting with the title/alias minus its last 1-2 letters, at least"
                     " 3 letters long — what the exact matching misses):\n";
        shown = 0;
        for (const auto& stat : byDeclensions) {
            if (stat.declensions == 0 || shown >= 30) {
                break;
            }
            AString forms;
            for (const auto& [form, count] : stat.topForms) {
                if (!forms.empty()) {
                    forms += ", ";
                }
                forms += "{} {}"_format(form, count);
            }
            std::cout << "  {}. {}: {} form(s): {}\n"_format(++shown, stat.title, stat.declensions, forms);
        }
        if (shown == 0) {
            std::cout << "  none\n";
        }
        maintenance_log::end(session,
                             { .outcome = "done",
                               .seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - startedAt)
                                            .count() });
        return 0;
    } catch (const AException& e) {
        maintenance_log::end(session,
                             { .outcome = "failed",
                               .error = e.getMessage(),
                               .seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - startedAt)
                                            .count() });
        std::cerr << "diary-linkify failed: " << e.getMessage().toStdString() << std::endl;
        return 1;
    }
}

/**
 * @brief "pages-pass" mode: one nightly entity pass by hand (the page lifecycle, see PageLifecycle.h): extraction
 *       over the entries the state has not seen, resolution against the pages, page creation for the names that
 *       three or more entries mention, and the grown/candidate list for the next dump. `--dry-run` reports what
 *       would be scanned without model calls, nothing written; `--limit <n>` bounds the entries of this run.
 */
static int pagesPassCmd(AStringVector args) {
    bool dryRun = false;
    int limit = 0;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--dry-run") {
            dryRun = true;
        } else if (args[i] == "--limit" && i + 1 < args.size()) {
            limit = static_cast<int>(args[++i].toUInt().valueOr(0));
        } else {
            std::cerr << "unknown option: " << args[i].toStdString() << "\n"
                      << "usage: kuni pages-pass [--dry-run] [--limit <n>]" << std::endl;
            return 2;
        }
    }
    IEventLoop::Handle h(&gEventLoop);
    const auto session = maintenance_log::begin("cli");
    const auto startedAt = std::chrono::steady_clock::now();
    try {
        auto openAI = _new<OpenAIChatImpl>();
        Diary diary(Diary::Init { .diaryDir = "data/diary", .openAI = _<IOpenAIChat>(openAI) });
        page_lifecycle::PassOptions options { .diaryDir = "data/diary",
                                              .openAI = _<IOpenAIChat>(openAI),
                                              .session = session,
                                              .dryRun = dryRun,
                                              .limit = limit,
                                              .draftWithOrganizer = config().diaryPageOrganizer };
        auto future = page_lifecycle::runPass(std::move(options), diary);
        while (!future.hasResult()) {
            gEventLoop.iteration();
        }
        const auto result = *future;
        if (dryRun) {
            std::cout << "dry run: {} entr{} would be scanned, nothing written\n"_format(
              result.entriesScanned, result.entriesScanned == 1 ? "y" : "ies");
        } else {
            std::cout << "pages-pass: {} entr{} scanned in {} request(s), {} page(s) created"_format(
              result.entriesScanned, result.entriesScanned == 1 ? "y" : "ies", result.requests,
              result.pagesCreated);
            if (!result.createdTitles.empty()) {
                std::cout << " ({})"_format(result.createdTitles.join(", "));
            }
            // the outcome stays done: the failed extractions wait for the next pass, the supervisor reads how
            // many here
            if (result.extractionFailures > 0) {
                std::cout << "; {} extraction(s) failed, {} entr{} left for the next pass"_format(
                  result.extractionFailures, result.entriesLeft, result.entriesLeft == 1 ? "y" : "ies");
            }
            std::cout << "\n";
            if (!result.grownTitles.empty()) {
                std::cout << "grown: {}\n"_format(result.grownTitles.join(", "));
            }
            if (!result.candidatesTitles.empty()) {
                std::cout << "candidates: {}\n"_format(result.candidatesTitles.join(", "));
            }
            if (result.stoppedByFailures) {
                std::cout << "stopped: requests failed in a row; the rest waits for the next pass\n";
            }
        }
        maintenance_log::end(session, { .outcome = result.stoppedByFailures ? AString("aborted") : AString("done"),
                                        .seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                                                  startedAt)
                                                     .count() });
        return 0;
    } catch (const AException& e) {
        maintenance_log::end(session,
                             { .outcome = "failed",
                               .error = e.getMessage(),
                               .seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - startedAt)
                                            .count() });
        std::cerr << "pages-pass failed: " << e.getMessage().toStdString() << std::endl;
        return 1;
    }
}

/**
 * @brief "pages-bootstrap" mode: rebuilds the pages state from the diary without any model call — every entry
 *       becomes scanned, every page starts with its current modification time and a zero count. The migration
 *       step a new instance runs before its first sleep: without it the first sleep would run the entity pass
 *       over the whole diary. `--discover` additionally runs the extraction over all entries and creates the
 *       missing pages, never overwriting a page file (`--limit <n>` and `--abort-after <n>` apply to it);
 *       the entries it could not extract stay unscanned for the nightly pass.
 */
static int pagesBootstrapCmd(AStringVector args) {
    bool dryRun = false;
    bool discover = false;
    int limit = 0;
    int abortAfter = 0;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--dry-run") {
            dryRun = true;
        } else if (args[i] == "--discover") {
            discover = true;
        } else if (args[i] == "--limit" && i + 1 < args.size()) {
            limit = static_cast<int>(args[++i].toUInt().valueOr(0));
        } else if (args[i] == "--abort-after" && i + 1 < args.size()) {
            abortAfter = static_cast<int>(args[++i].toUInt().valueOr(0));
        } else {
            std::cerr << "unknown option: " << args[i].toStdString() << "\n"
                      << "usage: kuni pages-bootstrap [--dry-run] [--discover] [--limit <n>] [--abort-after <n>]"
                      << std::endl;
            return 2;
        }
    }
    IEventLoop::Handle h(&gEventLoop);
    const auto session = maintenance_log::begin("cli");
    const auto startedAt = std::chrono::steady_clock::now();
    try {
        auto openAI = _new<OpenAIChatImpl>();
        Diary diary(Diary::Init { .diaryDir = "data/diary", .openAI = _<IOpenAIChat>(openAI) });
        const auto adopted = page_lifecycle::bootstrap(diary, "data/diary", dryRun);
        std::cout << "pages-bootstrap: {} entr{} adopted, {} page(s) tracked\n"_format(
          adopted.entriesScanned, adopted.entriesScanned == 1 ? "y" : "ies", adopted.pagesTracked);
        if (!discover) {
            std::cout << (dryRun ? "dry run: nothing written; pass --discover to also create the missing pages"
                                 : "state rebuilt; no model calls made")
                      << "\n";
            maintenance_log::end(session,
                                 { .outcome = "done",
                                   .seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                                            startedAt)
                                                  .count() });
            return 0;
        }
        page_lifecycle::PassOptions options { .diaryDir = "data/diary",
                                              .openAI = _<IOpenAIChat>(openAI),
                                              .session = session,
                                              .dryRun = dryRun,
                                              .limit = limit,
                                              .discover = true,
                                              .abortAfter = abortAfter };
        auto future = page_lifecycle::runPass(std::move(options), diary);
        while (!future.hasResult()) {
            gEventLoop.iteration();
        }
        const auto result = *future;
        if (dryRun) {
            std::cout << "dry run: {} entr{} would be scanned, nothing written\n"_format(
              result.entriesScanned, result.entriesScanned == 1 ? "y" : "ies");
        } else {
            std::cout << "discover: {} entr{} scanned in {} request(s), {} page(s) created"_format(
              result.entriesScanned, result.entriesScanned == 1 ? "y" : "ies", result.requests,
              result.pagesCreated);
            if (!result.createdTitles.empty()) {
                std::cout << " ({})"_format(result.createdTitles.join(", "));
            }
            std::cout << "\n";
            if (result.stoppedByFailures) {
                std::cout << "stopped: requests failed in a row; run pages-bootstrap --discover again\n";
            }
        }
        maintenance_log::end(session, { .outcome = result.stoppedByFailures ? AString("aborted") : AString("done"),
                                        .seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                                                  startedAt)
                                                     .count() });
        return 0;
    } catch (const AException& e) {
        maintenance_log::end(session,
                             { .outcome = "failed",
                               .error = e.getMessage(),
                               .seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - startedAt)
                                            .count() });
        std::cerr << "pages-bootstrap failed: " << e.getMessage().toStdString() << std::endl;
        return 1;
    }
}

/**
 * @brief "pages-rebuild" mode: one refresh of the harness-owned pages by hand (see PageLifecycle.h,
 *       refreshPages). A dry run by default: every page it would rebuild is reported and journaled, nothing is
 *       written. `--apply` writes; `--all` covers every harness-owned page (a hand-made page is considered and
 *       skipped with its reason); `--title <t>` names pages (repeatable), and only together with `--force` do
 *       hand-made and hand-edited ones among them get rebuilt. `--evidence` also selects exact excerpts
 *       from lower layers through the diary model.
 */
static int pagesRebuildCmd(AStringVector args) {
    bool apply = false;
    bool all = false;
    bool force = false;
    bool evidence = false;
    AStringVector titles;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--apply") {
            apply = true;
        } else if (args[i] == "--all") {
            all = true;
        } else if (args[i] == "--force") {
            force = true;
        } else if (args[i] == "--evidence") {
            evidence = true;
        } else if (args[i] == "--title" && i + 1 < args.size()) {
            titles << args[++i];
        } else {
            std::cerr << "unknown option: " << args[i].toStdString() << "\n"
                      << "usage: kuni pages-rebuild [--apply] [--all] [--title <t>]... [--force] [--evidence]"
                      << std::endl;
            return 2;
        }
    }
    if (!all && titles.empty()) {
        std::cerr << "nothing to do: pass --all or --title <t>" << std::endl;
        return 2;
    }
    IEventLoop::Handle h(&gEventLoop);
    const auto session = maintenance_log::begin("cli");
    const auto startedAt = std::chrono::steady_clock::now();
    try {
        auto openAI = _new<OpenAIChatImpl>();
        Diary diary(Diary::Init { .diaryDir = "data/diary", .openAI = _<IOpenAIChat>(openAI) });
        page_lifecycle::RefreshOptions options { .diaryDir = "data/diary",
                                                 .apply = apply,
                                                 .all = all,
                                                 .titles = titles,
                                                 .force = force,
                                                 .session = session,
                                                 .openAI = evidence ? _<IOpenAIChat>(openAI) : nullptr };
        auto future = page_lifecycle::refreshPages(std::move(options), diary);
        while (!future.hasResult()) {
            gEventLoop.iteration();
        }
        const auto result = *future;
        if (!result.rebuiltTitles.empty()) {
            std::cout << "rebuilt: " << result.rebuiltTitles.join(", ") << "\n";
        } else if (apply) {
            std::cout << "nothing rebuilt\n";
        }
        if (result.wouldRebuild > 0) {
            std::cout << "dry run: {} page(s) would be rebuilt; pass --apply to write\n"_format(
              result.wouldRebuild);
        }
        std::cout << "pages-rebuild: {} page(s) considered, {} rebuilt, {} would be rebuilt\n"_format(
          result.considered, result.rebuilt, result.wouldRebuild);
        if (evidence) {
            std::cout << "page evidence: {} requests, {} failed, {} deferred\n"_format(
                result.evidenceRequests, result.evidenceFailures, result.evidenceDeferred);
        }
        maintenance_log::end(session,
                             { .outcome = "done",
                               .seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                                         startedAt)
                                            .count() });
        return 0;
    } catch (const AException& e) {
        maintenance_log::end(session,
                             { .outcome = "failed",
                               .error = e.getMessage(),
                               .seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                                         startedAt)
                                            .count() });
        std::cerr << "pages-rebuild failed: " << e.getMessage().toStdString() << std::endl;
        return 1;
    }
}

static int pagesOrganizeCmd(AStringVector args) {
    bool apply = false;
    AStringVector titles;
    AStringVector entries;
    AString focus;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--apply") {
            apply = true;
        } else if (args[i] == "--title" && i + 1 < args.size()) {
            titles << args[++i];
        } else if (args[i] == "--entry" && i + 1 < args.size()) {
            entries << args[++i];
        } else if (args[i] == "--focus" && i + 1 < args.size()) {
            focus = args[++i];
        } else {
            std::cerr << "usage: kuni pages-organize [--apply] [--title <title>]... [--entry <note>]... [--focus <text>]\n";
            return 2;
        }
    }
    IEventLoop::Handle eventLoop(&gEventLoop);
    const auto session = maintenance_log::begin("pages-organize");
    try {
        auto openAI = _new<OpenAIChatImpl>();
        Diary diary(Diary::Init { .diaryDir = "data/diary", .openAI = _<IOpenAIChat>(openAI) });
        auto future = diary_organizer::run(diary, diary_organizer::Options {
          .openAI = openAI, .session = session, .apply = apply, .titles = std::move(titles), .entries = std::move(entries),
          .focus = std::move(focus),
        });
        while (!future.hasResult()) {
            gEventLoop.iteration();
        }
        const auto result = *future;
        std::cout << "pages-organize: {} requests, {} tool calls, {} tokens, {} accepted, {} rejected, "
                     "{} citations written ({})\n"_format(result.requests, result.toolCalls, result.tokens, result.accepted,
                         result.rejected, result.citationsWritten, result.stoppedBy);
        maintenance_log::end(session, { .outcome = result.stoppedBy });
        return result.completed ? 0 : 1;
    } catch (const AException& e) {
        maintenance_log::end(session, { .outcome = "failed", .error = e.getMessage() });
        std::cerr << "pages-organize failed: " << e.getMessage().toStdString() << '\n';
        return 1;
    }
}

AUI_ENTRY {
    config();   // load config
    // the maintenance journal is on in every mode (the app, the proxy, the CLI commands that journal); until a run
    // writes into it, the file does not exist
    maintenance_log::enable();
    if (auto it = std::find(args.begin(), args.end(), "database-query"); it != args.end()) {
        if (++it == args.end()) {
            std::cerr << "usage: kuni database-query \"<query>\"" << std::endl;
            return 2;
        }
        return databaseQuery(*it);
    }
    if (auto it = std::find(args.begin(), args.end(), "diary-migrate"); it != args.end()) {
        return diaryMigrateCmd({ it + 1, args.end() });
    }
    if (auto it = std::find(args.begin(), args.end(), "diary-embed"); it != args.end()) {
        return diaryEmbedCmd({ it + 1, args.end() });
    }
    if (auto it = std::find(args.begin(), args.end(), "pyramid-build"); it != args.end()) {
        return pyramidBuildCmd({ it + 1, args.end() });
    }
    if (auto it = std::find(args.begin(), args.end(), "diary-linkify"); it != args.end()) {
        return diaryLinkifyCmd({ it + 1, args.end() });
    }
    if (auto it = std::find(args.begin(), args.end(), "pages-bootstrap"); it != args.end()) {
        return pagesBootstrapCmd({ it + 1, args.end() });
    }
    if (auto it = std::find(args.begin(), args.end(), "pages-pass"); it != args.end()) {
        return pagesPassCmd({ it + 1, args.end() });
    }
    if (auto it = std::find(args.begin(), args.end(), "pages-rebuild"); it != args.end()) {
        return pagesRebuildCmd({ it + 1, args.end() });
    }
    if (auto it = std::find(args.begin(), args.end(), "pages-organize"); it != args.end()) {
        return pagesOrganizeCmd({ it + 1, args.end() });
    }
    if (args.contains("--debug")) {
        ALogger::info(LOG_TAG) << "--debug mode enabled; service is not running";
        _new<KuniDebugWindow>()->show();
        return 0;
    }

    // Alex2772 (14 Dec 2026): start-up switch for experiment harnesses: skips the drawn hours of `sleep` so the
    // tool waits only for the consolidator. Parsed once here and passed explicitly to both App and the proxy-only
    // instance - never a tool parameter and never a config key.
    const bool skipSyntheticSleep = args.contains("--skip-synthetic-sleep");
    if (skipSyntheticSleep) {
        ALogger::info(LOG_TAG)
            << "--skip-synthetic-sleep enabled: sleep draws no minutes and lasts as long as "
               "consolidation runs";
    }

    using namespace std::chrono_literals;

    AAsyncHolder async;
    _<prometheus::IExporter> prometheus;
    _<TelegramClientImpl> telegram;
    _<App> app;
    _<proxy_server::IProxyServer> proxyServer;
    _<proxy_server::ContextBridge> contextBridge;
    AAsyncHolder pageWarmup;

    if (config().telegramEnabled) {
        telegram = _new<TelegramClientImpl>();
        async << [](_<ITelegramClient> telegram) -> AFuture<> {
            ALogger::info(LOG_TAG) << "Waiting for Telegram network...";
            co_await telegram->waitForConnection();
            switch (config().lockdown) {
                case Config::LockdownMode::NONE: break;
                case Config::LockdownMode::CONTACTS_ONLY:
                    ALogger::info(LOG_TAG) << "Lockdown mode is enabled (config.toml lockdown). Kuni can only chat with her contacts."; break;
                case Config::LockdownMode::PAPIK_ONLY:
                    ALogger::info(LOG_TAG) << "Lockdown mode is enabled (config.toml lockdown). Kuni can only open chat with ID {} (PAPIK_CHAT_ID)."_format(config().papikChatId); break;
            }
        }(telegram);

        AObject::connect(telegram->loggedIn, telegram, [&] {
            auto openAI = _new<OpenAIChatMeasurable>(std::make_unique<OpenAIChatImpl>());
            app = _new<App>(telegram, openAI, App::Options { .skipSyntheticSleep = skipSyntheticSleep });
            if (config().diaryInjectionShortAliases || config().diaryInjectionSemanticPages) {
                pageWarmup << [](_<App> app) -> AFuture<> { co_await app->diary().warmPageVectors(); }(app);
            }
            if (auto plugin = kuni_private_plugin_init(*app)) {
                app->plugins << std::move(plugin);
            }
            async << app->sendNotificationsOnInit();

            if (config().proxyEnabled) {
                auto diary = std::make_shared<Diary>(Diary::Init { .diaryDir = "data/diary", .openAI = openAI });
                proxyServer = proxy_server::init({
                  .upstreamEndpoint = config().llm.endpoint,
                  .port = config().proxyPort,
                  .host = config().proxyHost,
                  .toolsFactory =
                      [diary](IOpenAIChat::Session) {
                          // with Telegram on, the proxy's tool set stays without sleep: any proxy client or a prompt
                          // injection through one must not be able to put the live account to sleep for hours.
                          return tools::proxyToolSet(*diary, std::nullopt);
                      },
                  .diary = diary,
                  .openAI = openAI,
                });
                contextBridge = _new<proxy_server::ContextBridge>(proxy_server::ContextBridge::Config {
                  .endpoint = config().llm.endpoint, .diary = diary });
                AObject::connect(proxyServer->sentRequestToLLM, AUI_SLOT(contextBridge)::collectRequestToLLM);
                app->chatHistoryMessageProcessors << contextBridge;
            }
            prometheus = prometheus::setup(app->metricBreadcumbs(), config().prometheusListen);
            prometheus->registerOpenAI(*openAI);
            prometheus->registerAppBase(*app);
            _new<AThread>([] {
                ALogger::info(LOG_TAG) << "Bot is up and running. Press enter to shutdown gracefully.";
                std::cin.get();
                ALogger::info(LOG_TAG) << "Bot is shutting down. Please give some time to dump remaining context";
                gEventLoop.stop();
            })->start();
        });
    } else {
        auto openAI = _new<OpenAIChatMeasurable>(std::make_unique<OpenAIChatImpl>());
        if (config().proxyEnabled) {
            auto diary = std::make_shared<Diary>(Diary::Init { .diaryDir = "data/diary", .openAI = openAI });
            if (config().diaryInjectionShortAliases || config().diaryInjectionSemanticPages) {
                pageWarmup << [](_<Diary> diary) -> AFuture<> { co_await diary->warmPageVectors(); }(diary);
            }
            proxyServer = proxy_server::init({
              .upstreamEndpoint = config().llm.endpoint,
              .port = config().proxyPort,
              .host = config().proxyHost,
              .toolsFactory =
                  [openAI, diary, skipSyntheticSleep](IOpenAIChat::Session) {
                      // the autonomous instance: no Telegram, no account on the line - it may sleep, and it is
                      // supposed to consolidate its diary by itself. onOffline is a no-op: there is no account.
                      return tools::proxyToolSet(
                          *diary,
                          tools::sleep(
                              [] {},
                              [diary, openAI](const maintenance_log::Session& session) -> AFuture<sleep_consolidation::Outcome> {
                                  co_return co_await sleep_consolidation::consolidateDiary(*diary, openAI, session);
                              },
                              &sleep_consolidation::asyncSleeper,
                              { .skipSyntheticSleep = skipSyntheticSleep }));
                  },
              .diary = diary,
              .openAI = openAI,
            });
            contextBridge = _new<proxy_server::ContextBridge>(proxy_server::ContextBridge::Config { .endpoint = config().llm.endpoint, .diary = diary });
            AObject::connect(proxyServer->sentRequestToLLM, AUI_SLOT(contextBridge)::collectRequestToLLM);
            ALogger::info(LOG_TAG) << "Proxy server started standalone (No Telegram)!";
        }
        
        auto dummyBreadcrumbs = _new<MetricsBreadcumbs>();
        prometheus = prometheus::setup(dummyBreadcrumbs, config().prometheusListen);
        prometheus->registerOpenAI(*openAI);
        _new<AThread>([] {
            ALogger::info(LOG_TAG) << "Bot is up and running. Press enter to shutdown gracefully.";
            std::cin.get();
            ALogger::info(LOG_TAG) << "Bot is shutting down. Please give some time to dump remaining context";
            gEventLoop.stop();
        })->start();
    }

    IEventLoop::Handle h(&gEventLoop);
    gEventLoop.loop();

    if (app) {
        async << app->diaryDumpMessages();
    }
    if (contextBridge) { async << contextBridge->collectAndSaveSessionsNotNewerThan(std::chrono::system_clock::now()); }

    while (!async.empty()) { gEventLoop.iteration(); }
    return 0;
}
