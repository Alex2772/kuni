//
// MaintenanceLog: the JSONL journal of the nightly maintenance work (logs/maintenance.jsonl). See MaintenanceLog.h.
//

#include "MaintenanceLog.h"

#include <AUI/Logging/ALogger.h>
#include <AUI/Util/kAUI.h>

#include <chrono>
#include <cstdio>
#include <mutex>

namespace maintenance_log {

namespace {

constexpr auto LOG_TAG = "maintenance";

std::mutex gMutex;
bool gEnabled = false;
APath gFile;
bool gWarnedOnce = false;   // the file that cannot be written is reported once per process, not per line

/**
 * @brief UTC now, ISO 8601 with milliseconds.
 */
AString utcTimestamp() {
    const auto now = std::chrono::system_clock::now();
    const auto day = std::chrono::floor<std::chrono::days>(now);
    const std::chrono::year_month_day ymd { day };
    const std::chrono::hh_mm_ss hms { std::chrono::duration_cast<std::chrono::milliseconds>(now - day) };
    return "{}-{:02d}-{:02d}T{:02d}:{:02d}:{:02d}.{:03d}Z"_format(
        int(ymd.year()),
        unsigned(ymd.month()),
        unsigned(ymd.day()),
        hms.hours().count(),
        hms.minutes().count(),
        hms.seconds().count(),
        static_cast<int>(hms.subseconds().count()));
}

/**
 * @brief The session id of a run starting now: local time, `20261211-024012`.
 */
AString sessionId() {
    // std::localtime is not thread-safe; the journal mutex makes it one call at a time
    const auto t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    const auto local = [&] {
        std::unique_lock lock(gMutex);
        return *std::localtime(&t);
    }();
    return "{:04d}{:02d}{:02d}-{:02d}{:02d}{:02d}"_format(
        local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec);
}

/**
 * @brief The `key=value` rendering of one set field, for the logger mirror.
 */
AString mirrorValue(const AJson& value) {
    if (auto s = value.asStringOpt()) {
        return *s;
    }
    if (auto b = value.asBoolOpt()) {
        return *b ? "true" : "false";
    }
    if (auto list = value.asArrayOpt()) {
        AStringVector items;
        for (const auto& item : *list) {
            items << mirrorValue(item);
        }
        return items.join(",");
    }
    return AJson::toString(value);
}

/**
 * @brief The line as bytes: terminated by \n, ready to append.
 */
AString serializeLine(const AJson& line) { return AJson::toString(line) + "\n"; }

void appendToFile(const AString& bytes) {
    try {
        gFile.parent().makeDirs();
        AFileOutputStream(gFile, true) << bytes;
    } catch (const AException& e) {
        if (!gWarnedOnce) {
            gWarnedOnce = true;
            ALogger::warn(LOG_TAG) << "the journal is not writable (" << gFile << "): " << e.getMessage() << " — the runs carry on without it";
        }
    }
}

// `emit` is an AUI macro (#define emit (*this) in AObject.h), so the writer is named journal
void journal(const Session& session, AStringView event, const Fields& fields) {
    AJson::Object line;
    line.emplace_back("ts", AJson(utcTimestamp()));
    line.emplace_back("session", AJson(session.id));
    line.emplace_back("trigger", AJson(session.trigger));
    line.emplace_back("event", AJson(AString(event)));

    AJson payload = fields.toJson();
    AString mirror = AString(event);
    for (const auto& [key, value] : payload.asObject()) {
        line.emplace_back(key, value);
        mirror += " {}={}"_format(key, mirrorValue(value));
    }
    ALogger::info(LOG_TAG) << mirror;

    std::unique_lock lock(gMutex);
    if (!gEnabled) {
        return;
    }
    appendToFile(serializeLine(AJson(std::move(line))));
}

}   // namespace

AJson Fields::toJson() const {
    AJson::Object o;
    auto put = [&](AStringView key, const auto& value) {
        if (value.hasValue()) {
            o.emplace_back(AString(key), AJson(*value));
        }
    };
    auto putList = [&](AStringView key, const AOptional<AStringVector>& value) {
        if (!value.hasValue()) {
            return;
        }
        AJson::Array list;
        for (const auto& item : *value) {
            list.emplace_back(AJson(item));
        }
        o.emplace_back(AString(key), AJson(std::move(list)));
    };
    put("level", level);
    put("id", id);
    put("outcome", outcome);
    put("reason", reason);
    put("attempts", attempts);
    put("built", built);
    put("failed", failed);
    put("failed_transport", failedTransport);
    put("failed_format", failedFormat);
    put("pending_updates", pendingUpdates);
    put("given_up", givenUp);
    put("kept", kept);
    put("digests", digests);
    put("levels", levels);
    put("entries_used", entriesUsed);
    put("entries_skipped", entriesSkipped);
    put("entries_empty", entriesEmpty);
    put("clusters", clusters);
    put("entries", entries);
    put("title", title);
    put("created", created);
    put("entries_linked", entriesLinked);
    put("body_before", bodyBefore);
    put("body_after", bodyAfter);
    putList("dropped_aliases", droppedAliases);
    put("pages_created", pagesCreated);
    put("pages_updated", pagesUpdated);
    put("pieces_rejected", piecesRejected);
    put("links_retried", linksRetried);
    put("links_model", linksModel);
    put("links_code", linksCode);
    put("links_repaired", linksRepaired);
    put("title_fallback", titleFallback);
    put("applied", applied);
    put("mode", mode);
    put("scanned_entries", scannedEntries);
    put("changed_entries", changedEntries);
    put("links_entries", linksEntries);
    put("scanned_pages", scannedPages);
    put("changed_pages", changedPages);
    put("links_pages", linksPages);
    put("stopped_by", stoppedBy);
    put("stage", stage);
    put("what", what);
    put("error", error);
    put("sleep_minutes", sleepMinutes);
    put("slept_minutes", sleptMinutes);
    put("extended_minutes", extendedMinutes);
    put("waited_minutes", waitedMinutes);
    put("entries_scanned", entriesScanned);
    put("extraction_failures", extractionFailures);
    put("entries_left", entriesLeft);
    put("entries_given_up", entriesGivenUp);
    put("orphans_dropped", orphansDropped);
    putList("created_titles", createdTitles);
    putList("grown_titles", grownTitles);
    putList("candidates_titles", candidatesTitles);
    putList("written_titles", writtenTitles);
    putList("not_written_titles", notWrittenTitles);
    put("tool", tool);
    put("tool_calls", toolCalls);
    put("tokens", tokens);
    put("accepted", accepted);
    put("rejected", rejected);
    put("citations_written", citationsWritten);
    put("organizer_stopped_by", organizerStoppedBy);
    put("organizer_completed", organizerCompleted);
    put("seconds", seconds);
    return AJson(std::move(o));
}

void enable(APath file) {
    std::unique_lock lock(gMutex);
    gFile = std::move(file);
    gEnabled = true;
    gWarnedOnce = false;
}

void disable() {
    std::unique_lock lock(gMutex);
    gEnabled = false;
}

Session begin(AStringView trigger) {
    Session session { .id = sessionId(), .trigger = AString(trigger) };
    journal(session, "session.begin", {});
    return session;
}

void log(const Session& session, AStringView event, Fields fields) { journal(session, event, fields); }

void end(const Session& session, Fields fields) { journal(session, "session.end", std::move(fields)); }

}   // namespace maintenance_log
