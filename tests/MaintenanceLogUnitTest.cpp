//
// Offline tests of the maintenance journal (logs/maintenance.jsonl): every line parses back as JSON with the
// mandatory keys, the field types survive, concurrent writers do not tear lines, an unwritable file is survived,
// and the events outside a maintenance run carry the dump trigger.
//

#include <MaintenanceLog.h>

#include "common.h"

#include <gtest/gtest.h>

#include <thread>

namespace {

using JournalGuard = MaintenanceJournalGuard;

/**
 * @brief The journal lines as parsed JSON objects, in order.
 */
auto readLines(const APath& file) {
    return readMaintenanceJournal(file);
}

}   // namespace

// Every line parses as JSON and carries ts (UTC, ISO 8601, with milliseconds), session, trigger and event; the
// fields survive with their types (bools are bools, numbers are numbers, strings are strings).
TEST(MaintenanceLogTest, LinesParseBackWithMandatoryKeysAndTypedFields) {
    JournalGuard guard("maintenance_log/journal.jsonl");
    const auto session = maintenance_log::begin("cli");
    maintenance_log::log(session, "pyramid.digest",
                         { .level = 2,
                           .id = "digest-L2-0001",
                           .outcome = "built",
                           .attempts = 2,
                           .title = "Лиса",
                           .created = true,
                           .linksModel = 7,
                           .linksCode = 3,
                           .seconds = 12.5 });
    maintenance_log::end(session, { .outcome = "done", .seconds = 30.0 });

    const auto lines = readLines(guard.file);
    ASSERT_EQ(lines.size(), 3u);
    for (const auto& line : lines) {
        ASSERT_TRUE(line.isObject());
        EXPECT_TRUE(line.contains("ts"));
        EXPECT_TRUE(line.contains("session"));
        EXPECT_TRUE(line.contains("trigger"));
        EXPECT_TRUE(line.contains("event"));
        EXPECT_EQ(line["trigger"].asString(), "cli");
        EXPECT_TRUE(line["ts"].asString().contains("T"));
        EXPECT_TRUE(line["ts"].asString().endsWith("Z"));
        EXPECT_EQ(line["ts"].asString().length(), 24u);   // 2026-12-11T02:40:12.345Z
    }
    const auto& digest = lines[1];
    EXPECT_EQ(digest["event"].asString(), "pyramid.digest");
    EXPECT_TRUE(digest["level"].isLongInt());
    EXPECT_EQ(digest["level"].asLongInt(), 2);
    EXPECT_TRUE(digest["attempts"].isLongInt());
    EXPECT_TRUE(digest["created"].isBool());
    EXPECT_EQ(digest["created"].asBool(), true);
    EXPECT_TRUE(digest["title"].isString());
    EXPECT_EQ(digest["title"].asString(), "Лиса");
    EXPECT_TRUE(digest["seconds"].isNumber());
    EXPECT_EQ(digest["id"].asString(), "digest-L2-0001");
    EXPECT_EQ(digest["outcome"].asString(), "built");

    const auto& end = lines[2];
    EXPECT_EQ(end["event"].asString(), "session.end");
    EXPECT_EQ(end["outcome"].asString(), "done");
    // the fields the line does not set are not written
    EXPECT_FALSE(end.contains("error"));
    EXPECT_FALSE(digest.contains("applied"));

    // the session id: the start of the run, local time, YYYYMMDD-HHMMSS
    EXPECT_EQ(lines[0]["event"].asString(), "session.begin");
    EXPECT_EQ(session.id.length(), 15u);   // 20261211-024012
    EXPECT_EQ(session.id[8], '-');
}

// A title list survives as a JSON array of strings (the shape the later page-list tasks will write).
TEST(MaintenanceLogTest, TitleListsSurviveAsArrays) {
    JournalGuard guard("maintenance_log/lists.jsonl");
    const auto session = maintenance_log::begin("sleep");
    maintenance_log::log(session, "pages.list_enqueued",
                         { .grownTitles = AStringVector { "Лиса", "Белка" },
                           .candidatesTitles = AStringVector { "Незнакомец" } });

    const auto lines = readLines(guard.file);
    ASSERT_EQ(lines.size(), 2u);
    const auto& event = lines[1];
    ASSERT_TRUE(event["grown_titles"].isArray());
    ASSERT_EQ(event["grown_titles"].asArray().size(), 2u);
    EXPECT_EQ(event["grown_titles"][0].asString(), "Лиса");
    EXPECT_EQ(event["grown_titles"][1].asString(), "Белка");
    ASSERT_TRUE(event["candidates_titles"].isArray());
    EXPECT_EQ(event["candidates_titles"][0].asString(), "Незнакомец");
}

// Without enable() nothing is written, but the calls do not fail: a journal-less process only mirrors.
TEST(MaintenanceLogTest, DisabledJournalWritesNoFile) {
    maintenance_log::disable();
    const APath file = APath("test_data") / "maintenance_log" / "never_written.jsonl";
    if (file.isRegularFileExists()) {
        file.removeFile();
    }
    const auto session = maintenance_log::begin("cli");
    maintenance_log::log(session, "pyramid.plan", { .entriesUsed = 5, .entriesSkipped = 1, .clusters = 2 });
    maintenance_log::end(session, { .outcome = "done", .seconds = 1.0 });
    EXPECT_FALSE(file.isRegularFileExists());
}

// Two threads writing concurrently produce all lines intact: no torn line, no lost line.
TEST(MaintenanceLogTest, ConcurrentWritersKeepEveryLineIntact) {
    JournalGuard guard("maintenance_log/concurrent.jsonl");
    constexpr int THREADS = 4;
    constexpr int LINES_PER_THREAD = 50;
    const auto session = maintenance_log::begin("cli");
    AVector<std::thread> threads;
    for (int t = 0; t < THREADS; ++t) {
        threads << std::thread([&session, t] {
            for (int i = 0; i < LINES_PER_THREAD; ++i) {
                maintenance_log::log(session,
                                     "pyramid.digest",
                                     { .level = t, .id = "digest-L1-0001", .outcome = "built", .attempts = i });
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    const auto lines = readLines(guard.file);
    ASSERT_EQ(lines.size(), 1u + THREADS * LINES_PER_THREAD);   // + session.begin
    int perLevel[THREADS] = {};
    for (std::size_t i = 1; i < lines.size(); ++i) {
        ASSERT_TRUE(lines[i].isObject());
        EXPECT_EQ(lines[i]["event"].asString(), "pyramid.digest");
        const auto level = lines[i]["level"].asLongInt();
        EXPECT_GE(level, 0);
        EXPECT_LT(level, THREADS);
        EXPECT_GE(lines[i]["attempts"].asLongInt(), 0);
        EXPECT_LT(lines[i]["attempts"].asLongInt(), LINES_PER_THREAD);
        ++perLevel[level];
    }
    // every writer's lines came through, none lost or duplicated
    for (int t = 0; t < THREADS; ++t) {
        EXPECT_EQ(perLevel[t], LINES_PER_THREAD);
    }
}

// A journal in an unwritable location does not throw and does not break the run; the warning fires once.
TEST(MaintenanceLogTest, UnwritableJournalDoesNotThrow) {
    const APath blocker = APath("test_data") / "maintenance_log_unwritable";
    if (!blocker.isRegularFileExists()) {
        AFileOutputStream(blocker) << AString("a regular file where the journal directory should be");
    }
    JournalGuard guard("maintenance_log_unwritable/journal.jsonl");   // the parent is a file: not writable
    ASSERT_NO_THROW({
        const auto session = maintenance_log::begin("cli");
        for (int i = 0; i < 5; ++i) {
            maintenance_log::log(session, "pyramid.digest", { .level = 1, .outcome = "built" });
        }
        maintenance_log::end(session, { .outcome = "done", .seconds = 2.0 });
    });
    EXPECT_FALSE(APath("test_data/maintenance_log_unwritable/journal.jsonl").isRegularFileExists());
}

// Events outside a maintenance run use an empty session and their own trigger (the dump of the main model).
TEST(MaintenanceLogTest, DumpEventsCarryEmptySessionAndDumpTrigger) {
    JournalGuard guard("maintenance_log/dumps.jsonl");
    const maintenance_log::Session dumpSession { .trigger = "dump" };
    maintenance_log::log(dumpSession, "page.written",
                         { .title = "Лиса", .created = true, .entriesLinked = 2 });
    maintenance_log::log(dumpSession, "dump.saved",
                         { .entries = 3, .pagesCreated = 1, .pagesUpdated = 0, .piecesRejected = 1 });

    const auto lines = readLines(guard.file);
    ASSERT_EQ(lines.size(), 2u);
    for (const auto& line : lines) {
        EXPECT_EQ(line["session"].asString(), "");
        EXPECT_EQ(line["trigger"].asString(), "dump");
    }
    const auto& page = lines[0];
    EXPECT_EQ(page["event"].asString(), "page.written");
    EXPECT_EQ(page["title"].asString(), "Лиса");
    EXPECT_EQ(page["created"].asBool(), true);
    EXPECT_EQ(page["entries_linked"].asLongInt(), 2);
    const auto& saved = lines[1];
    EXPECT_EQ(saved["event"].asString(), "dump.saved");
    EXPECT_EQ(saved["entries"].asLongInt(), 3);
    EXPECT_EQ(saved["pages_created"].asLongInt(), 1);
    EXPECT_EQ(saved["pieces_rejected"].asLongInt(), 1);
}
