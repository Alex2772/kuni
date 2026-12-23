//
// Offline tests of the Obsidian-safe diary storage: block-YAML frontmatter, readable file names, the embedding
// sidecar store and the diary-migrate command.
//

#include "Diary.h"
#include "OpenAIMock.h"

#include "AUI/Common/AByteBuffer.h"
#include "AUI/IO/AFileInputStream.h"
#include "AUI/IO/AFileOutputStream.h"
#include "AUI/Logging/ALogger.h"
#include "AUI/Thread/AEventLoop.h"
#include "util/await_synchronously.h"

#include <gmock/gmock.h>

#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <thread>

using namespace std::chrono_literals;

namespace {

const auto TEST_DIR = APath("test_data") / "diary_storage";
const auto MIGRATE_DIR = APath("test_data") / "diary_migrate";

void resetTestDir(const APath& path) {
    if (path.isDirectoryExists()) {
        path.removeFileRecursive();
    }
    path.makeDirs();
}

Diary::EntryEx entryForSave(AString id, AString body) {
    return Diary::EntryEx {
        .id = std::move(id),
        .metadata = {
            .score = 0.5f,
            .lastUsed = "never",
        },
        .extraFrontmatter = AStringVector { "tags: [storage, test]" },
        .freeformBody = std::move(body),
    };
}

/**
 * @brief A sidecar record of the old format (version 1: no fingerprint), built byte for byte.
 */
AByteBuffer legacyRecordBytes(const std::valarray<double>& vector) {
    AByteBuffer buffer;
    buffer.resize(16 + vector.size() * sizeof(float));
    auto* dst = buffer.data();
    std::memcpy(dst, "KEMB", 4);
    const std::uint32_t fields[] = {1, std::uint32_t(vector.size()), 1};
    for (std::size_t i = 0; i < std::size(fields); ++i) {
        dst[4 + i * 4 + 0] = static_cast<char>(fields[i] & 0xff);
        dst[4 + i * 4 + 1] = static_cast<char>((fields[i] >> 8) & 0xff);
        dst[4 + i * 4 + 2] = static_cast<char>((fields[i] >> 16) & 0xff);
        dst[4 + i * 4 + 3] = static_cast<char>((fields[i] >> 24) & 0xff);
    }
    auto* floats = reinterpret_cast<float*>(dst + 16);
    for (std::size_t i = 0; i < vector.size(); ++i) {
        floats[i] = static_cast<float>(vector[i]);
    }
    return buffer;
}

void writeLegacyRecord(const APath& storeDir, AStringView id, const std::valarray<double>& vector) {
    EmbeddingStore store(storeDir);
    storeDir.makeDirs();
    AFileOutputStream(store.pathTo(id)) << legacyRecordBytes(vector);
}

/**
 * @brief Sets the file's modification time explicitly: the mtime-based rule of the old-format records is proven
 *       against real times, and consecutive writes within one test would otherwise land in the same second.
 */
void setMtimeSeconds(const APath& file, std::int64_t seconds) {
    const struct timespec times[2] = {{static_cast<time_t>(seconds), 0}, {static_cast<time_t>(seconds), 0}};
    ASSERT_EQ(::utimensat(AT_FDCWD, file.toStdString().c_str(), times, 0), 0) << file;
}

}   // namespace

// =====================================================================
// Save / round trip
// =====================================================================

TEST(DiaryStorageUnit, SaveWritesYamlHeaderAndSidecar) {
    resetTestDir(TEST_DIR);
    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = _new<OpenAIMock>() });

    auto entry = entryForSave("1792838400", "hello world");
    entry.metadata.embedding = std::valarray<double> { 1.0, 2.0, 3.0 };
    diary.save(entry);

    // the note is a readable Markdown file with a block-YAML header; the embedding is not in the note.
    // a fresh entry (no file name yet) is named after its id and its first body line
    auto fileContent = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(TEST_DIR / "2026-10-24 10-40-00 hello world.md")));
    EXPECT_EQ(fileContent, "---\nid: 1792838400\nscore: 0.5\nlastUsed: \"never\"\nusageCount: 0\n"
                           "tags: [storage, test]\n---\nhello world\n");
    EXPECT_FALSE(fileContent.contains("embedding"));

    // the embedding went to the sidecar store, keyed by the entry id
    EmbeddingStore store(TEST_DIR / ".kuni" / "embeddings");
    auto record = store.load("1792838400");
    ASSERT_TRUE(record.hasValue());
    EXPECT_EQ(record->wholeText.size(), 3);
    EXPECT_DOUBLE_EQ(record->wholeText[1], 2.0);

    // a fresh entry (no file name yet) is named after its id and its first body line
    auto unnamed = entryForSave("1792838401", "A fresh entry\nwith more text");
    diary.save(unnamed);
    EXPECT_TRUE((TEST_DIR / "2026-10-24 10-40-01 A fresh entry.md").isRegularFileExists());
}

TEST(DiaryStorageUnit, ReloadRoundTripKeepsIdentityAndName) {
    resetTestDir(TEST_DIR);
    auto openAI = _new<OpenAIMock>();
    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = openAI });

    auto entry = entryForSave("1792838400", "# Heading becomes title\nmore text");
    entry.fileName = Diary::fileNameFor(entry.id, entry.freeformBody);
    diary.save(entry);
    diary.reload();

    const auto& list = diary.list();
    ASSERT_EQ(list.size(), 1);
    EXPECT_EQ(list.front().id, "1792838400");
    EXPECT_EQ(list.front().fileName, entry.fileName);
    EXPECT_EQ(list.front().freeformBody, entry.freeformBody);
    EXPECT_EQ(list.front().extraFrontmatter, entry.extraFrontmatter);
    EXPECT_FLOAT_EQ(list.front().metadata.score, 0.5f);
    // the embedding is loaded lazily: not parsed from disk with the note
    EXPECT_EQ(list.front().metadata.embedding.size(), 0);
    EXPECT_TRUE((TEST_DIR / ".obsidian" / "app.json").isRegularFileExists());
}

// The legacy header carried a confidence for some entries; a rewrite (re-embedding, usage counter) must not lose it.
TEST(DiaryStorageUnit, ConfidenceSurvivesRewrite) {
    resetTestDir(TEST_DIR);
    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = _new<OpenAIMock>() });

    auto entry = entryForSave("1792838400", "hello world");
    entry.metadata.embedding = std::valarray<double> { 1.0, 2.0, 3.0 };
    entry.metadata.confidence = 0.4f;
    diary.save(entry);

    diary.reload();
    const auto reloaded = diary.list().front();
    EXPECT_FLOAT_EQ(reloaded.metadata.confidence, 0.4f);

    diary.save(reloaded);   // what diary_read does after bumping the usage counter
    const auto fileContent =
        AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(TEST_DIR / "2026-10-24 10-40-00 hello world.md")));
    EXPECT_TRUE(fileContent.contains("\nconfidence: 0.4\n")) << fileContent;
}

TEST(DiaryStorageUnit, UnknownKeysSurviveSave) {
    resetTestDir(TEST_DIR);
    auto openAI = _new<OpenAIMock>();
    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = openAI });

    // a note the user decorated with their own properties
    AFileOutputStream(TEST_DIR / "1792838400.md") << AString("---\nid: 1792838400\nscore: 0.25\nlastUsed: \"never\"\n"
                                                             "usageCount: 1\naliases: [my_note]\ntags:\n  - zettel\n---\n"
                                                             "user content\n");
    diary.reload();

    // the save path: exactly what #ask and the Worker do after mutating a scored entry
    auto modified = *diary.list().begin();
    modified.metadata.score = 0.75f;
    modified.incrementUsageCount();
    diary.save(modified);   // writes the entry back

    auto fileContent = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(TEST_DIR / "1792838400.md")));
    EXPECT_TRUE(fileContent.contains("aliases: [my_note]"));
    EXPECT_TRUE(fileContent.contains("tags:"));
    EXPECT_TRUE(fileContent.contains("  - zettel"));
    EXPECT_TRUE(fileContent.contains("score: 0.75"));
    EXPECT_FALSE(fileContent.contains("score: 0.25"));

    // and they survive another round trip
    diary.reload();
    ASSERT_EQ(diary.list().size(), 1);
    EXPECT_EQ(diary.list().front().extraFrontmatter.size(), 3);
    EXPECT_EQ(diary.list().front().freeformBody, "user content");
}

TEST(DiaryStorageUnit, LegacyHeaderConvertsInPlaceOnSave) {
    resetTestDir(TEST_DIR);
    auto openAI = _new<OpenAIMock>();
    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = openAI });

    AFileOutputStream(TEST_DIR / "1792838400.md")
        << AString("---\n{\"score\": 1.5, \"confidence\": 0.5, \"lastUsed\": \"2026-01-01 00:00:00\", \"usageCount\": 3, "
                   "\"embedding\": [1.0, -2.0, 0.5]}\n---\nlegacy content\n");
    diary.reload();

    ASSERT_EQ(diary.list().size(), 1);
    // the legacy embedding is used right away...
    EXPECT_EQ(diary.list().front().metadata.embedding.size(), 3);
    EXPECT_FLOAT_EQ(diary.list().front().metadata.confidence, 0.5f);

    diary.save(*diary.list().begin());

    // ...and moved into the store on the next save; the note no longer carries the vector
    EmbeddingStore store(TEST_DIR / ".kuni" / "embeddings");
    auto record = store.load("1792838400");
    ASSERT_TRUE(record.hasValue());
    EXPECT_DOUBLE_EQ(record->wholeText[1], -2.0);

    auto fileContent = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(TEST_DIR / "1792838400.md")));
    EXPECT_TRUE(fileContent.startsWith("---\nid: 1792838400\n"));
    EXPECT_FALSE(fileContent.contains("embedding"));
    EXPECT_TRUE(fileContent.contains("legacy content"));

    // the file keeps its legacy name: renaming is the migration command's job
    EXPECT_EQ(diary.list().front().fileName, "1792838400");
}

// =====================================================================
// Sidecar store
// =====================================================================

TEST(DiaryStorageUnit, SidecarRoundTripWithChunks) {
    resetTestDir(TEST_DIR);
    EmbeddingStore store(TEST_DIR / "embeddings");

    store.store("1792838400", EmbeddingStore::Record {
        .wholeText = std::valarray<double> { 1.0, 2.0, 3.0 },
        .chunkEmbeddings = AVector<std::valarray<double>> { std::valarray<double> { 4.0, 5.0, 6.0 } },
    });

    auto record = store.load("1792838400");
    ASSERT_TRUE(record.hasValue());
    ASSERT_EQ(record->wholeText.size(), 3);
    EXPECT_DOUBLE_EQ(record->wholeText[0], 1.0);
    ASSERT_EQ(record->chunkEmbeddings.size(), 1);
    EXPECT_DOUBLE_EQ(record->chunkEmbeddings[0][2], 6.0);
}

namespace {
AByteBuffer validRecordBytes() {
    EmbeddingStore store(APath("test_data") / "diary_storage" / "embeddings");
    store.store("1792838402", std::valarray<double> { 1.0, 2.0, 3.0 }, EmbeddingStore::fingerprint("whatever"));
    return AByteBuffer::fromStream(AFileInputStream(store.pathTo("1792838402")));
}
}

TEST(DiaryStorageUnit, SidecarRecordMissingEmptyOrCorruptYieldsNoEmbedding) {
    resetTestDir(TEST_DIR);
    EmbeddingStore store(TEST_DIR / "embeddings");

    // missing record
    EXPECT_FALSE(store.load("no_such_entry").hasValue());

    auto valid = validRecordBytes();

    // empty record
    {
        AFileOutputStream(store.pathTo("broken")) << AString("");
        EXPECT_FALSE(store.load("broken").hasValue());
    }
    // garbage instead of the header
    {
        AFileOutputStream(store.pathTo("broken")) << AString("i am not a record at all.....");
        EXPECT_FALSE(store.load("broken").hasValue());
    }
    // truncated record
    {
        AFileOutputStream out(store.pathTo("broken"));
        out.write(valid.data(), valid.size() - 3);
        EXPECT_FALSE(store.load("broken").hasValue());
    }
    // padded record
    {
        std::string padded(reinterpret_cast<const char*>(valid.data()), valid.size());
        padded.resize(padded.size() + 4, '\0');
        AFileOutputStream out(store.pathTo("broken"));
        out.write(padded.data(), padded.size());
        EXPECT_FALSE(store.load("broken").hasValue());
    }
    // count of 0 is corrupt
    {
        AByteBuffer zeroCount = valid;
        zeroCount.data()[12] = 0;
        AFileOutputStream(store.pathTo("broken")) << zeroCount;
        EXPECT_FALSE(store.load("broken").hasValue());
    }
    // a record claiming the fingerprint format but truncated inside its header is corrupt, not readable
    {
        AByteBuffer shortV2(valid);
        shortV2.resize(20);   // 16 bytes of the v1-sized header + 4 bytes: not enough for the fingerprint
        AFileOutputStream(store.pathTo("broken")) << shortV2;
        EXPECT_FALSE(store.load("broken").hasValue());
    }
    // a good record still loads after all that
    {
        AFileOutputStream(store.pathTo("good")) << valid;
        auto record = store.load("good");
        ASSERT_TRUE(record.hasValue());
        EXPECT_EQ(record->wholeText.size(), 3);
    }
}

// =====================================================================
// File naming
// =====================================================================

TEST(DiaryStorageUnit, TitleFromBody) {
    EXPECT_EQ(Diary::titleFromBody("# Heading\ntext"), "Heading");
    EXPECT_EQ(Diary::titleFromBody("**Bold start**\ntext"), "Bold start**");
    EXPECT_EQ(Diary::titleFromBody("\n\n   indented title\ntext"), "indented title");
    EXPECT_EQ(Diary::titleFromBody("first line wins\nsecond line"), "first line wins");
    EXPECT_EQ(Diary::titleFromBody("###"), "");
    EXPECT_EQ(Diary::titleFromBody(""), "");
}

TEST(DiaryStorageUnit, SanitizeFileName) {
    EXPECT_EQ(Diary::sanitizeFileName("a/b\\c:d*e?f\"g<h>i|j"), "abcdefghij");
    EXPECT_EQ(Diary::sanitizeFileName("multiple   spaces\tand\ttabs"), "multiple spaces and tabs");
    EXPECT_EQ(Diary::sanitizeFileName("control\x01" "chars\x7f"), "controlchars");
    EXPECT_EQ(Diary::sanitizeFileName("trailing dots..."), "trailing dots");
    EXPECT_EQ(Diary::sanitizeFileName("trailing space "), "trailing space");
    // characters Obsidian refuses in a note name
    EXPECT_EQ(Diary::sanitizeFileName("note #1 [draft] ^x|y"), "note 1 draft xy");
    // Cyrillic survives; the cut never splits a UTF-8 sequence
    AString longTitle;
    for (int i = 0; i < 10; ++i) {
        longTitle += "лиса прислала себешку с худи и женой ";
    }
    longTitle = Diary::sanitizeFileName(longTitle);
    EXPECT_LE(longTitle.size(), 80u);
    // a cut in the middle of a character would leave a replacement character on decode; here the string survives
    // the round trip through raw bytes untouched
    auto decoded = AString::fromUtf8(longTitle.bytes());
    EXPECT_EQ(decoded, longTitle);
}

TEST(DiaryStorageUnit, FileNameFor) {
    // id 1792838400 is 2026-10-24 10:40:00 UTC
    EXPECT_EQ(Diary::fileNameFor("1792838400", "Just a body"), "2026-10-24 10-40-00 Just a body");
    // titleless body: the timestamp alone
    EXPECT_EQ(Diary::fileNameFor("1792838400", "###"), "2026-10-24 10-40-00");
    // a non-unix-seconds id is used as the prefix as is
    EXPECT_EQ(Diary::fileNameFor("my-note", "Body"), "my-note Body");
    // forbidden characters never reach the file name
    auto weird = Diary::fileNameFor("1792838400", "title with /slash/ and :colon:");
    EXPECT_FALSE(weird.contains('/'));
    EXPECT_FALSE(weird.contains(':'));
}

// =====================================================================
// On-demand embedding during query
// =====================================================================

namespace {

struct NoteMocks {
    _<OpenAIMock> openAI = _new<OpenAIMock>();
    AString noteBody { "A hand written note about Zork." };
    bool embeddingDown = false;
    std::valarray<double> noteEmbedding { 1.0, 0.0, 0.0 };
    std::valarray<double> otherEmbedding { 0.0, 1.0, 0.0 };

    NoteMocks() {
        ON_CALL(*openAI, embedding).WillByDefault([this](auto, AString input) -> AFuture<std::valarray<double>> {
            if (embeddingDown) {
                throw AException("embedding endpoint is down");
            }
            if (input == noteBody) {
                return AFuture<std::valarray<double>>::fromValue(noteEmbedding);
            }
            return AFuture<std::valarray<double>>::fromValue(otherEmbedding);
        });
    }
};
}

TEST(DiaryStorageUnit, NoteWithoutRecordIsEmbeddedOnDemand) {
    resetTestDir(TEST_DIR);
    auto mocks = NoteMocks();
    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = mocks.openAI });

    // a hand-written note without frontmatter and without a sidecar record
    AFileOutputStream(TEST_DIR / "hand-written.md") << AString(mocks.noteBody + "\n");

    auto results = util::await_synchronously(diary.query(mocks.noteEmbedding, { .maxEntryCount = 5 }));
    ASSERT_EQ(results.size(), 1);
    EXPECT_DOUBLE_EQ(results.first().relatedness, 1.0);
    EXPECT_TRUE(results.first().entry->freeformBody.contains("Zork"));

    // the generated vector was persisted, so the next query (even after a reload) needs no embedding request
    EmbeddingStore store(TEST_DIR / ".kuni" / "embeddings");
    EXPECT_TRUE(store.load("hand-written").hasValue());
    EXPECT_CALL(*mocks.openAI, embedding).Times(0);
    diary.reload();
    auto again = util::await_synchronously(diary.query(mocks.noteEmbedding, { .maxEntryCount = 5 }));
    ASSERT_EQ(again.size(), 1);
    EXPECT_DOUBLE_EQ(again.first().relatedness, 1.0);
}

TEST(DiaryStorageUnit, QuerySurvivesEmbeddingFailure) {
    resetTestDir(TEST_DIR);
    auto mocks = NoteMocks();
    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = mocks.openAI });

    AFileOutputStream(TEST_DIR / "broken.md") << AString(mocks.noteBody + "\n");
    AFileOutputStream(TEST_DIR / "fine.md") << AString("Unrelated text that embeds fine\n");
    // the fine note keeps its record (over its own text, as the app would have written it); the broken note has to
    // be embedded during the query
    EmbeddingStore store(TEST_DIR / ".kuni" / "embeddings");
    store.store("fine", mocks.otherEmbedding,
                EmbeddingStore::fingerprint(Diary::embeddingInput("Unrelated text that embeds fine")));
    mocks.embeddingDown = true;

    // the query itself must not fail; the note without an embedding is scored as unrelated, the rest as usual
    auto results = util::await_synchronously(diary.query(mocks.otherEmbedding, { .maxEntryCount = 5 }));
    ASSERT_EQ(results.size(), 2);
    EXPECT_EQ(results.first().entry->fileName, "fine");
    EXPECT_DOUBLE_EQ(results.first().relatedness, 1.0);

    // and the next query retries the note
    mocks.embeddingDown = false;
    auto retried = util::await_synchronously(diary.query(mocks.noteEmbedding, { .maxEntryCount = 5 }));
    ASSERT_EQ(retried.size(), 2);
    EXPECT_EQ(retried.first().entry->fileName, "broken");
}

TEST(DiaryStorageUnit, LazyEmbeddingsAreBounded) {
    resetTestDir(TEST_DIR);
    auto openAI = _new<OpenAIMock>();
    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = openAI });

    // a fresh instance: every note has to be embedded on the first query
    constexpr int ENTRY_COUNT = 8;   // twice the gate limit
    for (int i = 1; i <= ENTRY_COUNT; ++i) {
        AFileOutputStream(TEST_DIR / "note-{}.md"_format(i)) << AString("Anna and Lara went to the gym number {}\n"_format(i));
    }

    std::atomic<int> inFlight = 0;
    std::atomic<int> maxInFlight = 0;
    AVector<std::thread> requests;
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .WillRepeatedly(testing::Invoke([&](IOpenAIChat::Params, AString) {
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

    auto results = util::await_synchronously(
        diary.query(std::valarray<double> { 1.0, 0.0, 0.0 }, { .maxEntryCount = 30 }));
    for (auto& request : requests) {
        request.join();
    }

    // the gate lets at most the limit through at once, but is not a serialization: the requests do overlap
    EXPECT_LE(maxInFlight.load(), Diary::MAX_LAZY_EMBEDDINGS_IN_FLIGHT);
    EXPECT_GE(maxInFlight.load(), 2);
    ASSERT_EQ(results.size(), ENTRY_COUNT);
    // every note got its vector persisted despite the gate
    EmbeddingStore store(TEST_DIR / ".kuni" / "embeddings");
    for (int i = 1; i <= ENTRY_COUNT; ++i) {
        EXPECT_TRUE(store.load("note-{}"_format(i)).hasValue()) << i;
    }
}

// =====================================================================
// Embedding staleness: the record knows its input, a note edited by hand gets a fresh embedding
// =====================================================================

TEST(DiaryStorageUnit, FingerprintIsDeterministic) {
    EXPECT_EQ(EmbeddingStore::fingerprint("Anna moved to Prague"), EmbeddingStore::fingerprint("Anna moved to Prague"));
    EXPECT_NE(EmbeddingStore::fingerprint("Anna moved to Prague"), EmbeddingStore::fingerprint("Anna moved to Praha"));
    EXPECT_NE(EmbeddingStore::fingerprint(""), EmbeddingStore::fingerprint("\t"));
}

TEST(DiaryStorageUnit, EditedNoteIsReembeddedOnNextQuery) {
    resetTestDir(TEST_DIR);
    auto openAI = _new<OpenAIMock>();
    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = openAI });

    // the note as Kuni saved it: the body and a sidecar record over the same text
    auto entry = entryForSave("1792838400", "Kuni remembers the old text");
    entry.fileName = Diary::fileNameFor(entry.id, entry.freeformBody);
    entry.metadata.embedding = std::valarray<double> { 1.0, 0.0, 0.0 };
    diary.save(entry);

    // the owner fixes the note by hand tonight
    const auto notePath = TEST_DIR / (entry.fileName + ".md");
    AFileOutputStream(notePath)
        << AString("---\nid: 1792838400\nscore: 0.5\nlastUsed: \"never\"\nusageCount: 0\ntags: [storage, test]\n---\n"
                   "the owner fixed the note by hand\n");

    AString embeddedText;
    EXPECT_CALL(*openAI, embedding)
        .Times(1)   // exactly the edited note; the rest of the vault is empty
        .WillOnce(testing::Invoke([&](IOpenAIChat::Params, AString input) {
            embeddedText = input;
            return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 0.0, 1.0, 0.0 });
        }));

    Diary fresh(Diary::Init { .diaryDir = TEST_DIR, .openAI = openAI });
    const std::valarray<double> queryVector { 0.0, 1.0, 0.0 };
    auto results = util::await_synchronously(fresh.query(queryVector, { .maxEntryCount = 5 }));
    ASSERT_EQ(results.size(), 1);
    EXPECT_DOUBLE_EQ(results.first().relatedness, 1.0);
    EXPECT_EQ(embeddedText, "the owner fixed the note by hand");

    // the rewritten record knows the text it was computed over now
    EmbeddingStore store(TEST_DIR / ".kuni" / "embeddings");
    auto record = store.load("1792838400");
    ASSERT_TRUE(record.hasValue());
    EXPECT_EQ(record->inputFingerprint, EmbeddingStore::fingerprint("the owner fixed the note by hand"));
    EXPECT_EQ(record->wholeText.size(), 3);

    // the next query, even after a reload, needs no request: the record is current
    EXPECT_CALL(*openAI, embedding).Times(0);
    fresh.reload();
    auto again = util::await_synchronously(fresh.query(queryVector, { .maxEntryCount = 5 }));
    ASSERT_EQ(again.size(), 1);
    EXPECT_DOUBLE_EQ(again.first().relatedness, 1.0);
}

// The fingerprint is taken over the visible text: wrapping a name into [[markup]] is not a change for the reader,
// and the linkified old note keeps its vector.
TEST(DiaryStorageUnit, AddingLinksDoesNotReembed) {
    resetTestDir(TEST_DIR);
    auto openAI = _new<OpenAIMock>();
    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = openAI });

    auto entry = entryForSave("1792838400", "Kuni remembers the old text");
    entry.fileName = Diary::fileNameFor(entry.id, entry.freeformBody);
    entry.metadata.embedding = std::valarray<double> { 1.0, 0.0, 0.0 };
    diary.save(entry);

    // the owner wraps a name into a link; the visible text stays byte for byte the same
    const auto notePath = TEST_DIR / (entry.fileName + ".md");
    AFileOutputStream(notePath)
        << AString("---\nid: 1792838400\nscore: 0.5\nlastUsed: \"never\"\nusageCount: 0\ntags: [storage, test]\n---\n"
                   "Kuni remembers the [[Prague|old]] text\n");

    EXPECT_CALL(*openAI, embedding).Times(0);
    Diary fresh(Diary::Init { .diaryDir = TEST_DIR, .openAI = openAI });
    auto results =
        util::await_synchronously(fresh.query(std::valarray<double> { 1.0, 0.0, 0.0 }, { .maxEntryCount = 5 }));
    ASSERT_EQ(results.size(), 1);
    EXPECT_DOUBLE_EQ(results.first().relatedness, 1.0);
}

// The explicit rule for the records of the old format (no fingerprint): valid only until their note changes. The
// record written after the note still covers it; the record of a note edited later is a miss.
TEST(DiaryStorageUnit, OldFormatRecordIsValidUntilNoteChanges) {
    resetTestDir(TEST_DIR);
    auto openAI = _new<OpenAIMock>();
    const auto now = std::time(nullptr);

    // an old-format record over the note's text, written after the note: still valid
    const auto unchangedBody = AString("Anna and Lara went to the gym");
    AFileOutputStream(TEST_DIR / "unchanged.md") << unchangedBody + "\n";
    writeLegacyRecord(TEST_DIR / ".kuni" / "embeddings", "unchanged", std::valarray<double> { 1.0, 0.0, 0.0 });

    // the same, but the note was edited after its record was written: the record is a miss
    const auto editedBody = AString("Anna and Lara went to the pool instead");
    AFileOutputStream(TEST_DIR / "edited.md") << editedBody + "\n";
    writeLegacyRecord(TEST_DIR / ".kuni" / "embeddings", "edited", std::valarray<double> { 0.0, 1.0, 0.0 });
    setMtimeSeconds(TEST_DIR / ".kuni" / "embeddings" / "edited.bin", now - 120);

    int requests = 0;
    AVector<AString> embeddedInputs;
    ON_CALL(*openAI, embedding).WillByDefault(testing::Invoke([&](IOpenAIChat::Params, AString input) {
        ++requests;
        embeddedInputs << input;
        return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 0.0, 1.0, 0.0 });
    }));

    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = openAI });
    auto results =
        util::await_synchronously(diary.query(std::valarray<double> { 1.0, 0.0, 0.0 }, { .maxEntryCount = 5 }));
    ASSERT_EQ(results.size(), 2);

    // exactly one request was made: for the edited note only
    EXPECT_EQ(requests, 1);
    ASSERT_EQ(embeddedInputs.size(), 1);
    EXPECT_EQ(embeddedInputs.first(), editedBody);

    // the unchanged note was scored by its stored old-format vector, untouched
    EmbeddingStore store(TEST_DIR / ".kuni" / "embeddings");
    auto unchanged = store.load("unchanged");
    ASSERT_TRUE(unchanged.hasValue());
    EXPECT_EQ(unchanged->inputFingerprint, 0u);
    EXPECT_DOUBLE_EQ(unchanged->wholeText[0], 1.0);
}

// The adoption of the old-format records without a single embedding request: the migration stamps the fingerprint
// of each note's current text into its record, the vector is kept. Entries and digests alike; idempotent.
TEST(DiaryMigrationUnit, MigrationStampsOldRecordsWithoutRequests) {
    resetTestDir(MIGRATE_DIR);
    const auto body = AString("Kuni remembers the old text");
    AFileOutputStream(MIGRATE_DIR / "1792838400.md")
        << AString("---\nid: 1792838400\nscore: 0.5\nlastUsed: \"never\"\nusageCount: 0\n---\n" + body + "\n");
    writeLegacyRecord(MIGRATE_DIR / ".kuni" / "embeddings", "1792838400", std::valarray<double> { 1.0, 0.0, 0.0 });

    // a digest with an old-format record from the pyramid builder of the past
    (MIGRATE_DIR / "digests").makeDirs();
    AFileOutputStream(MIGRATE_DIR / "digests" / "digest-L1-0001 Week.md") << AString("# Week\nthe week was quiet\n");
    writeLegacyRecord(MIGRATE_DIR / ".kuni" / "embeddings", "digest-L1-0001", std::valarray<double> { 0.0, 1.0, 0.0 });

    // the notes are older than their records (written just now, in this order)
    const auto now = std::time(nullptr);
    setMtimeSeconds(MIGRATE_DIR / "1792838400.md", now - 120);
    setMtimeSeconds(MIGRATE_DIR / "digests" / "digest-L1-0001 Week.md", now - 120);

    const auto result = Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, false);
    EXPECT_EQ(result.migrated, 0);   // nothing legacy to convert; the run only adopts the records
    EXPECT_EQ(result.stampedRecords, 2);

    // both records keep their vectors and now know their inputs
    EmbeddingStore store(MIGRATE_DIR / ".kuni" / "embeddings");
    auto entryRecord = store.load("1792838400");
    ASSERT_TRUE(entryRecord.hasValue());
    EXPECT_EQ(entryRecord->inputFingerprint, EmbeddingStore::fingerprint(body));
    EXPECT_DOUBLE_EQ(entryRecord->wholeText[0], 1.0);
    auto digestRecord = store.load("digest-L1-0001");
    ASSERT_TRUE(digestRecord.hasValue());
    EXPECT_EQ(digestRecord->inputFingerprint, EmbeddingStore::fingerprint("Week\nthe week was quiet"));

    // a query needs no embedding request at all
    auto openAI = _new<OpenAIMock>();
    EXPECT_CALL(*openAI, embedding).Times(0);
    Diary diary(Diary::Init { .diaryDir = MIGRATE_DIR, .openAI = openAI });
    util::await_synchronously(diary.query(std::valarray<double> { 1.0, 0.0, 0.0 }, { .maxEntryCount = 5 }));

    // re-running the migration stamps nothing: idempotent
    EXPECT_EQ(Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, false).stampedRecords, 0);
}

// A hand edit made before the stamp is not adopted with the stale vector: the record of a note newer than the
// record itself stays fingerprintless, and the first query re-embeds the note.
TEST(DiaryMigrationUnit, MigrationSkipsRecordOfNoteChangedBeforeStamp) {
    resetTestDir(MIGRATE_DIR);
    const auto editedBody = AString("the owner fixed the note by hand");
    AFileOutputStream(MIGRATE_DIR / "1792838400.md")
        << AString("---\nid: 1792838400\nscore: 0.5\nlastUsed: \"never\"\nusageCount: 0\n---\n" + editedBody + "\n");
    writeLegacyRecord(MIGRATE_DIR / ".kuni" / "embeddings", "1792838400", std::valarray<double> { 1.0, 0.0, 0.0 });
    // the record predates the note's current text
    setMtimeSeconds(MIGRATE_DIR / ".kuni" / "embeddings" / "1792838400.bin", std::time(nullptr) - 120);

    const auto result = Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, false);
    EXPECT_EQ(result.stampedRecords, 0);

    // the record was not adopted: the first query embeds the note exactly once
    auto openAI = _new<OpenAIMock>();
    AString embeddedText;
    EXPECT_CALL(*openAI, embedding).Times(1).WillOnce(testing::Invoke([&](IOpenAIChat::Params, AString input) {
        embeddedText = input;
        return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 0.0, 1.0, 0.0 });
    }));
    Diary diary(Diary::Init { .diaryDir = MIGRATE_DIR, .openAI = openAI });
    util::await_synchronously(diary.query(std::valarray<double> { 0.0, 1.0, 0.0 }, { .maxEntryCount = 5 }));
    EXPECT_EQ(embeddedText, editedBody);

    // the fresh record knows the edited text
    EmbeddingStore store(MIGRATE_DIR / ".kuni" / "embeddings");
    auto record = store.load("1792838400");
    ASSERT_TRUE(record.hasValue());
    EXPECT_EQ(record->inputFingerprint, EmbeddingStore::fingerprint(editedBody));
}

TEST(DiaryStorageUnit, CorruptedRecordIsReembeddedOnQuery) {
    resetTestDir(TEST_DIR);
    auto openAI = _new<OpenAIMock>();
    const auto body = AString("Anna and Lara went to the gym");
    AFileOutputStream(TEST_DIR / "gym.md") << body + "\n";
    (TEST_DIR / ".kuni" / "embeddings").makeDirs();
    AFileOutputStream(TEST_DIR / ".kuni" / "embeddings" / "gym.bin") << AString("i am not a record at all.....");

    EXPECT_CALL(*openAI, embedding).Times(1).WillOnce(testing::Invoke([&](IOpenAIChat::Params, AString) {
        return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 1.0, 0.0, 0.0 });
    }));
    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = openAI });
    auto results =
        util::await_synchronously(diary.query(std::valarray<double> { 1.0, 0.0, 0.0 }, { .maxEntryCount = 5 }));
    ASSERT_EQ(results.size(), 1);
}

// embedMissing embeds every note without a VALID record: the stale one (the text changed since the vector was
// computed) is embedded again; the second call is a no-op.
TEST(DiaryStorageUnit, EmbedMissingReembedsStaleRecord) {
    resetTestDir(TEST_DIR);
    auto openAI = _new<OpenAIMock>();
    const auto newBody = AString("the owner fixed the note by hand");
    AFileOutputStream(TEST_DIR / "fixed.md")
        << AString("---\nid: 1792838400\nscore: 0.5\nlastUsed: \"never\"\nusageCount: 0\n---\n" + newBody + "\n");
    // a record of the current format, but over the text the note had before the edit
    EmbeddingStore store(TEST_DIR / ".kuni" / "embeddings");
    store.store("1792838400", std::valarray<double> { 1.0, 0.0, 0.0 },
                EmbeddingStore::fingerprint("Kuni remembers the old text"));

    int requests = 0;
    ON_CALL(*openAI, embedding).WillByDefault(testing::Invoke([&](IOpenAIChat::Params, AString input) {
        ++requests;
        EXPECT_EQ(input, newBody);
        return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 0.0, 1.0, 0.0 });
    }));

    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = openAI });
    const auto embeddings = util::await_synchronously(diary.embedMissing(AVector<AString> { "1792838400" }));
    EXPECT_EQ(embeddings.embedded, 1);
    EXPECT_EQ(embeddings.failed, 0);
    EXPECT_EQ(requests, 1);

    // the record is current now: the next run sends no request and counts the entry as embedded
    auto record = store.load("1792838400");
    ASSERT_TRUE(record.hasValue());
    EXPECT_EQ(record->inputFingerprint, EmbeddingStore::fingerprint(newBody));
    const auto second = util::await_synchronously(diary.embedMissing(AVector<AString> { "1792838400" }));
    EXPECT_EQ(second.embedded, 1);
    EXPECT_EQ(requests, 1);
}

// =====================================================================
// diary-embed: the scan (which notes lack a current record) and the bulk embedding
// =====================================================================

// The selection step of kuni diary-embed: exactly the notes without a current record are collected, and the scan
// makes no request of any kind.
TEST(DiaryStorageUnit, EmbedScanSelectsMissingStaleAndCurrentEntries) {
    resetTestDir(TEST_DIR);
    auto openAI = _new<OpenAIMock>();
    EXPECT_CALL(*openAI, embedding).Times(0);   // the scan never talks to the endpoint
    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = openAI });
    const auto now = std::time(nullptr);
    EmbeddingStore store(TEST_DIR / ".kuni" / "embeddings");

    // missing: no record at all
    AFileOutputStream(TEST_DIR / "missing.md") << AString("a note without any record\n");
    // current: a record of the current format over the note's exact text
    const auto currentBody = AString("a record over this exact text");
    AFileOutputStream(TEST_DIR / "current.md") << currentBody + "\n";
    store.store("current", std::valarray<double> { 1.0, 0.0, 0.0 },
                EmbeddingStore::fingerprint(Diary::embeddingInput(currentBody)));
    // stale: a record of the current format, but over the text the note had before the edit
    AFileOutputStream(TEST_DIR / "stale.md") << AString("the note says something else now\n");
    store.store("stale", std::valarray<double> { 0.0, 1.0, 0.0 },
                EmbeddingStore::fingerprint(Diary::embeddingInput(AString("the text the vector was computed over"))));
    // old format: current while the note is not newer than the record
    AFileOutputStream(TEST_DIR / "old-current.md") << AString("an old-format record over an unchanged note\n");
    writeLegacyRecord(TEST_DIR / ".kuni" / "embeddings", "old-current", std::valarray<double> { 1.0, 0.0, 0.0 });
    // old format: the note edited after its record was written
    AFileOutputStream(TEST_DIR / "old-stale.md") << AString("an old-format record of an edited note\n");
    writeLegacyRecord(TEST_DIR / ".kuni" / "embeddings", "old-stale", std::valarray<double> { 0.0, 1.0, 0.0 });
    setMtimeSeconds(TEST_DIR / ".kuni" / "embeddings" / "old-stale.bin", now - 120);

    const auto missing = diary.findEmbeddingsMissing(true, false);
    EXPECT_EQ(missing.scannedEntries, 5);
    EXPECT_EQ(missing.currentEntries, 2);
    auto ids = missing.entryIds;
    std::sort(ids.begin(), ids.end());
    ASSERT_EQ(ids.size(), 3);
    EXPECT_EQ(ids[0], "missing");
    EXPECT_EQ(ids[1], "old-stale");
    EXPECT_EQ(ids[2], "stale");
}

// The same selection over the digests, and the bulk embedding behind it: exactly the stale and missing digests
// are embedded, the records know their inputs, the re-scan is clean.
TEST(DiaryStorageUnit, EmbedScanSelectsDigestsAndBulkEmbedsThem) {
    resetTestDir(TEST_DIR);
    (TEST_DIR / "digests").makeDirs();
    AFileOutputStream(TEST_DIR / "digests" / "digest-L1-0001 Alpha summary.md") << AString("# Alpha\nalpha text\n");
    AFileOutputStream(TEST_DIR / "digests" / "digest-L1-0002 Beta summary.md") << AString("# Beta\nbeta text\n");
    AFileOutputStream(TEST_DIR / "digests" / "digest-L1-0003 Gamma summary.md")
        << AString("# Gamma\ngamma text, rewritten\n");
    EmbeddingStore store(TEST_DIR / ".kuni" / "embeddings");
    // a current record for Beta, a stale one for Gamma (over the text the note had before the rewrite)
    store.store("digest-L1-0002", std::valarray<double> { 0.0, 1.0, 0.0 },
                EmbeddingStore::fingerprint("Beta\nbeta text"));
    store.store("digest-L1-0003", std::valarray<double> { 1.0, 0.0, 0.0 },
                EmbeddingStore::fingerprint("Gamma\nthe old text"));

    auto openAI = _new<OpenAIMock>();
    AVector<AString> embeddedInputs;
    EXPECT_CALL(*openAI, embedding)
        .Times(2)   // exactly the digest without a record and the stale one
        .WillRepeatedly(testing::Invoke([&](IOpenAIChat::Params, AString input) {
            embeddedInputs << input;
            return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 1.0, 0.0, 0.0 });
        }));
    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = openAI });

    const auto missing = diary.findEmbeddingsMissing(false, true);
    EXPECT_EQ(missing.scannedDigests, 3);
    EXPECT_EQ(missing.currentDigests, 1);
    ASSERT_EQ(missing.digests.size(), 2);

    const auto result = util::await_synchronously(diary.embedMissingDigests(missing.digests));
    EXPECT_EQ(result.embedded, 2);
    EXPECT_EQ(result.failed, 0);
    ASSERT_EQ(embeddedInputs.size(), 2);
    EXPECT_EQ(embeddedInputs[0], "Alpha\nalpha text");
    EXPECT_EQ(embeddedInputs[1], "Gamma\ngamma text, rewritten");

    // the records know their inputs now: the re-scan finds everything current
    const auto again = diary.findEmbeddingsMissing(false, true);
    EXPECT_EQ(again.scannedDigests, 3);
    EXPECT_EQ(again.currentDigests, 3);
    EXPECT_TRUE(again.digests.empty());
}

// =====================================================================
// diary-migrate
// =====================================================================

namespace {

// U+FF5C FULLWIDTH VERTICAL LINE, the marker of the leaked DeepSeek DSML tool-call markup
constexpr AStringView UFF5C = "\xEF\xBD\x9C";

void writeLegacyEntry(const APath& dir, AString id, int score, AStringVector embedding, AString body) {
    AString json = R"({{"score": {}.0, "confidence": 0, "lastUsed": "never", "usageCount": 1, "embedding": [{}]}})"_format(
        score, embedding.join(", "));
    auto name = dir / "{}.md"_format(id);
    AFileOutputStream(name) << AString("---\n" + json + "\n---\n" + body + "\n");
}

AString readFile(const APath& path) {
    return AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(path)));
}

/**
 * @brief Collects the messages logged with the given tag while alive; removes the sink on destruction.
 */
struct LogCapture {
    AVector<AString> messages;
    _<ALogger::ISink> sink;

    explicit LogCapture(AStringView tag)
        : sink(_new<ALogger::CallbackSink>([&, tag](const ALogger::Entry& e) {
              if (e.prefix == tag) {
                  messages << AString(e.message);
              }
          })) {
        ALogger::global().addSink(sink);
    }
    ~LogCapture() { ALogger::global().removeSink(sink); }

    [[nodiscard]]
    bool anyMessageContaining(AStringView needle) const {
        for (const auto& message : messages) {
            if (message.contains(needle)) {
                return true;
            }
        }
        return false;
    }
};
}

TEST(DiaryMigrationUnit, DryRunDoesNotTouchFiles) {
    resetTestDir(MIGRATE_DIR);
    writeLegacyEntry(MIGRATE_DIR, "1774016562", 4, AStringVector { "1.0", "2.0" }, "Wrecking Ball quote\nbody");

    const auto result = Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, true);
    EXPECT_EQ(result.migrated, 1);
    // nothing changed on disk
    EXPECT_TRUE((MIGRATE_DIR / "1774016562.md").isRegularFileExists());
    EXPECT_FALSE((MIGRATE_DIR / ".kuni" / "embeddings" / "1774016562.bin").isRegularFileExists());
}

TEST(DiaryMigrationUnit, MigratesLegacyDiaryInPlace) {
    resetTestDir(MIGRATE_DIR);
    writeLegacyEntry(MIGRATE_DIR, "1774016562", 4, AStringVector { "1.0", "2.0", "3.0" }, "Всё пошло бы лучше\nдетали");
    writeLegacyEntry(MIGRATE_DIR, "1774017206", 0, AStringVector { "-1.5" }, "Wrecking Ball is a hamster");

    // a file that is not subject to migration stays as is
    AFileOutputStream(MIGRATE_DIR / "hand-written.md") << AString("a note by hand\n");
    AFileOutputStream(MIGRATE_DIR / "1792838400.md") << AString("---\nid: 1792838400\nscore: 1\nlastUsed: \"never\"\n"
                                                                "usageCount: 0\n---\nalready migrated\n");

    const auto result = Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, false);
    EXPECT_EQ(result.migrated, 2);
    EXPECT_TRUE((MIGRATE_DIR / ".obsidian" / "app.json").isRegularFileExists());

    // renamed from the first body line, old files gone
    EXPECT_FALSE((MIGRATE_DIR / "1774016562.md").isRegularFileExists());
    EXPECT_TRUE((MIGRATE_DIR / "2026-03-20 14-22-42 Всё пошло бы лучше.md").isRegularFileExists());
    EXPECT_TRUE((MIGRATE_DIR / "2026-03-20 14-33-26 Wrecking Ball is a hamster.md").isRegularFileExists());
    EXPECT_TRUE((MIGRATE_DIR / "hand-written.md").isRegularFileExists());

    auto migratedContent =
        AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(MIGRATE_DIR / "2026-03-20 14-22-42 Всё пошло бы лучше.md")));
    EXPECT_TRUE(migratedContent.startsWith("---\nid: 1774016562\nscore: 4\nlastUsed: \"never\"\nusageCount: 1\n---\n"));
    EXPECT_TRUE(migratedContent.contains("Всё пошло бы лучше"));
    EXPECT_FALSE(migratedContent.contains("embedding"));

    // embeddings moved into the store, keyed by the entry id
    EmbeddingStore store(MIGRATE_DIR / ".kuni" / "embeddings");
    auto record = store.load("1774016562");
    ASSERT_TRUE(record.hasValue());
    EXPECT_EQ(record->wholeText.size(), 3);
    EXPECT_DOUBLE_EQ(record->wholeText[2], 3.0);

    // re-running is a no-op
    EXPECT_EQ(Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, false).migrated, 0);
}

TEST(DiaryMigrationUnit, TitlesJsonOverridesFirstLine) {
    resetTestDir(MIGRATE_DIR);
    writeLegacyEntry(MIGRATE_DIR, "1774016562", 4, AStringVector { "1.0" }, "The first line is not a title\nbody");

    const auto result = Diary::diaryMigrate(MIGRATE_DIR,
                                            AString(R"({"1774016562": "Wrecking Ball quote"})"),
                                            false);
    EXPECT_EQ(result.migrated, 1);
    EXPECT_TRUE((MIGRATE_DIR / "2026-03-20 14-22-42 Wrecking Ball quote.md").isRegularFileExists());
}

TEST(DiaryMigrationUnit, CollisionFallsBackToInPlace) {
    resetTestDir(MIGRATE_DIR);
    writeLegacyEntry(MIGRATE_DIR, "1774016562", 4, AStringVector { "1.0" }, "Some title");
    // occupy the target name with a hand-written note
    AFileOutputStream(MIGRATE_DIR / "2026-03-20 14-22-42 Some title.md") << AString("occupied\n");

    EXPECT_EQ(Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, false).migrated, 1);
    // the legacy entry was converted in place instead of stealing the name
    auto content = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(MIGRATE_DIR / "1774016562.md")));
    EXPECT_TRUE(content.startsWith("---\nid: 1774016562\n"));
    EXPECT_TRUE((MIGRATE_DIR / "2026-03-20 14-22-42 Some title.md").isRegularFileExists());
}

TEST(DiaryMigrationUnit, CleansLeakedToolCallMarkupFromLegacyEntry) {
    resetTestDir(MIGRATE_DIR);
    writeLegacyEntry(MIGRATE_DIR, "1774016562", 4, AStringVector { "1.0", "2.0" },
                     "<｜DSML｜tool_calls>\nЗапись про хомяка и мороженое\n</｜DSML｜tool_calls>\nдетали прогулки");

    const auto result = Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, false);
    ASSERT_EQ(result.migrated, 1);
    ASSERT_EQ(result.cleanedEntryIds.size(), 1);
    EXPECT_EQ(result.cleanedEntryIds.first(), "1774016562");

    // the body is the cleaned text: the markup is gone and the text around it survives; the title comes from the
    // cleaned body
    auto content = readFile(MIGRATE_DIR / "2026-03-20 14-22-42 Запись про хомяка и мороженое.md");
    EXPECT_FALSE(content.contains(UFF5C));
    EXPECT_TRUE(content.endsWith("Запись про хомяка и мороженое\nдетали прогулки\n"));

    // the legacy embedding was computed over the dirty text: it is not carried over
    EmbeddingStore store(MIGRATE_DIR / ".kuni" / "embeddings");
    EXPECT_FALSE(store.load("1774016562").hasValue());

    // the entry is re-embedded lazily on the first query
    auto openAI = _new<OpenAIMock>();
    AString embeddedText;
    ON_CALL(*openAI, embedding).WillByDefault([&](auto, AString input) -> AFuture<std::valarray<double>> {
        embeddedText = input;
        return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 1.0, 0.0, 0.0 });
    });
    Diary diary(Diary::Init { .diaryDir = MIGRATE_DIR, .openAI = openAI });
    auto results = util::await_synchronously(diary.query(std::valarray<double> { 1.0, 0.0, 0.0 }, { .maxEntryCount = 5 }));
    ASSERT_EQ(results.size(), 1);
    EXPECT_EQ(results.first().entry->id, "1774016562");
    // the embedding was requested for the cleaned body, not for the dirty one
    EXPECT_FALSE(embeddedText.contains(UFF5C));
    EXPECT_TRUE(embeddedText.contains("хомяка"));
    // and the generated vector was persisted
    auto record = store.load("1774016562");
    ASSERT_TRUE(record.hasValue());
    EXPECT_EQ(record->wholeText.size(), 3);
}

TEST(DiaryMigrationUnit, CleanLegacyEntryKeepsItsEmbedding) {
    resetTestDir(MIGRATE_DIR);
    writeLegacyEntry(MIGRATE_DIR, "1774016562", 4, AStringVector { "1.0", "2.0", "3.0" }, "Чистая запись без разметки");

    const auto result = Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, false);
    ASSERT_EQ(result.migrated, 1);
    // a clean entry needs no re-embedding: it keeps its legacy embedding and is not among the cleaned ids
    EXPECT_TRUE(result.cleanedEntryIds.empty());

    auto content = readFile(MIGRATE_DIR / "2026-03-20 14-22-42 Чистая запись без разметки.md");
    EXPECT_TRUE(content.contains("Чистая запись без разметки"));
    EmbeddingStore store(MIGRATE_DIR / ".kuni" / "embeddings");
    auto record = store.load("1774016562");
    ASSERT_TRUE(record.hasValue());
    EXPECT_EQ(record->wholeText.size(), 3);
    EXPECT_DOUBLE_EQ(record->wholeText[2], 3.0);
}

TEST(DiaryMigrationUnit, DryRunReportsWouldBeCleanedAndWritesNothing) {
    resetTestDir(MIGRATE_DIR);
    writeLegacyEntry(MIGRATE_DIR, "1774016562", 4, AStringVector { "1.0", "2.0" },
                     "<｜DSML｜tool_calls>\nчерновик записи про дождь\n</｜DSML｜tool_calls>");
    writeLegacyEntry(MIGRATE_DIR, "1774017206", 0, AStringVector { "1.0" }, "Чистая запись про закат");

    LogCapture log("Diary");
    const auto result = Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, true);
    EXPECT_EQ(result.migrated, 2);
    // the cleaned ids ride along; re-embedding them is the command's decision, and a dry run never embeds anything
    ASSERT_EQ(result.cleanedEntryIds.size(), 1);
    EXPECT_EQ(result.cleanedEntryIds.first(), "1774016562");

    // both the per-entry line and the total are reported
    EXPECT_TRUE(log.anyMessageContaining("cleaned 2 leaked tool-call tokens from entry 1774016562"));
    EXPECT_TRUE(log.anyMessageContaining("would migrate 2 entries, cleaned 1 of leaked tool-call markup"));

    // nothing was written: the legacy files keep their names and contents, no sidecar store, no .obsidian
    EXPECT_TRUE((MIGRATE_DIR / "1774016562.md").isRegularFileExists());
    EXPECT_TRUE((MIGRATE_DIR / "1774017206.md").isRegularFileExists());
    EXPECT_TRUE(readFile(MIGRATE_DIR / "1774016562.md").contains(UFF5C));
    EXPECT_FALSE((MIGRATE_DIR / ".kuni").isDirectoryExists());
    EXPECT_FALSE((MIGRATE_DIR / ".obsidian").isDirectoryExists());
}

TEST(DiaryMigrationUnit, ReRunOnMigratedDirectoryChangesNothing) {
    resetTestDir(MIGRATE_DIR);
    writeLegacyEntry(MIGRATE_DIR, "1774016562", 4, AStringVector { "1.0", "2.0" },
                     "<｜DSML｜invoke name=\"ask_diary\">\nЗапись про хомяка\n</｜DSML｜invoke>");
    writeLegacyEntry(MIGRATE_DIR, "1774017206", 0, AStringVector { "1.0" }, "Чистая запись про закат");

    ASSERT_EQ(Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, false).migrated, 2);

    AMap<AString, AString> before;
    for (const auto& path : MIGRATE_DIR.listDir()) {
        if (path.isRegularFileExists()) {
            before[path.filename()] = readFile(path);
        }
    }
    ASSERT_EQ(before.size(), 2);   // the two migrated notes; the sidecar and .obsidian live in subfolders

    LogCapture log("Diary");
    EXPECT_EQ(Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, false).migrated, 0);
    EXPECT_FALSE(log.anyMessageContaining("leaked tool-call tokens"));

    // every file kept its content byte for byte
    for (const auto& [name, text] : before) {
        EXPECT_EQ(readFile(MIGRATE_DIR / name), text) << name.toStdString();
    }

    // and the sidecar state is untouched: the cleaned entry is still recordless, the clean one still carries its
    // legacy embedding
    EmbeddingStore store(MIGRATE_DIR / ".kuni" / "embeddings");
    EXPECT_FALSE(store.load("1774016562").hasValue());
    EXPECT_TRUE(store.load("1774017206").hasValue());
}

// A legacy id is usually unix seconds (up to 11 digits), but an all-digit stem is legacy all the same: before the
// fix, a 13-digit id (a millisecond timestamp or a Telegram message id) stayed in the legacy format forever.
TEST(DiaryMigrationUnit, MigratesThirteenDigitId) {
    resetTestDir(MIGRATE_DIR);
    writeLegacyEntry(MIGRATE_DIR, "1423892349823", 4, AStringVector { "1.0", "2.0", "3.0" },
                     "Запись с длинным идентификатором\nдетали");

    const auto result = Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, false);
    ASSERT_EQ(result.migrated, 1);

    // the new name starts with the id as is (it is no unix seconds): fileNameFor falls back to the sanitised id
    const auto newPath = MIGRATE_DIR / "1423892349823 Запись с длинным идентификатором.md";
    EXPECT_FALSE((MIGRATE_DIR / "1423892349823.md").isRegularFileExists());
    EXPECT_TRUE(newPath.isRegularFileExists());
    auto content = readFile(newPath);
    EXPECT_TRUE(content.startsWith("---\nid: 1423892349823\n"));
    EXPECT_TRUE(content.contains("детали"));
    EXPECT_FALSE(content.contains("embedding"));

    // the legacy embedding was moved into the sidecar store, keyed by the id
    EmbeddingStore store(MIGRATE_DIR / ".kuni" / "embeddings");
    auto record = store.load("1423892349823");
    ASSERT_TRUE(record.hasValue());
    EXPECT_EQ(record->wholeText.size(), 3);

    // re-running is a no-op: the new name carries a title, so its stem is not all digits
    EXPECT_EQ(Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, false).migrated, 0);
}

// The whole point of the re-embedding step: the cleaned entries must not wait for the first query to get their
// vectors (measured on a rehearsal: 1,352 entries took 365 seconds of one first query).
TEST(DiaryMigrationUnit, ReembedsCleanedEntriesImmediately) {
    resetTestDir(MIGRATE_DIR);
    writeLegacyEntry(MIGRATE_DIR, "1774016562", 4, AStringVector { "1.0", "2.0" },
                     "<｜DSML｜tool_calls>\nЗапись про хомяка и мороженое\n</｜DSML｜tool_calls>\nдетали прогулки");

    const auto result = Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, false);
    ASSERT_EQ(result.migrated, 1);
    ASSERT_EQ(result.cleanedEntryIds.size(), 1);
    EXPECT_EQ(result.cleanedEntryIds.first(), "1774016562");

    auto openAI = _new<OpenAIMock>();
    AVector<AString> embeddedInputs;
    ON_CALL(*openAI, embedding).WillByDefault([&](auto, AString input) -> AFuture<std::valarray<double>> {
        embeddedInputs << input;
        return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 1.0, 0.0, 0.0 });
    });
    const auto migratedNote = MIGRATE_DIR / "2026-03-20 14-22-42 Запись про хомяка и мороженое.md";
    const auto noteAfterMigration = readFile(migratedNote);

    Diary diary(Diary::Init { .diaryDir = MIGRATE_DIR, .openAI = openAI });
    const auto embeddings = util::await_synchronously(diary.embedMissing(result.cleanedEntryIds));
    EXPECT_EQ(embeddings.embedded, 1);
    EXPECT_EQ(embeddings.failed, 0);

    // the request was made for the CLEANED body, not for the dirty one
    ASSERT_EQ(embeddedInputs.size(), 1);
    EXPECT_FALSE(embeddedInputs.first().contains(UFF5C));
    EXPECT_TRUE(embeddedInputs.first().contains("хомяка"));

    // the generated vector is stored in the sidecar record
    EmbeddingStore store(MIGRATE_DIR / ".kuni" / "embeddings");
    auto record = store.load("1774016562");
    ASSERT_TRUE(record.hasValue());
    EXPECT_EQ(record->wholeText.size(), 3);

    // the re-embedding rewrote the note with the same body: byte for byte what the migration wrote
    EXPECT_EQ(readFile(migratedNote), noteAfterMigration);
    EXPECT_TRUE(noteAfterMigration.endsWith("Запись про хомяка и мороженое\nдетали прогулки\n"));

    // a following query makes no embedding call for that entry: the record is already in the store
    Diary fresh(Diary::Init { .diaryDir = MIGRATE_DIR, .openAI = openAI });
    EXPECT_CALL(*openAI, embedding).Times(0);
    auto results =
        util::await_synchronously(fresh.query(std::valarray<double> { 1.0, 0.0, 0.0 }, { .maxEntryCount = 5 }));
    ASSERT_EQ(results.size(), 1);
    EXPECT_EQ(results.first().entry->id, "1774016562");
}

// --no-embed (a machine without the embedding endpoint): the command skips the re-embedding step entirely, so the
// cleaned entry is left without a sidecar record and the first query embeds it lazily, as before.
TEST(DiaryMigrationUnit, NoEmbedLeavesCleanedEntriesForTheFirstQuery) {
    resetTestDir(MIGRATE_DIR);
    writeLegacyEntry(MIGRATE_DIR, "1774016562", 4, AStringVector { "1.0", "2.0" },
                     "<｜DSML｜tool_calls>\nЗапись про хомяка и мороженое\n</｜DSML｜tool_calls>\nдетали прогулки");

    // exactly what diaryMigrateCmd does under --no-embed: migrate, never call embedMissing
    const auto result = Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, false);
    ASSERT_EQ(result.cleanedEntryIds.size(), 1);

    auto content = readFile(MIGRATE_DIR / "2026-03-20 14-22-42 Запись про хомяка и мороженое.md");
    EXPECT_FALSE(content.contains(UFF5C));
    EXPECT_TRUE(content.endsWith("Запись про хомяка и мороженое\nдетали прогулки\n"));

    // no sidecar record: the first query will re-embed lazily
    EmbeddingStore store(MIGRATE_DIR / ".kuni" / "embeddings");
    EXPECT_FALSE(store.load("1774016562").hasValue());
}

// One broken embedding must neither fail the run nor cost the other entries their vectors: the summary counts the
// failure, the broken entry stays without a record and is retried by the first query, as the lazy path does. An
// entry that is empty after the cleaning is never sent to the endpoint (entryIsRelated embeds no empty body either).
TEST(DiaryMigrationUnit, EmbedFailureIsCountedNotFatal) {
    resetTestDir(MIGRATE_DIR);
    writeLegacyEntry(MIGRATE_DIR, "1774016562", 4, AStringVector { "1.0" },
                     "<｜DSML｜tool_calls>\nЗапись про хомяка и мороженое\n</｜DSML｜tool_calls>");
    writeLegacyEntry(MIGRATE_DIR, "1774017206", 0, AStringVector { "1.0" },
                     "<｜DSML｜invoke>\nЗапись про закат и город\n</｜DSML｜invoke>");
    // nothing but markup: after the cleaning there is no body to embed
    writeLegacyEntry(MIGRATE_DIR, "1774019999", 1, AStringVector { "1.0" },
                     "<｜DSML｜tool_calls>\n</｜DSML｜tool_calls>");

    const auto result = Diary::diaryMigrate(MIGRATE_DIR, std::nullopt, false);
    ASSERT_EQ(result.cleanedEntryIds.size(), 3);

    auto openAI = _new<OpenAIMock>();
    AVector<AString> embeddedInputs;
    ON_CALL(*openAI, embedding).WillByDefault([&](auto, AString input) -> AFuture<std::valarray<double>> {
        if (input.contains("хомяка")) {
            throw AException("embedding endpoint is down");
        }
        embeddedInputs << input;
        return AFuture<std::valarray<double>>::fromValue(std::valarray<double> { 1.0, 0.0, 0.0 });
    });
    Diary diary(Diary::Init { .diaryDir = MIGRATE_DIR, .openAI = openAI });

    // must not throw; the empty entry is not counted anywhere and makes no request
    const auto embeddings = util::await_synchronously(diary.embedMissing(result.cleanedEntryIds));
    EXPECT_EQ(embeddings.embedded, 1);
    EXPECT_EQ(embeddings.failed, 1);

    ASSERT_EQ(embeddedInputs.size(), 1);
    EXPECT_EQ(embeddedInputs.first(), "Запись про закат и город");

    // the good entry got its record, the broken and the empty ones did not
    EmbeddingStore store(MIGRATE_DIR / ".kuni" / "embeddings");
    EXPECT_TRUE(store.load("1774017206").hasValue());
    EXPECT_FALSE(store.load("1774016562").hasValue());
    EXPECT_FALSE(store.load("1774019999").hasValue());
}

// =====================================================================
// Lookup by note name
// =====================================================================

// Digests cite their sources as note names; Obsidian resolves [[links]] case-insensitively and with loose
// whitespace, so the reader must not be stricter than the vault is (exact match stays the hot path).
TEST(DiaryStorageUnit, EntryByNoteNameExactAndTolerant) {
    resetTestDir(TEST_DIR);
    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = _new<OpenAIMock>() });

    auto entry = entryForSave("1792838400", "Anna moved to Prague");
    entry.fileName = "2026-10-24 10-40-00 Anna moved to Prague";
    diary.save(entry);
    // a legacy note whose stem is the bare id (digests of the old format cite it as an id)
    AFileOutputStream(TEST_DIR / "1792838401.md") << AString("A legacy note readable without the migration");
    diary.reload();

    // exact
    const auto* exact = diary.entryByNoteName("2026-10-24 10-40-00 Anna moved to Prague");
    ASSERT_NE(exact, nullptr);
    EXPECT_EQ(exact->id, "1792838400");
    // another case
    EXPECT_EQ(diary.entryByNoteName("2026-10-24 10-40-00 ANNA MOVED TO PRAGUE")->id, "1792838400");
    // doubled inner spaces and surrounding whitespace
    EXPECT_EQ(diary.entryByNoteName("  2026-10-24  10-40-00  Anna   moved to Prague  ")->id, "1792838400");
    // the legacy note by its id-shaped stem
    EXPECT_EQ(diary.entryByNoteName("1792838401")->id, "1792838401");
    // nothing matches
    EXPECT_EQ(diary.entryByNoteName("2026-10-24 10-40-00 Anna moved to Moscow"), nullptr);
}

// The endpoint answers in doubles, the store keeps float32: a note freshly embedded scored over the unrounded
// doubles would move in the second decimal of the relatedness on the very next query, which reads the float32
// copy - enough for a card at a relatedness boundary to swap. The vector is rounded through float32 on receipt,
// so the first query and every later one score over the same numbers.
TEST(DiaryStorageUnit, FreshEmbeddingScoresInStoredPrecision) {
    resetTestDir(TEST_DIR);
    auto openAI = _new<OpenAIMock>();
    const AString noteBody { "Заметка про ветку и окно." };
    // the first component differs from its float32 rounding: 0.1f as a double is 0.100000001490116...
    const std::valarray<double> noteEmbedding { 0.1 + 1e-9, 0.1, 0.0 };
    const std::valarray<double> queryEmbedding { 0.1 + 1e-9, 0.9, 0.0 };
    ON_CALL(*openAI, embedding).WillByDefault([=](auto, AString input) -> AFuture<std::valarray<double>> {
        if (input == noteBody) {
            return AFuture<std::valarray<double>>::fromValue(noteEmbedding);
        }
        return AFuture<std::valarray<double>>::fromValue(queryEmbedding);
    });
    Diary diary(Diary::Init { .diaryDir = TEST_DIR, .openAI = openAI });

    // a hand-written note without a sidecar record: the first query embeds it and scores over what came back
    AFileOutputStream(TEST_DIR / "заметка.md") << AString(noteBody + "\n");

    const auto first = util::await_synchronously(diary.query(queryEmbedding, { .maxEntryCount = 5 }));
    ASSERT_EQ(first.size(), 1);
    const double fresh = first.first().relatedness;

    // the second query scores over the float32 copy (the sidecar record written on the fresh embed)
    const auto second = util::await_synchronously(diary.query(queryEmbedding, { .maxEntryCount = 5 }));
    ASSERT_EQ(second.size(), 1);
    EXPECT_EQ(second.first().relatedness, fresh);

    // the in-memory vector is the sidecar's, component by component - and the rounding really happened
    EmbeddingStore store(TEST_DIR / ".kuni" / "embeddings");
    const auto stored = store.load("заметка");
    ASSERT_TRUE(stored.hasValue());
    const auto inMemory = first.first().entry->metadata.embedding;
    ASSERT_EQ(inMemory.size(), stored->wholeText.size());
    for (std::size_t i = 0; i < inMemory.size(); ++i) {
        EXPECT_EQ(inMemory[i], stored->wholeText[i]) << "component " << i;
    }
    EXPECT_NE(inMemory[0], noteEmbedding[0]);
}
