//
// Tests for the digest pyramid store: the digest note format ([[wikilinks]] under "## Sources", a hand-written
// frontmatter skipped, the derived level), the lookup and the lazy embedding.
//

#include <Digests.h>
#include <Diary.h>

#include "OpenAIMock.h"
#include "common.h"
#include "util/await_synchronously.h"

#include "AUI/Common/AByteBuffer.h"
#include "AUI/IO/AFileInputStream.h"
#include "AUI/IO/AFileOutputStream.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <thread>

using namespace testing;
using namespace std::chrono_literals;

namespace {

APath makeDigestsDiaryDir(AStringView name) {
    auto dir = APath("test_data") / AString(name);
    if (dir.isDirectoryExists()) {
        dir.removeDirContentsRecursive();
    } else {
        dir.makeDirs();
    }
    return dir;
}

void writeDigest(const APath& diaryDir, AStringView fileStem, AStringView text) {
    auto digestsDir = diaryDir / "digests";
    digestsDir.makeDirs();
    AFileOutputStream(digestsDir / "{}.md"_format(AString(fileStem))) << AString(text);
}

const Digests::Digest* digestById(const AVector<Digests::Digest>& digests, AStringView id) {
    auto it = std::find_if(digests.begin(), digests.end(), [&](const Digests::Digest& d) { return d.id == id; });
    return it == digests.end() ? nullptr : &*it;
}

}   // namespace

// =====================================================================
// The note format
// =====================================================================

TEST(DigestsUnit, NoteParsed) {
    auto diaryDir = makeDigestsDiaryDir("digests_parse_diary");
    writeDigest(diaryDir,
                "digest-L1-0003 Week of December",
                "# Week of December 1st\n"
                "Anna moved to [[Prague]].\n"
                "The end.\n"
                "\n"
                "## Sources\n"
                "- [[2026-04-16 12-59-21 Anna moved]]\n"
                "- [[2026-04-17 09-00-00 Gym with Lara]]\n");

    Digests digests({ .diaryDir = diaryDir });
    const auto all = digests.list();
    ASSERT_EQ(all.size(), 1);
    const auto& digest = all.first();
    EXPECT_EQ(digest.id, "digest-L1-0003");
    EXPECT_EQ(digest.level, 1);
    // every [[link]] of the body is a candidate (the sources are classified out of them later): the entity
// link of the text and the two source links of the section
    ASSERT_EQ(digest.links.size(), 3);
    EXPECT_EQ(digest.links[0], "Prague");
    EXPECT_EQ(digest.links[1], "2026-04-16 12-59-21 Anna moved");
    EXPECT_EQ(digest.links[2], "2026-04-17 09-00-00 Gym with Lara");
    EXPECT_EQ(digest.title, "Week of December 1st");
    EXPECT_EQ(digest.text, "Anna moved to [[Prague]].\nThe end.");
    EXPECT_EQ(digest.fileName, "digest-L1-0003 Week of December");
}

TEST(DigestsUnit, WithoutSourcesSectionLinksAreCandidates) {
    auto diaryDir = makeDigestsDiaryDir("digests_no_sources_diary");
    writeDigest(diaryDir, "digest-L2-0001 December", "# December 2026\nA calm month in [[Prague]].\n");

    Digests digests({ .diaryDir = diaryDir });
    const auto all = digests.list();
    ASSERT_EQ(all.size(), 1);
    // the `## Sources` section is a convention of the builder, not a requirement: every [[link]] of the body
    // counts
    ASSERT_EQ(all.first().links.size(), 1);
    EXPECT_EQ(all.first().links[0], "Prague");
    EXPECT_EQ(all.first().text, "A calm month in [[Prague]].");
}

TEST(DigestsUnit, AliasAndAnchorLinksGiveTarget) {
    auto diaryDir = makeDigestsDiaryDir("digests_link_forms_diary");
    writeDigest(diaryDir,
                "digest-L2-0001 December",
                "# December 2026\ntext\n"
                "## Sources\n"
                "- [[digest-L1-0001 Alpha|the alpha week]]\n"
                "- [[digest-L1-0002 Beta#March]]\n"
                "- [[digest-L1-0003 Gamma#March|gamma]]\n"
                "- [[digest-L1-0001 Alpha]]\n");   // a duplicate: dropped

    Digests digests({ .diaryDir = diaryDir });
    const auto all = digests.list();
    ASSERT_EQ(all.size(), 1);
    ASSERT_EQ(all.first().links.size(), 3);
    EXPECT_EQ(all.first().links[0], "digest-L1-0001 Alpha");
    EXPECT_EQ(all.first().links[1], "digest-L1-0002 Beta");
    EXPECT_EQ(all.first().links[2], "digest-L1-0003 Gamma");
}

TEST(DigestsUnit, PlainLineAmongSourcesIgnored) {
    auto diaryDir = makeDigestsDiaryDir("digests_plain_line_diary");
    // the exporter writes a removed source as a plain line without a wikilink
    writeDigest(diaryDir,
                "digest-L1-0001 December",
                "# December\ntext\n"
                "## Sources\n"
                "- [[2026-04-16 12-59-21 Anna moved]]\n"
                "- запись 2026-04-17 09-00-00 больше нет\n");

    Digests digests({ .diaryDir = diaryDir });
    const auto all = digests.list();
    ASSERT_EQ(all.size(), 1);
    ASSERT_EQ(all.first().links.size(), 1);
    EXPECT_EQ(all.first().links[0], "2026-04-16 12-59-21 Anna moved");
}

TEST(DigestsUnit, FrontmatterAddedByHandIsSkipped) {
    auto diaryDir = makeDigestsDiaryDir("digests_frontmatter_diary");
    // a human added a frontmatter in Obsidian (with the old keys in it, even): the reader skips it and reads the
    // body; nothing is ever read from it
    writeDigest(diaryDir,
                "digest-L1-0001 Gym",
                "---\n"
                "digest_level: 7\n"
                "digest_sources:\n"
                "  - \"1776310404\"\n"
                "tags: weekly\n"
                "---\n"
                "# Gym era\n"
                "Anna was strong.\n"
                "## Sources\n"
                "- [[2026-04-16 12-59-21 Anna moved]]\n");

    Digests digests({ .diaryDir = diaryDir });
    const auto all = digests.list();
    ASSERT_EQ(all.size(), 1);
    EXPECT_EQ(all.first().level, 1);   // from the id, not from the frontmatter's 7
    ASSERT_EQ(all.first().links.size(), 1);
    EXPECT_EQ(all.first().links[0], "2026-04-16 12-59-21 Anna moved");
    EXPECT_EQ(all.first().title, "Gym era");
    EXPECT_EQ(all.first().text, "Anna was strong.");
}

TEST(DigestsUnit, EntityLinksStayVerbatimInText) {
    auto diaryDir = makeDigestsDiaryDir("digests_entity_links_diary");
    writeDigest(diaryDir,
                "digest-L1-0001 Lisa Hitryuga week",
                "# Лиса Хитрюга week\n"
                "[[Лиса Хитрюга]] and [[Куни|Куня]] went to [[Prague]].\n"
                "## Sources\n"
                "- [[2026-04-16 12-59-21 Anna moved]]\n");

    Digests digests({ .diaryDir = diaryDir });
    const auto all = digests.list();
    const auto* digest = digestById(all, "digest-L1-0001");
    ASSERT_NE(digest, nullptr);
    EXPECT_EQ(digest->text, "[[Лиса Хитрюга]] and [[Куни|Куня]] went to [[Prague]].");
    // the entity links of the text are candidates as well; what each names is decided by classifySources
    ASSERT_EQ(digest->links.size(), 4);
    EXPECT_EQ(digest->links[0], "Лиса Хитрюга");
    EXPECT_EQ(digest->links[1], "Куни");
    EXPECT_EQ(digest->links[2], "Prague");
    EXPECT_EQ(digest->links[3], "2026-04-16 12-59-21 Anna moved");
}

TEST(DigestsUnit, TitleWithoutLinkMarkup) {
    auto diaryDir = makeDigestsDiaryDir("digests_title_links_diary");
    // the builder sometimes writes the heading as `# [[Куни]] …`: the title is the visible text (alias when
    // present), the text keeps its links verbatim
    writeDigest(diaryDir,
                "digest-L1-0001 Week of Куни",
                "# [[Куни|Куня]] and [[Лиса Хитрюга]]\n"
                "[[Куни]] met [[Лиса Хитрюга]].\n"
                "## Sources\n"
                "- [[2026-04-16 12-59-21 Anna moved]]\n");

    Digests digests({ .diaryDir = diaryDir });
    const auto all = digests.list();
    ASSERT_EQ(all.size(), 1);
    EXPECT_EQ(all.first().title, "Куня and Лиса Хитрюга");
    EXPECT_EQ(all.first().text, "[[Куни]] met [[Лиса Хитрюга]].");
}

// =====================================================================
// The level
// =====================================================================

TEST(DigestsUnit, LevelComesFromTheId) {
    auto diaryDir = makeDigestsDiaryDir("digests_level_id_diary");
    writeDigest(diaryDir, "digest-L3-0007 Deep", "# Deep\nover digests of digests");

    Digests digests({ .diaryDir = diaryDir });
    ASSERT_EQ(digests.list().size(), 1);
    EXPECT_EQ(digests.list().first().level, 3);
}

TEST(DigestsUnit, HandWrittenLevelDerivedFromSourceDigests) {
    auto diaryDir = makeDigestsDiaryDir("digests_level_derived_diary");
    // a hand-written note whose name carries no level: entries only -> 1
    writeDigest(diaryDir,
                "Weekly digest",
                "# Weekly\nsummary\n## Sources\n- [[2026-04-16 12-59-21 Anna moved]]\n");
    // one source digest of level 2 -> 3
    writeDigest(diaryDir,
                "Monthly digest",
                "# Monthly\nsummary\n## Sources\n- [[digest-L2-0010 December]]\n");
    // the lowest level among the source digests counts: 2 and 4 -> 3
    writeDigest(diaryDir,
                "Quarterly digest",
                "# Quarterly\nsummary\n## Sources\n- [[digest-L2-0010 December]]\n- [[digest-L4-0001 Year]]\n");
    // no sources at all -> 1
    writeDigest(diaryDir, "Bare digest", "# Bare\nsummary");

    Digests digests({ .diaryDir = diaryDir });
    const auto all = digests.list();
    ASSERT_EQ(all.size(), 4);
    for (const auto& [id, expectedLevel] : { std::pair { "Weekly", 1 }, std::pair { "Monthly", 3 }, std::pair { "Quarterly", 3 }, std::pair { "Bare", 1 } }) {
        const auto* digest = digestById(all, id);
        ASSERT_NE(digest, nullptr) << id;
        EXPECT_EQ(digest->level, expectedLevel) << id;
    }
}

// =====================================================================
// The digests folder is not a part of the diary entry list
// =====================================================================

TEST(DigestsUnit, DigestsFolderIsNotScannedAsEntries) {
    auto diaryDir = makeDigestsDiaryDir("digests_not_entries_diary");
    writeDigest(diaryDir, "digest-L1-0001 Pseudo entry", "# Not an entry\nsome text\n## Sources\n- [[2026-04-16 12-59-21 Anna moved]]\n");

    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    // the diary listing is non-recursive, so the subfolder never leaks into the entries
    EXPECT_TRUE(diary.list().empty());

    // ...and stays that way next to a real entry
    diary.save(Diary::EntryEx { .id = "1776310404", .freeformBody = "A real entry about Anna and her gym." });
    diary.reload();
    ASSERT_EQ(diary.list().size(), 1);
    EXPECT_EQ(diary.list().front().id, "1776310404");
}

// =====================================================================
// Listing order and lookup
// =====================================================================

TEST(DigestsUnit, ListSortedByLevelThenId) {
    auto diaryDir = makeDigestsDiaryDir("digests_sorted_diary");
    writeDigest(diaryDir, "digest-L2-0001 Top", "# Top\ntext");
    writeDigest(diaryDir, "digest-L1-0002 Second", "# Second\ntext");
    writeDigest(diaryDir, "digest-L1-0001 First", "# First\ntext");

    Digests digests({ .diaryDir = diaryDir });
    const auto all = digests.list();
    ASSERT_EQ(all.size(), 3);
    EXPECT_EQ(all[0].id, "digest-L1-0001");
    EXPECT_EQ(all[1].id, "digest-L1-0002");
    EXPECT_EQ(all[2].id, "digest-L2-0001");
}

TEST(DigestsUnit, FindByIdAndByStem) {
    auto diaryDir = makeDigestsDiaryDir("digests_find_diary");
    writeDigest(diaryDir, "digest-L1-0001 Gym Era", "# Gym Era\ntext");

    Digests digests({ .diaryDir = diaryDir });

    EXPECT_TRUE(digests.find("digest-L1-0001").hasValue());
    // case-insensitive
    EXPECT_TRUE(digests.find("Digest-L1-0001").hasValue());
    // the full file stem is accepted as well
    EXPECT_TRUE(digests.find("digest-L1-0001 Gym Era").hasValue());
    EXPECT_TRUE(digests.find("digest-L1-0001 gym era").hasValue());
    EXPECT_TRUE(digests.find("digest-L1-0001 Gym Era.md").hasValue());

    EXPECT_FALSE(digests.find("digest-L1-0002").hasValue());
    EXPECT_FALSE(digests.find("").hasValue());
}

// =====================================================================
// Relatedness and the lazy embedding
// =====================================================================

TEST(DigestsUnit, LazyEmbeddingStoredOnce) {
    auto diaryDir = makeDigestsDiaryDir("digests_lazy_diary");
    writeDigest(diaryDir, "digest-L1-0001 Alpha summary", "# Alpha\nalpha text");
    writeDigest(diaryDir, "digest-L1-0002 Beta summary", "# Beta\nbeta text");

    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });

    // the offline tool writes no sidecars: each digest is embedded exactly once over the whole
    // lifetime of the cache, no matter how many searches hit it.
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .Times(2)
        .WillRepeatedly(Invoke([](IOpenAIChat::Params, AString input) {
            if (input.lowercase().contains("alpha")) {
                return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
            }
            return AFuture<std::valarray<double>>(std::valarray<double> { 0.0, 1.0, 0.0 });
        }));

    Digests digests({ .diaryDir = diaryDir });
    const std::valarray<double> queryVector { 1.0, 0.0, 0.0 };

    auto first = util::await_synchronously(digests.related(diary, queryVector, 10));
    ASSERT_EQ(first.size(), 2);
    EXPECT_EQ(first[0].digest.id, "digest-L1-0001");
    EXPECT_DOUBLE_EQ(first[0].relatedness, 1.0);
    EXPECT_EQ(first[1].digest.id, "digest-L1-0002");
    EXPECT_DOUBLE_EQ(first[1].relatedness, 0.5);   // (cos(90deg) + 1) / 2

    // the vectors are in the sidecar store now, next to the entry embeddings
    EXPECT_TRUE((diaryDir / ".kuni" / "embeddings" / "digest-L1-0001.bin").isRegularFileExists());
    EXPECT_TRUE((diaryDir / ".kuni" / "embeddings" / "digest-L1-0002.bin").isRegularFileExists());

    // the second search reuses the stored vectors: still exactly two embedding calls in total.
    auto second = util::await_synchronously(digests.related(diary, queryVector, 10));
    ASSERT_EQ(second.size(), 2);
    EXPECT_EQ(second[0].digest.id, "digest-L1-0001");
}

// A digest note edited by hand is embedded again on the next search: the sidecar record carries the fingerprint of
// the text it was computed over, and the edited text no longer matches.
TEST(DigestsUnit, EditedDigestIsReembedded) {
    auto diaryDir = makeDigestsDiaryDir("digests_stale_diary");
    writeDigest(diaryDir, "digest-L1-0001 Alpha summary", "# Alpha\nalpha text");

    auto openAI = _new<OpenAIMock>();
    int requests = 0;
    AVector<AString> embeddedInputs;
    ON_CALL(*openAI, embedding).WillByDefault(Invoke([&](IOpenAIChat::Params, AString input) {
        ++requests;
        embeddedInputs << input;
        return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 1.0, 0.0, 0.0 });
    }));

    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    Digests digests({ .diaryDir = diaryDir });
    const std::valarray<double> queryVector { 1.0, 0.0, 0.0 };
    ASSERT_EQ(util::await_synchronously(digests.related(diary, queryVector, 10)).size(), 1);
    EXPECT_EQ(requests, 1);

    // the owner fixes the digest note by hand; a fresh reader (the cache re-reads the folder after its TTL) sees
    // the new text
    AFileOutputStream(diaryDir / "digests" / "digest-L1-0001 Alpha summary.md")
        << AString("# Alpha\nalpha text, fixed by hand\n");

    Digests freshDigests({ .diaryDir = diaryDir });
    auto related = util::await_synchronously(freshDigests.related(diary, queryVector, 10));
    ASSERT_EQ(related.size(), 1);

    // exactly one more request was made, over the edited text
    EXPECT_EQ(requests, 2);
    ASSERT_EQ(embeddedInputs.size(), 2);
    EXPECT_TRUE(embeddedInputs.last().contains("fixed by hand"));

    // the fresh vector is reused by the following search: no further requests
    util::await_synchronously(freshDigests.related(diary, queryVector, 10));
    EXPECT_EQ(requests, 2);
}

TEST(DigestsUnit, RelatedRespectsMaxCount) {
    auto diaryDir = makeDigestsDiaryDir("digests_maxcount_diary");
    for (int i = 1; i <= 3; ++i) {
        writeDigest(diaryDir, "digest-L1-000{} D{}"_format(i, i), "# D{}\ntext"_format(i));
    }

    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .Times(3)
        .WillRepeatedly([](auto&&...) { return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 }); });

    Digests digests({ .diaryDir = diaryDir });
    const std::valarray<double> queryVector { 1.0, 0.0, 0.0 };
    auto top1 = util::await_synchronously(digests.related(diary, queryVector, 1));
    ASSERT_EQ(top1.size(), 1);
}

TEST(DigestsUnit, EmbeddingInputHasNoLinkMarkup) {
    auto diaryDir = makeDigestsDiaryDir("digests_embed_input_diary");
    writeDigest(diaryDir,
                "digest-L1-0001 Куни week",
                "# [[Куни|Куня]] week\n"
                "[[Куни]] went to [[Prague]].\n"
                "## Sources\n"
                "- [[2026-04-16 12-59-21 Anna moved]]\n");

    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });

    // the vector must describe what a reader sees: the [[…]] markup of the title and of the text is stripped
    // before embedding (the same rule the Python builder embeds by)
    AString embedded;
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .Times(1)
        .WillRepeatedly(Invoke([&](IOpenAIChat::Params, AString input) {
            embedded = input;
            return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
        }));

    Digests digests({ .diaryDir = diaryDir });
    const std::valarray<double> queryVector { 1.0, 0.0, 0.0 };
    util::await_synchronously(digests.related(diary, queryVector, 10));

    EXPECT_FALSE(embedded.empty());
    EXPECT_FALSE(embedded.contains("[[")) << "embedded = " << embedded;
    EXPECT_TRUE(embedded.contains("Куня week")) << "embedded = " << embedded;
    EXPECT_TRUE(embedded.contains("Куни went to Prague.")) << "embedded = " << embedded;
}

// =====================================================================
// The cache: the folder is re-read only when it may have changed
// =====================================================================

TEST(DigestsUnit, UnchangedFolderIsNotReRead) {
    auto diaryDir = makeDigestsDiaryDir("digests_cache_diary");
    writeDigest(diaryDir, "digest-L1-0001 Alpha summary", "# Alpha\nalpha text");

    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 1.0, 0.0, 0.0 });
    });

    Digests digests({ .diaryDir = diaryDir });
    const std::valarray<double> queryVector { 1.0, 0.0, 0.0 };

    ASSERT_EQ(util::await_synchronously(digests.related(diary, queryVector, 10)).size(), 1);
    EXPECT_EQ(digests.listingReadsForTests(), 1);

    // a second search and a lookup are served from the cache: still exactly one folder read
    ASSERT_EQ(util::await_synchronously(digests.related(diary, queryVector, 10)).size(), 1);
    EXPECT_TRUE(digests.find("digest-L1-0001").hasValue());
    EXPECT_EQ(digests.listingReadsForTests(), 1);
}

TEST(DigestsUnit, FolderChangeIsNoticed) {
    auto diaryDir = makeDigestsDiaryDir("digests_cache_change_diary");
    writeDigest(diaryDir, "digest-L1-0001 Alpha summary", "# Alpha\nalpha text");

    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    int alphaEmbeds = 0;
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .WillRepeatedly(Invoke([&](IOpenAIChat::Params, AString input) {
            if (input.lowercase().contains("alpha")) {
                ++alphaEmbeds;
            }
            return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 1.0, 0.0, 0.0 });
        }));

    Digests digests({ .diaryDir = diaryDir });
    const std::valarray<double> queryVector { 1.0, 0.0, 0.0 };
    ASSERT_EQ(util::await_synchronously(digests.related(diary, queryVector, 10)).size(), 1);
    EXPECT_EQ(alphaEmbeds, 1);

    // a digest added by the offline indexer: the next call picks it up without waiting for the TTL, because the
    // folder's modification time changed
    writeDigest(diaryDir, "digest-L1-0002 Beta summary", "# Beta\nbeta text");
    auto second = util::await_synchronously(digests.related(diary, queryVector, 10));
    ASSERT_EQ(second.size(), 2);
    // the two digests tie exactly (identical vectors over the identical query): exact ties fall to the digest
    // id, larger first - the deliberate tie-break of Digests::related
    EXPECT_EQ(second[0].digest.id, "digest-L1-0002");
    EXPECT_EQ(second[1].digest.id, "digest-L1-0001");
    EXPECT_TRUE(digests.find("digest-L1-0002").hasValue());

    // the listing refresh kept the embeddings: the old digest was not re-embedded
    EXPECT_EQ(alphaEmbeds, 1);
}

// =====================================================================
// The bound on the lazy embedding
// =====================================================================

TEST(DigestsUnit, LazyEmbeddingsAreBounded) {
    auto diaryDir = makeDigestsDiaryDir("digests_bounded_diary");
    constexpr int DIGEST_COUNT = 8;   // twice the gate limit
    for (int i = 1; i <= DIGEST_COUNT; ++i) {
        writeDigest(diaryDir, "digest-L1-{:04} D{}"_format(i, i), "# D{}\ntext of D{}"_format(i, i));
    }

    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });

    std::atomic<int> inFlight = 0;
    std::atomic<int> maxInFlight = 0;
    AVector<std::thread> requests;
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .WillRepeatedly(Invoke([&](IOpenAIChat::Params, AString) {
            return AFuture<std::valarray<double>>::create([&](auto resolver) {
                requests.emplace_back([resolver, &inFlight, &maxInFlight] {
                    const auto now = ++inFlight;
                    maxInFlight = std::max(maxInFlight.load(), now);
                    std::this_thread::sleep_for(300ms);
                    --inFlight;
                    resolver.supplyValue(std::valarray<double> { 1.0, 0.0, 0.0 });
                });
            });
        }));

    Digests digests({ .diaryDir = diaryDir });
    const std::valarray<double> queryVector { 1.0, 0.0, 0.0 };
    auto all = util::await_synchronously(digests.related(diary, queryVector, 10));
    for (auto& request : requests) {
        request.join();
    }

    // the gate lets at most the limit through at once, but is not a serialization: the requests do overlap
    EXPECT_LE(maxInFlight.load(), Diary::MAX_LAZY_EMBEDDINGS_IN_FLIGHT);
    EXPECT_GE(maxInFlight.load(), 2);
    ASSERT_EQ(all.size(), DIGEST_COUNT);
    for (int i = 1; i <= DIGEST_COUNT; ++i) {
        EXPECT_TRUE((diaryDir / ".kuni" / "embeddings" / "digest-L1-{:04}.bin"_format(i)).isRegularFileExists())
            << "digest-L1-" << i;
    }
}

// Exact ties in the digest ranking fall to the digest id, larger first - deterministically, instead of
// whatever the unstable partial_sort left: three digests embedded to the same vector come out newest id first.
TEST(DigestsUnit, ExactTiesFallToTheDigestId) {
    auto diaryDir = makeDigestsDiaryDir("digests_tie_diary");
    writeDigest(diaryDir, "digest-L1-0003 Gamma summary", "# Gamma\ngamma text");
    writeDigest(diaryDir, "digest-L1-0001 Alpha summary", "# Alpha\nalpha text");
    writeDigest(diaryDir, "digest-L1-0002 Beta summary", "# Beta\nbeta text");

    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(3).WillRepeatedly(Invoke([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double> { 1.0, 0.0, 0.0 });
    }));

    Digests digests({ .diaryDir = diaryDir });
    const std::valarray<double> queryVector { 1.0, 0.0, 0.0 };
    const auto found = util::await_synchronously(digests.related(diary, queryVector, 10));
    ASSERT_EQ(found.size(), 3);
    EXPECT_EQ(found[0].digest.id, "digest-L1-0003");
    EXPECT_EQ(found[1].digest.id, "digest-L1-0002");
    EXPECT_EQ(found[2].digest.id, "digest-L1-0001");
}
