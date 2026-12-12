//
// Offline tests of `kuni diary-linkify`: the migration of the notes that already exist to the save-time linking.
//

#include "DiaryLinkify.h"
#include "Pages.h"
#include "common.h"
#include "config.h"

#include "AUI/Common/AByteBuffer.h"
#include "AUI/IO/AFileInputStream.h"
#include "AUI/IO/AFileOutputStream.h"

#include <gtest/gtest.h>

namespace {

APath makeLinkifyDiaryDir(AStringView name) {
    auto dir = APath("test_data") / AString(name);
    if (dir.isDirectoryExists()) {
        dir.removeDirContentsRecursive();
    } else {
        dir.makeDirs();
    }
    return dir;
}

AString readNote(const APath& path) {
    return AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(path)));
}

void writeNote(const APath& path, AStringView text) {
    AFileOutputStream(path) << AString(text);
}

/**
 * @brief Two pages and entries to linkify: «Лиса» (aliases «Пётр Смирнов», «Хвостачка» — so a single-word alias is
 *       covered too) and «Белка».
 */
struct Fixture {
    APath dir = makeLinkifyDiaryDir("diary_linkify");
    Pages pages { Pages::Init { .diaryDir = dir } };

    Fixture() {
        pages.save(Pages::Page {
          .title = "Лиса",
          .aliases = AStringVector { "Пётр Смирнов", "Хвостачка" },
          .properties = { Pages::Property { .key = "id", .value = "123456789" } },
          .note = "соседка сверху",
        });
        pages.save(Pages::Page {
          .title = "Белка",
          .note = "старшая сестра",
        });
    }

    diary_linkify::Report run(bool digests = false, bool pagesScope = false, bool apply = false,
                              bool linkAliases = false) {
        return diary_linkify::run(diary_linkify::Options {
          .diaryDir = dir,
          .digests = digests,
          .pages = pagesScope,
          .apply = apply,
          .linkAliases = linkAliases,
        });
    }

    APath entry(AStringView stem) { return dir / (AString(stem) + ".md"); }
    APath digest(AStringView stem) { return dir / "digests" / (AString(stem) + ".md"); }
    APath page(AStringView stem) { return dir / "pages" / (AString(stem) + ".md"); }
};

/**
 * @brief The stats of one page of a report (the pages folder is sorted by title).
 */
const diary_linkify::PageStat& statOf(const diary_linkify::Report& report, AStringView title) {
    for (const auto& stat : report.pageStats) {
        if (stat.title == title) {
            return stat;
        }
    }
    throw AException("no stats for {}"_format(AString(title)));
}

}   // namespace

TEST(DiaryLinkifyTest, DryRunReportsAndWritesNothing) {
    Fixture f;
    writeNote(f.entry("2026-04-16 12-59-21 вечер"),
              "---\nid: 1739000001\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "Лиса кормит кота у соседки, запись довольно длинная для теста");

    const auto before = readNote(f.entry("2026-04-16 12-59-21 вечер"));
    const auto report = f.run();
    const auto after = readNote(f.entry("2026-04-16 12-59-21 вечер"));

    EXPECT_EQ(after, before);
    EXPECT_EQ(report.scanned, 1);
    EXPECT_EQ(report.changed, 1);
    EXPECT_EQ(report.links, 1);
}

TEST(DiaryLinkifyTest, ApplyChangesTheBodyOnlyAndKeepsTheHeaderBytes) {
    Fixture f;
    // block YAML header; a bare name gets linked
    writeNote(f.entry("2026-04-16 12-59-21 вечер"),
              "---\nid: 1739000001\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "Лиса кормит кота у соседки, запись довольно длинная для теста");
    // a legacy one-line JSON header, CRLF newlines: both must survive
    writeNote(f.entry("1739000002"),
              "---\r\n{\"id\": \"1739000002\", \"score\": 0.0, \"lastUsed\": \"never\", \"usageCount\": 3}\r\n---\r\n"
              "Белка шумит на кухне, продолжение длинной записи про это\r\n");
    // a note that names nothing: scanned, unchanged
    writeNote(f.entry("2026-04-16 13-05-00 ночь"),
              "---\nid: 1739000003\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "Незнакомец постучал в дверь, запись про это длинная и подробная");

    const auto report = f.run(false, false, true);

    EXPECT_EQ(report.scanned, 3);
    EXPECT_EQ(report.changed, 2);
    EXPECT_EQ(report.links, 2);

    EXPECT_EQ(readNote(f.entry("2026-04-16 12-59-21 вечер")),
              "---\nid: 1739000001\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "[[Лиса]] кормит кота у соседки, запись довольно длинная для теста");

    const auto legacy = readNote(f.entry("1739000002"));
    EXPECT_TRUE(legacy.contains(
      "{\"id\": \"1739000002\", \"score\": 0.0, \"lastUsed\": \"never\", \"usageCount\": 3}\r\n")) << legacy;
    EXPECT_TRUE(legacy.contains("[[Белка]] шумит на кухне")) << legacy;
    EXPECT_TRUE(legacy.endsWith("\r\n")) << legacy;
}

TEST(DiaryLinkifyTest, ApplyIsIdempotent) {
    Fixture f;
    writeNote(f.entry("2026-04-16 12-59-21 вечер"),
              "---\nid: 1739000001\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "Лиса кормит кота Пётра Смирнова у соседки, запись довольно длинная для теста");

    f.run(false, false, true);
    const auto once = readNote(f.entry("2026-04-16 12-59-21 вечер"));
    const auto second = f.run(false, false, true);
    const auto twice = readNote(f.entry("2026-04-16 12-59-21 вечер"));

    // «Пётра Смирнова» is a declension form: the exact matching does not link it (and so neither does the second run)
    EXPECT_EQ(once, "---\nid: 1739000001\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
                    "[[Лиса]] кормит кота Пётра Смирнова у соседки, запись довольно длинная для теста");
    EXPECT_EQ(twice, once);
    EXPECT_EQ(second.changed, 0);
    EXPECT_EQ(second.links, 0);
}

TEST(DiaryLinkifyTest, DigestScopeLeavesTitleAndSourcesUntouched) {
    Fixture f;
    (f.dir / "digests").makeDirs();
    writeNote(f.digest("digest-L1-0001 неделя"),
              "# Неделя Лиса\n"
              "текст про Лиса и про дела, довольно длинный текст для теста.\n"
              "\n"
              "## Sources\n"
              "- 2026-04-16 12-59-21 вечер\n"
              "- [[Белка]]\n");

    const auto dryRun = f.run(true);
    EXPECT_EQ(dryRun.scannedDigests, 1);
    EXPECT_EQ(dryRun.changedDigests, 1);
    EXPECT_EQ(dryRun.links, 1);
    // a dry run writes nothing
    EXPECT_FALSE(readNote(f.digest("digest-L1-0001 неделя")).contains("[[Лиса]]"));

    const auto report = f.run(true, false, true);
    EXPECT_EQ(report.changedDigests, 1);

    // only the text part is rewritten: the title heading keeps its bare name, the Sources section is untouched
    EXPECT_EQ(readNote(f.digest("digest-L1-0001 неделя")),
              "# Неделя Лиса\n"
              "текст про [[Лиса]] и про дела, довольно длинный текст для теста.\n"
              "\n"
              "## Sources\n"
              "- 2026-04-16 12-59-21 вечер\n"
              "- [[Белка]]\n");
}

TEST(DiaryLinkifyTest, PageScopeLinksOthersButNotItselfAndKeepsTheHeader) {
    Fixture f;
    // the page «Лиса» rewritten by hand: it mentions itself, its alias and «Белка»
    writeNote(f.page("Лиса"),
              "---\nid: 123456789\naliases:\n  - Пётр Смирнов\n---\n"
              "# Лиса\n"
              "соседка сверху, её зовут Пётр Смирнов. Белка помогает ей с ремонт\n");

    const auto before = readNote(f.page("Лиса"));
    const auto report = f.run(false, true, true);
    const auto after = readNote(f.page("Лиса"));

    EXPECT_EQ(report.scannedPages, 2);   // both page notes are scanned, «Белка» among them
    EXPECT_EQ(report.changedPages, 1);
    EXPECT_EQ(report.links, 1);
    // the frontmatter and the `# <title>` line are byte for byte the old ones, only the note below is rewritten;
    // the page does not link itself: its own title and alias stay bare
    EXPECT_EQ(after,
              "---\nid: 123456789\naliases:\n  - Пётр Смирнов\n---\n"
              "# Лиса\n"
              "соседка сверху, её зовут Пётр Смирнов. [[Белка]] помогает ей с ремонт\n");
    EXPECT_FALSE(after.contains("[[Лиса|Пётр Смирнов]]")) << after;
}

TEST(DiaryLinkifyTest, DeclensionReportCountsAndForms) {
    Fixture f;
    // exact matches are not counted ("Лиса"), case-sensitive ("лиса" is neither an exact match nor a form — its
    // bytes differ already at the stem), the words inside an existing link are skipped
    writeNote(f.entry("2026-04-16 12-59-21 вечер"),
              "---\nid: 1739000001\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "Лису видели утром, потом Лиса уснула, а лиса мурлыкала весь день");
    writeNote(f.entry("2026-04-16 13-05-00 ночь"),
              "---\nid: 1739000003\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "Обычная запись про [[Лиса]] и про Лису опять, длинная для теста");
    // a form of a single-word alias is counted on the alias's page
    writeNote(f.entry("2026-04-16 13-10-00 корм"),
              "---\nid: 1739000004\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "Хвостачке принесли корм, длинная запись про это самое");

    const auto report = f.run();

    const auto& lisa = statOf(report, "Лиса");
    // «Лиса»: Лису (twice) and «Хвостачке» (a form of the alias «Хвостачка»); «Лиса» itself is an exact match,
    // «лиса» differs at the stem byte, «Пётр Смирнов» has no single-word forms
    EXPECT_EQ(lisa.declensions, 3);
    ASSERT_EQ(lisa.topForms.size(), 2);
    EXPECT_EQ(lisa.topForms[0].first, "Лису");
    EXPECT_EQ(lisa.topForms[0].second, 2);
    EXPECT_EQ(lisa.topForms[1].first, "Хвостачке");
    EXPECT_EQ(lisa.topForms[1].second, 1);

    const auto& belka = statOf(report, "Белка");
    EXPECT_EQ(belka.declensions, 0);
    EXPECT_EQ(belka.topForms.size(), 0);
}

TEST(DiaryLinkifyTest, DeclensionStemIsAtLeastThreeCodepoints) {
    Fixture f;
    f.pages.save(Pages::Page { .title = "Кот", .note = "хвостатый жилец" });
    writeNote(f.entry("2026-04-16 13-15-00 тишина"),
              "---\nid: 1739000005\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "Кот уснул, а коты шумят, длинная запись про это самое");

    const auto report = f.run();

    // a 3-codepoint name has no stem of 3+ codepoints minus its last 1-2 letters, so nothing is counted
    EXPECT_EQ(statOf(report, "Кот").declensions, 0);
}

TEST(DiaryLinkifyTest, AliasesNotWrappedByDefault) {
    Fixture f;
    writeNote(f.entry("2026-04-16 12-59-21 вечер"),
              "---\nid: 1739000001\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "Лиса кормит кота, Хвостачка дремлет, запись довольно длинная для теста");

    const auto report = f.run(false, false, true);
    EXPECT_FALSE(report.linkAliases);
    EXPECT_EQ(report.links, 1);   // the title only
    EXPECT_EQ(readNote(f.entry("2026-04-16 12-59-21 вечер")),
              "---\nid: 1739000001\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "[[Лиса]] кормит кота, Хвостачка дремлет, запись довольно длинная для теста");
}

TEST(DiaryLinkifyTest, AliasesWrappedWithTheFlag) {
    Fixture f;
    writeNote(f.entry("2026-04-16 12-59-21 вечер"),
              "---\nid: 1739000001\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "Лиса кормит кота, Хвостачка дремлет, запись довольно длинная для теста");

    // --with-aliases measures the alias mode for one run
    const auto report = f.run(false, false, true, true);
    EXPECT_TRUE(report.linkAliases);
    EXPECT_EQ(report.links, 2);
    EXPECT_EQ(readNote(f.entry("2026-04-16 12-59-21 вечер")),
              "---\nid: 1739000001\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "[[Лиса]] кормит кота, [[Лиса|Хвостачка]] дремлет, запись довольно длинная для теста");
}

TEST(DiaryLinkifyTest, AliasesWrappedWithTheKnob) {
    // config() is a process-wide singleton shared by all suites, so the mutation is restored right after the run
    const bool savedKnob = config().linkifyPageAliases;
    const_cast<Config&>(config()).linkifyPageAliases = true;

    Fixture f;
    writeNote(f.entry("2026-04-16 12-59-21 вечер"),
              "---\nid: 1739000001\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "Лиса кормит кота, Хвостачка дремлет, запись довольно длинная для теста");
    const auto report = f.run(false, false, true);
    const_cast<Config&>(config()).linkifyPageAliases = savedKnob;

    EXPECT_TRUE(report.linkAliases);
    EXPECT_EQ(report.links, 2);
    EXPECT_EQ(readNote(f.entry("2026-04-16 12-59-21 вечер")),
              "---\nid: 1739000001\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "[[Лиса]] кормит кота, [[Лиса|Хвостачка]] дремлет, запись довольно длинная для теста");
}

// ---------------------------------------------------------------- the maintenance journal

/**
 * @brief The single journal event of the guard's file (the session.begin line skipped).
 */
AJson journalEvent(const MaintenanceJournalGuard& guard) {
    auto lines = readMaintenanceJournal(guard.file);
    if (!lines.empty() && lines.first()["event"].asString() == "session.begin") {
        lines.erase(lines.begin());
    }
    EXPECT_EQ(lines.size(), 1u);
    return lines.first();
}

// A dry run journals linkify.done with applied=false — the migration day must be verifiable step by step; the
// per-scope counters are there all the same (they are what --apply would write).
TEST(DiaryLinkifyTest, DryRunJournalsAppliedFalse) {
    MaintenanceJournalGuard guard("maintenance_log/linkify_dry.jsonl");
    Fixture f;
    writeNote(f.entry("2026-04-16 12-59-21 вечер"),
              "---\nid: 1739000001\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "Лиса кормит кота у соседки, запись довольно длинная для теста");

    const auto session = maintenance_log::begin("cli");
    diary_linkify::Options options { .diaryDir = f.dir, .session = session };
    const auto report = diary_linkify::run(options);
    EXPECT_EQ(report.changed, 1);
    EXPECT_EQ(report.links, 1);

    const auto event = journalEvent(guard);
    EXPECT_EQ(event["event"].asString(), "linkify.done");
    EXPECT_EQ(event["applied"].asBool(), false);
    EXPECT_EQ(event["mode"].asString(), "titles");
    EXPECT_EQ(event["scanned_entries"].asLongInt(), 1);
    EXPECT_EQ(event["changed_entries"].asLongInt(), 1);
    EXPECT_EQ(event["links_entries"].asLongInt(), 1);
    EXPECT_EQ(event["scanned_digests"].asLongInt(), 0);
    EXPECT_EQ(event["scanned_pages"].asLongInt(), 0);
    EXPECT_TRUE(event["seconds"].isNumber());
    EXPECT_EQ(event["trigger"].asString(), "cli");
}

// --apply journals the same event with applied=true; a bare run() without a session still journals, under the
// "diary-linkify" trigger.
TEST(DiaryLinkifyTest, ApplyJournalsAppliedTrueAndBareRunJournalsUnderItsOwnTrigger) {
    MaintenanceJournalGuard guard("maintenance_log/linkify_apply.jsonl");
    Fixture f;
    writeNote(f.entry("2026-04-16 12-59-21 вечер"),
              "---\nid: 1739000001\nscore: 0\nlastUsed: \"never\"\nusageCount: 3\n---\n"
              "Лиса кормит кота, Хвостачка дремлет, запись довольно длинная для теста");

    const auto session = maintenance_log::begin("cli");
    diary_linkify::Options options { .diaryDir = f.dir, .apply = true, .linkAliases = true, .session = session };
    const auto report = diary_linkify::run(options);
    EXPECT_EQ(report.links, 2);

    const auto event = journalEvent(guard);
    EXPECT_EQ(event["applied"].asBool(), true);
    EXPECT_EQ(event["mode"].asString(), "titles+aliases");
    EXPECT_EQ(event["links_entries"].asLongInt(), 2);

    // the bare run (no session): the event survives with the command's own trigger
    diary_linkify::run(diary_linkify::Options { .diaryDir = f.dir });
    auto lines = readMaintenanceJournal(guard.file);
    lines.erase(lines.begin());   // session.begin
    lines.erase(lines.begin());   // the applied run's linkify.done
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines.first()["trigger"].asString(), "diary-linkify");
    EXPECT_EQ(lines.first()["session"].asString(), "");
    // the second run changed nothing (idempotent), its journal line says so
    EXPECT_EQ(lines.first()["changed_entries"].asLongInt(), 0);
}
