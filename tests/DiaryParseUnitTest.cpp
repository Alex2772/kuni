#include "Diary.h"

#include "AUI/Common/AByteBuffer.h"
#include "AUI/IO/AFileInputStream.h"
#include "common.h"

#include <gmock/gmock.h>

// =====================================================================
// Diary::parse
// =====================================================================

TEST(DiaryParseUnit, ParseWithoutMetadata) {
    auto entries = AVector<Diary::Entry>{
        { .id = "entry1", .text = "Just a regular diary entry without metadata." }
    };
    auto result = Diary::parse(entries);

    ASSERT_EQ(result.size(), 1);
    EXPECT_EQ(result.front().id, "entry1");
    EXPECT_EQ(result.front().freeformBody, "Just a regular diary entry without metadata.");
    EXPECT_EQ(result.front().metadata.usageCount, 0);
    EXPECT_EQ(result.front().metadata.lastUsed, "never");
}

TEST(DiaryParseUnit, ParseWithMetadata) {
    auto entries = AVector<Diary::Entry>{
        { .id = "test1", .text = "---\n{\"score\": 0.0, \"lastUsed\": \"2026-01-01\", \"usageCount\": 5, \"embedding\": []}\n---\nToday was a great day!" }
    };
    auto result = Diary::parse(entries);

    ASSERT_EQ(result.size(), 1);
    EXPECT_EQ(result.front().id, "test1");
    EXPECT_EQ(result.front().freeformBody, "Today was a great day!");
    EXPECT_EQ(result.front().metadata.usageCount, 5);
    EXPECT_EQ(result.front().metadata.lastUsed, "2026-01-01");
}

TEST(DiaryParseUnit, ParseCorruptedMetadata) {
    auto entries = AVector<Diary::Entry>{
        { .id = "bad", .text = "---\n{invalid json\n---\nBody text here" }
    };
    auto result = Diary::parse(entries);

    // Should gracefully handle corrupted metadata and treat entire text as body
    ASSERT_EQ(result.size(), 1);
    EXPECT_EQ(result.front().id, "bad");
    EXPECT_EQ(result.front().freeformBody, "---\n{invalid json\n---\nBody text here");
    EXPECT_EQ(result.front().metadata.usageCount, 0);
}

TEST(DiaryParseUnit, ParseMultipleEntries) {
    auto entries = AVector<Diary::Entry>{
        { .id = "e1", .text = "---\n{\"score\": 0.0, \"lastUsed\": \"never\", \"usageCount\": 3, \"embedding\": []}\n---\nFirst entry" },
        { .id = "e2", .text = "Second entry without metadata" },
        { .id = "e3", .text = "---\n{\"score\": 0.0, \"lastUsed\": \"never\", \"usageCount\": 10, \"embedding\": []}\n---\nThird entry" },
    };
    auto result = Diary::parse(entries);

    ASSERT_EQ(result.size(), 3);

    auto it = result.begin();
    EXPECT_EQ(it->id, "e1");
    EXPECT_EQ(it->freeformBody, "First entry");
    EXPECT_EQ(it->metadata.usageCount, 3);
    ++it;

    EXPECT_EQ(it->id, "e2");
    EXPECT_EQ(it->freeformBody, "Second entry without metadata");
    EXPECT_EQ(it->metadata.usageCount, 0);
    ++it;

    EXPECT_EQ(it->id, "e3");
    EXPECT_EQ(it->freeformBody, "Third entry");
    EXPECT_EQ(it->metadata.usageCount, 10);
}

TEST(DiaryParseUnit, ParseMetadataOnlyNoBody) {
    auto entries = AVector<Diary::Entry>{
        { .id = "metaonly", .text = "---\n{\"score\": 0.0, \"lastUsed\": \"never\", \"usageCount\": 1, \"embedding\": []}\n---\n " }
    };
    auto result = Diary::parse(entries);

    ASSERT_EQ(result.size(), 1);
    EXPECT_EQ(result.front().id, "metaonly");
    EXPECT_EQ(result.front().freeformBody, " ");
    EXPECT_EQ(result.front().metadata.usageCount, 1);
}

TEST(DiaryParseUnit, ParseEmptyInput) {
    auto entries = AVector<Diary::Entry>{
        { .id = "empty", .text = "" }
    };
    auto result = Diary::parse(entries);

    ASSERT_EQ(result.size(), 1);
    EXPECT_EQ(result.front().id, "empty");
    EXPECT_TRUE(result.front().freeformBody.empty());
    EXPECT_EQ(result.front().metadata.usageCount, 0);
}

TEST(DiaryParseUnit, ParseWithScoreAndConfidence) {
    auto entries = AVector<Diary::Entry>{
        { .id = "scored", .text = "---\n{\"score\": 0.85, \"confidence\": 0.5, \"lastUsed\": \"never\", \"usageCount\": 2, \"embedding\": []}\n---\nImportant memory" }
    };
    auto result = Diary::parse(entries);

    ASSERT_EQ(result.size(), 1);
    EXPECT_EQ(result.front().freeformBody, "Important memory");
    EXPECT_FLOAT_EQ(result.front().metadata.score, 0.85f);
    EXPECT_FLOAT_EQ(result.front().metadata.confidence, 0.5f);
    EXPECT_EQ(result.front().metadata.usageCount, 2);
}

TEST(DiaryParseUnit, ParseWithEmbedding) {
    auto entries = AVector<Diary::Entry>{
        { .id = "emb", .text = "---\n{\"score\": 0.0, \"lastUsed\": \"never\", \"usageCount\": 0, \"embedding\": [0.1, 0.2, 0.3]}\n---\nHas embedding" }
    };
    auto result = Diary::parse(entries);

    ASSERT_EQ(result.size(), 1);
    EXPECT_EQ(result.front().freeformBody, "Has embedding");
    ASSERT_EQ(result.front().metadata.embedding.size(), 3);
    EXPECT_DOUBLE_EQ(result.front().metadata.embedding[0], 0.1);
    EXPECT_DOUBLE_EQ(result.front().metadata.embedding[1], 0.2);
    EXPECT_DOUBLE_EQ(result.front().metadata.embedding[2], 0.3);
}

TEST(DiaryParseUnit, ParseTrimsNewlines) {
    auto entries = AVector<Diary::Entry>{
        { .id = "trim", .text = "\n\n---\n{\"score\": 0.0, \"lastUsed\": \"never\", \"usageCount\": 1, \"embedding\": []}\n---\n\nContent\n\n" }
    };
    auto result = Diary::parse(entries);

    ASSERT_EQ(result.size(), 1);
    // Diary::parse trims '\n' from entry.text before processing.
    // The body after metadata may have leading/trailing whitespace trimmed.
    EXPECT_EQ(std::string(result.front().freeformBody), "\nContent");
    EXPECT_EQ(result.front().metadata.usageCount, 1);
}

// =====================================================================
// Tolerant frontmatter reader (the new block-YAML format)
// =====================================================================

namespace {
Diary::EntryEx parseOne(const char* text) {
    auto result = Diary::parse(AVector<Diary::Entry>{ { .id = "file1", .text = text } });
    EXPECT_EQ(result.size(), 1);
    return result.front();
}
}

TEST(DiaryParseUnit, ParseNewFormatHeader) {
    auto entry = parseOne("---\nid: 1792838400\nscore: 4.03\nlastUsed: \"2026-11-02 10:11:12\"\nusageCount: 5\n---\n<body>");
    EXPECT_EQ(entry.id, "1792838400");
    EXPECT_EQ(entry.fileName, "file1");
    EXPECT_EQ(entry.freeformBody, "<body>");
    EXPECT_FLOAT_EQ(entry.metadata.score, 4.03f);
    EXPECT_EQ(entry.metadata.lastUsed, "2026-11-02 10:11:12");
    EXPECT_EQ(entry.metadata.usageCount, 5);
    EXPECT_TRUE(entry.extraFrontmatter.empty());
}

TEST(DiaryParseUnit, ParseObsidianStyleHeader) {
    // Obsidian rewrites the header when a property is edited: keys reordered and quoted arbitrarily, its own keys
    // added in block and flow style.
    auto entry = parseOne("---\nusageCount: 7\nlastUsed: never\n\"score\": 1.5\nid: \"1792838400\"\n"
                          "tags:\n  - a\n  - b\naliases: [foo, bar]\nmood: happy\n---\nbody text");
    EXPECT_EQ(entry.id, "1792838400");
    EXPECT_FLOAT_EQ(entry.metadata.score, 1.5f);
    EXPECT_EQ(entry.metadata.lastUsed, "never");
    EXPECT_EQ(entry.metadata.usageCount, 7);
    EXPECT_EQ(entry.freeformBody, "body text");
    // what Kuni does not understand is preserved verbatim
    ASSERT_EQ(entry.extraFrontmatter.size(), 5);
    EXPECT_EQ(entry.extraFrontmatter[0], "tags:");
    EXPECT_EQ(entry.extraFrontmatter[1], "  - a");
    EXPECT_EQ(entry.extraFrontmatter[2], "  - b");
    EXPECT_EQ(entry.extraFrontmatter[3], "aliases: [foo, bar]");
    EXPECT_EQ(entry.extraFrontmatter[4], "mood: happy");
}

TEST(DiaryParseUnit, ParseEmptyFrontmatter) {
    auto entry = parseOne("---\n---\nbody");
    EXPECT_EQ(entry.id, "file1");
    EXPECT_EQ(entry.freeformBody, "body");
    EXPECT_EQ(entry.metadata.usageCount, 0);
    EXPECT_EQ(entry.metadata.lastUsed, "never");
}

TEST(DiaryParseUnit, ParseFrontmatterWithDotsTerminator) {
    auto entry = parseOne("---\nid: 55\n...\nbody");
    EXPECT_EQ(entry.id, "55");
    EXPECT_EQ(entry.freeformBody, "body");
}

TEST(DiaryParseUnit, ParseLeadingBlankLinesAndBom) {
    auto entry = parseOne("\n\n\xEF\xBB\xBF---\nusageCount: 2\n---\nhello");
    EXPECT_EQ(entry.metadata.usageCount, 2);
    EXPECT_EQ(entry.freeformBody, "hello");
}

TEST(DiaryParseUnit, ParseCrlfLineEndings) {
    auto entry = parseOne("---\r\nid: 5\r\nlastUsed: \"2026-01-01\"\r\n---\r\nbody");
    EXPECT_EQ(entry.id, "5");
    EXPECT_EQ(entry.metadata.lastUsed, "2026-01-01");
    EXPECT_EQ(entry.freeformBody, "body");
}

TEST(DiaryParseUnit, ParseHeaderIdOverridesStem) {
    auto result = Diary::parse(AVector<Diary::Entry>{ { .id = "1774016562", .text = "---\nid: 1792838400\n---\nbody" } });
    ASSERT_EQ(result.size(), 1);
    EXPECT_EQ(result.front().id, "1792838400");
    EXPECT_EQ(result.front().fileName, "1774016562");
}

TEST(DiaryParseUnit, ParseUnterminatedFrontmatterIsBody) {
    auto entry = parseOne("---\nid: 5\nno closing delimiter at all");
    // the whole text is the body
    EXPECT_EQ(entry.id, "file1");
    EXPECT_EQ(entry.freeformBody, "---\nid: 5\nno closing delimiter at all");
}

TEST(DiaryParseUnit, ParseUnparseableKeysCountAsAbsent) {
    auto entry = parseOne("---\nid: 7\nscore: banana\nusageCount: xyz\nmood: happy\n---\nbody");
    EXPECT_EQ(entry.id, "7");
    EXPECT_FLOAT_EQ(entry.metadata.score, 0.f);
    EXPECT_EQ(entry.metadata.usageCount, 0);
    // the unknown property is preserved
    ASSERT_EQ(entry.extraFrontmatter.size(), 1);
    EXPECT_EQ(entry.extraFrontmatter[0], "mood: happy");
}

TEST(DiaryParseUnit, SerializeEntryExactText) {
    auto entry = Diary::EntryEx {
        .id = "1792838400",
        .fileName = "2026-11-02 10-11-12 Some title",
        .metadata = {
            .score = 4.03f,
            .lastUsed = "2026-11-02 10:11:12",
            .usageCount = 5,
        },
        .freeformBody = "hello world",
    };
    EXPECT_EQ(Diary::serializeEntry(entry),
              "---\nid: 1792838400\nscore: 4.03\nlastUsed: \"2026-11-02 10:11:12\"\nusageCount: 5\n---\nhello world\n");
}

TEST(DiaryParseUnit, SerializeEntryRoundTripWithExtras) {
    auto entry = Diary::EntryEx {
        .id = "1792838400",
        .metadata = {
            .score = 4.0315f,
            .lastUsed = "never",
            .usageCount = 1,
        },
        .extraFrontmatter = AStringVector{ "tags: [memory, test]", "aliases: my_alias" },
        .freeformBody = "hello world",
    };
    auto text = Diary::serializeEntry(entry);
    // score is rounded to at most 4 decimals; confidence is not written
    EXPECT_EQ(text, "---\nid: 1792838400\nscore: 4.0315\nlastUsed: \"never\"\nusageCount: 1\n"
                    "tags: [memory, test]\naliases: my_alias\n---\nhello world\n");
    auto parsed = Diary::parse(AVector<Diary::Entry>{ { .id = "1792838400", .text = text } });
    ASSERT_EQ(parsed.size(), 1);
    EXPECT_EQ(parsed.front().id, "1792838400");
    EXPECT_FLOAT_EQ(parsed.front().metadata.score, 4.0315f);
    EXPECT_EQ(parsed.front().metadata.lastUsed, "never");
    EXPECT_EQ(parsed.front().metadata.usageCount, 1);
    EXPECT_EQ(parsed.front().extraFrontmatter, entry.extraFrontmatter);
    EXPECT_EQ(parsed.front().freeformBody, "hello world");
}

TEST(DiaryParseUnit, RealOldFormatFixturesLoad) {
    auto dir = TEST_DATA / "random_diary_entries";
    AVector<Diary::Entry> entries;
    for (const auto& path : dir.listDir()) {
        if (!path.isRegularFileExists() || path.extension() != "md") {
            continue;
        }
        entries << Diary::Entry {
            .id = path.filenameWithoutExtension(),
            .text = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(path))),
        };
    }
    ASSERT_EQ(entries.size(), 30);
    auto parsed = Diary::parse(std::move(entries));
    ASSERT_EQ(parsed.size(), 30);
    for (const auto& entry : parsed) {
        // every legacy fixture has a one-line JSON header with a 4096-dim embedding
        EXPECT_EQ(entry.metadata.embedding.size(), 4096) << entry.fileName;
        EXPECT_NE(entry.metadata.lastUsed, "") << entry.fileName;
        EXPECT_FALSE(entry.freeformBody.empty()) << entry.fileName;
        EXPECT_EQ(entry.id, entry.fileName) << entry.fileName;
    }
}
