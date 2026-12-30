#pragma once

#include "AUI/Common/AMap.h"
#include "AUI/Common/AObject.h"
#include "AUI/Common/AOptional.h"
#include "AUI/Common/ASet.h"
#include "AUI/IO/APath.h"
#include "AUI/Thread/AAsyncHolder.h"
#include "AUI/Thread/AEventLoop.h"
#include "AUI/Thread/AThread.h"
#include "AUI/Util/kAUI.h"
#include "Digests.h"
#include "EmbeddingStore.h"
#include "IOpenAIChat.h"
#include "MemoryUpdates.h"
#include "Pages.h"
#include "util/cosine_similarity.h"
#include "util/fold_case.h"
#include "util/frontmatter.h"
#include "util/memory_update.h"

#include <chrono>
#include <atomic>
#include <filesystem>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <valarray>
#include <vector>

/**
 * @brief Represents a diary that stores entries as Markdown notes, openable as an Obsidian vault.
 *
 * The diary is backed by a directory on disk. Each entry is a separate `.md` file named
 * `YYYY-MM-DD HH-MM-SS <title>.md` (the timestamp is the entry id in UTC). The file starts with a
 * block-YAML frontmatter holding Kuni's own keys (`id`, `score`, `lastUsed`, `usageCount`); any other properties
 * found in the frontmatter are preserved verbatim on save, so the user's `tags` and `aliases` survive.
 * The embedding vectors are not stored in the notes: they live in the rebuildable {@link EmbeddingStore} sidecar
 * (`<diaryDir>/.kuni/embeddings`).
 *
 * Legacy files (`<unix-seconds>.md` with a one-line JSON header, embedding included) are still readable; they are
 * converted to the new format in place on their next save. `kuni diary-migrate` converts the whole directory at once.
 *
 * The class provides synchronous read/write operations as well as asynchronous query capabilities that compute
 * similarity between a query vector and the entries' embeddings.
 */
class Diary {
public:
    ~Diary() = default;
    /**
     * @brief Simple representation of a diary entry.
     *
     * The struct holds the file name (without the `.md` extension) and raw markdown text of an entry. It is used by
     * the synchronous read/write API and by {@link parse}.
     */
    struct Entry {
        /**
         * @brief File name of the entry without the `.md` extension.
         */
        AString id;

        /**
         * @brief Raw markdown content of the entry, frontmatter included.
         */
        AString text;
    };

    /**
     * @brief Extended representation of a diary entry.
     *
     * In addition to the raw text, this struct contains parsed metadata and a free-form body. It is used by the
     * asynchronous query API and for persisting entries.
     */
    struct EntryEx {
        /**
         * @brief Identity of the entry: the `id` property from the header when present, the file name stem otherwise
         * (legacy files, hand-written notes).
         */
        AString id;

        /**
         * @brief File name of the entry without the `.md` extension. Empty for a freshly constructed entry; a name is
         * generated when the entry is saved.
         */
        AString fileName;

        /**
         * @brief Metadata associated with the entry.
         */
        struct Metadata {
            /**
             * @brief Similarity score used for ranking queries.
             */
            float score = 0.f;

            /**
             * @brief Confidence factor, ∈ {-1..1}: -1 lie, 0 theory/default, 1 ground truth (immutable by sleep).
             * @details
             * Read from legacy JSON headers only; no longer written to files.
             */
            float confidence = 0.f;

            /**
             * @brief Human-readable timestamp of the last access, "never" when never used.
             */
            AString lastUsed = "never";

            /**
             * @brief Number of times the entry has been accessed.
             */
            int usageCount = 0;

            /**
             * @brief Embedding vector of the whole entry text, used for similarity calculations.
             * @details
             * Loaded lazily: it is empty after a fresh load and is taken from the {@link EmbeddingStore} sidecar (or
             * generated on demand) when the entry takes part in a query.
             */
            std::valarray<double> embedding;

            /**
             * @brief Embeddings of body chunks, from the sidecar record only. Read-only for now: nothing computes
             * chunks yet, and query/ranking ignore them.
             */
            AVector<std::valarray<double>> chunkEmbeddings;
        } metadata;

        /**
         * @brief Raw frontmatter lines Kuni does not interpret (the user's `tags`, `aliases`, etc). Written back
         * unchanged on save.
         */
        AStringVector extraFrontmatter;

        /**
         * @brief Numeric keys of the pages this entry belongs to: Kuni declares them with the `Users:` line of the
         * dump piece (an entry that lists a page's key is attached to it), and the application validates them
         * against the ids that occur in the dumped context. The diary stores, matches and prints the numbers;
         * what they denote is not the diary's business. Empty for old entries; their text links can associate
         * them with pages without a numeric key, and they remain discoverable by general diary search.
         */
        AVector<std::int64_t> users;

        /**
         * @brief Body of the entry without the metadata block.
         */
        AString freeformBody;

        /**
         * @brief File name (without the `.md` extension) this entry is stored under; {@link id} when no file name is
         * known yet.
         */
        [[nodiscard]]
        AString fileStemOrId() const { return fileName.empty() ? id : fileName; }

        /**
         * @brief Increment the usage counter and update the last used time.
         */
        void incrementUsageCount() {
            metadata.usageCount++;
            metadata.lastUsed = "{}"_format(std::chrono::system_clock::now());
        }
    };

    struct EntryExAndRelatedness {
        /**
         * @brief Iterator pointing to the entry in the cached diary.
         */
        std::list<EntryEx>::iterator entry;

        /**
         * @brief Normalized similarity score around 0 = unrelated and 1 = copypasta.
         */
        double relatedness{};

        bool operator==(const EntryExAndRelatedness&) const = default;
        bool operator!=(const EntryExAndRelatedness&) const = default;
    };

    struct Init {
       /**
        * @param diaryDir Path to the directory that stores the markdown files. The directory is created if it does
        *                 not already exist.
        */
        APath diaryDir;

        _<IOpenAIChat> openAI;

        /**
         * @brief How many lazy embedding requests may be in flight at once, capped at {@link
         *        MAX_LAZY_EMBEDDINGS_IN_FLIGHT}.
         * @details
         * The default is the cap itself. `kuni diary-embed` narrows it: on a host where a large generative model
         * lives next to the embedding model, four in flight make the server swap the models for every request,
         * and one at a time is faster.
         */
        std::size_t maxEmbeddingsInFlight = MAX_LAZY_EMBEDDINGS_IN_FLIGHT;
    };

    /**
     * @brief Construct a new Diary object.
     *
     */
    Diary(Init init);

    Diary(const Diary&) = default;
    Diary(Diary&&) noexcept = default;

    /**
     * @brief Persist a simple entry to disk.
     *
     * The entry is written verbatim to the file `<entry.id>.md`.
     */
    void save(const Entry& entry);

    /**
     * @brief Persist an extended entry with metadata.
     *
     * Writes the new format (block-YAML frontmatter + body), keeping the entry's current file name. A freshly
     * constructed entry (no file name yet) is named `YYYY-MM-DD HH-MM-SS <title>.md` derived from the id and the
     * first line of the body. The embedding (when computed) goes to the {@link EmbeddingStore} sidecar, not to the
     * file. A legacy file converted this way keeps its file name; use `kuni diary-migrate` to rename.
     */
    void save(const EntryEx& entry);

    /**
     * @brief Remove an entry from the in-memory cache.
     *
     * The entry is first written back to disk and then erased from the cached list.
     */
    void unload(std::list<EntryEx>::const_iterator it);

    struct QueryOpts {
        aui::float_within_0_1 confidenceFactor = 0.01f;
        size_t maxEntryCount = 10;
        std::function<bool(const EntryEx&)> filter = [](const EntryEx&) { return true; };
    };

    /**
     * @brief Asynchronously query the diary for entries related to a vector of embeddings.
     *
     * The method computes the cosine similarity between the query vector and each entry's embedding, normalizes it to
     * the range [0,1], and returns a sorted vector of {@link EntryExAndRelatedness} objects. Entries without an
     * embedding yet (hand-written notes, wiped sidecar) are embedded on demand before scoring; an entry whose
     * embedding cannot be generated right now is scored as unrelated and retried on the next query, never failing
     * the query itself.
     *
     * @note Prefer the {@link query(const AString&, QueryOpts)} overload when a query text is
     *       available; it combines embedding similarity with lexical keyword matching, which
     *       greatly reduces false positives (e.g., unrelated entries about a different topic
     *       that happen to have a close embedding). This overload is intended for callers that
     *       only have an embedding on hand (e.g., context-based lookups, plagiarism checks).
     */
    AFuture<AVector<EntryExAndRelatedness>> query(const std::valarray<double>& query, QueryOpts opts);

    /**
     * @brief Asynchronously query the diary for entries related to a query text.
     * @details
     * This is the preferred search entry point. In addition to the embedding-based cosine
     * similarity (see {@link query(const std::valarray<double>&, QueryOpts)}), this overload
     * boosts entries that lexically share keywords/tokens (e.g., proper nouns like "Kiriko")
     * with the query text. This mitigates the common RAG failure mode where an unrelated entry
     * has a deceptively close embedding but doesn't actually mention the thing being asked
     * about.
     *
     * The query text is embedded once via {@link openAI}'s embedding endpoint and delegates the
     * semantic part of scoring to the embedding-based overload.
     */
    AFuture<AVector<EntryExAndRelatedness>> query(const AString& query, QueryOpts opts);

    /**
     * @brief Asynchronously query the diary for entries related to a query text whose embedding is already at hand.
     * @details
     * A caller that needs the query embedding anyway (e.g. diary_search, which feeds the same vector to the digest
     * section) passes it here instead of going through {@link query(const AString&, QueryOpts)} and paying for a
     * second identical embedding request. The keyword boost, the over-fetch and the cut are exactly the ones of the
     * text-only overload.
     */
    AFuture<AVector<EntryExAndRelatedness>> query(const AString& query, const std::valarray<double>& queryEmbedding,
                                                  QueryOpts opts);

    /**
     * @brief Compute the relatedness of a single entry to a context vector.
     *
     * If the entry does not yet have an embedding, it is taken from the {@link EmbeddingStore} sidecar or generated
     * via {@link OpenAIChat::embedding} and persisted. Returns 0.0 when the embedding cannot be obtained.
     */
    AFuture<double> entryIsRelated(const std::valarray<double>& context, EntryEx& entry, QueryOpts opts);

    /**
     * @brief Parse raw markdown entries into extended entries.
     *
     * The tolerant reader accepts the new block-YAML frontmatter, the legacy one-line JSON header (embedding
     * included) and files with no frontmatter at all. Kuni's own keys are found wherever they appear; anything else
     * in the frontmatter is kept verbatim in {@link EntryEx::extraFrontmatter}. The header's `id` becomes the entry
     * identity when present; otherwise the identity is the file stem.
     */
    static std::list<EntryEx> parse(AVector<Entry> diary);

    /**
     * @brief Extracts the title of the entry from its body: the first non-empty line with the leading markdown
     *        decoration stripped.
     */
    static AString titleFromBody(AStringView body);

    /**
     * @brief The exact text an entry's whole-text embedding is computed over: the visible text ({@link
     *        util::visibleText}, the `[[…]]` markup stripped) with tabs widened to two spaces.
     * @details
     * The one definition shared by the lazy embedding path ({@link entryIsRelated}), {@link embedMissing} and the
     * save path: the sidecar record's fingerprint (see {@link EmbeddingStore}) is taken over this string, so a
     * hand edit of the note that changes what a reader sees invalidates the stored vector, and adding `[[links]]`
     * does not.
     */
    static AString embeddingInput(AStringView freeformBody);

    /**
     * @brief Makes the given string safe to use as a part of a file name.
     */
    static AString sanitizeFileName(AStringView name);

    /**
     * @brief Builds the entry file name (without the `.md` extension).
     * @details
     * `YYYY-MM-DD HH-MM-SS <title>`, where the timestamp is the id in UTC when the id is unix seconds (the id itself
     * otherwise) and the title is extracted from the body. The timestamp part keeps names unique.
     */
    static AString fileNameFor(AStringView id, AStringView body);

    /**
     * @brief Serializes the entry to its on-disk representation: block-YAML frontmatter, then the body.
     */
    static AString serializeEntry(const EntryEx& entry);

    /**
     * @brief Human-readable name of the entry, with the extension.
     */
    static AString displayName(const EntryEx& entry);

    /**
     * @brief Makes the directory openable as an Obsidian vault without visual noise: creates
     *        `.obsidian/app.json` hiding the frontmatter properties block in notes (never overwrites).
     */
    static void ensureObsidianFriendly(const APath& diaryDir);

    /**
     * @brief Pages ("cards"): Kuni's working notes stored in the `<diaryDir>/pages` subfolder of the vault.
     *        Unlike entries, pages are replaced on write and never embedded.
     */
    [[nodiscard]] Pages& pages() noexcept { return mPages; }
    [[nodiscard]] const AVector<memory_update::Update>& updatesForSubject(std::int64_t pageId) const;
    [[nodiscard]] const memory_updates::Index& memoryUpdates() const { return *mMemoryUpdates; }
    [[nodiscard]] AString digestTextForModel(const Digests::Digest& digest) const;
    [[nodiscard]] AString digestTitleForModel(const Digests::Digest& digest) const;
    /** Search the original projected text. Attach the page clarification only after choosing the passage. */
    [[nodiscard]] AString entryTextForSearch(const EntryEx& entry) const;
    [[nodiscard]] AString entryClarification(const EntryEx& entry) const;
    [[nodiscard]] AString entryTextForModel(const EntryEx& entry) const;

    /**
     * @brief The directory of the vault (`Diary::Init::diaryDir`).
     */
    [[nodiscard]] const APath& directory() const noexcept { return mInit.diaryDir; }

    /**
     * @brief The digest pyramid: cached digests over groups of entries, `<diaryDir>/digests`.
     */
    [[nodiscard]] Digests& digests() noexcept { return mDigests; }

    /**
     * @brief The same accessor for a const diary: Digests::classifySources reads the listings of a const one.
     */
    [[nodiscard]] const Digests& digests() const noexcept { return mDigests; }

    /**
     * @brief The result of {@link embedAndRelatedness}: the relatedness and the embedding it was computed over.
     * @details
     * The embedding rides along so the digest cache can keep it in memory; it is empty when no embedding could be
     * obtained right now, in which case the relatedness is 0 and the artifact is retried on the next call.
     */
    struct EmbeddingAndRelatedness {
        /**
         * @brief Normalized similarity on the same scale {@link query} uses: 0 = unrelated, 1 = copypasta.
         */
        double relatedness = 0.0;

        /**
         * @brief The vector the relatedness was computed over; empty when none could be obtained right now.
         */
        std::valarray<double> embedding;
    };

    /**
     * @brief Relatedness of a cached artifact to the context vector, embedding it on first use.
     * @details
     * Used by the digest cache: the digests keep their vectors in the same {@link EmbeddingStore} sidecar as the
     * entries, under the digest's own id (entry ids are digits, so there is no clash). When there is no usable
     * stored vector (the builder did not write a sidecar; it was made by another embedding model; or it was
     * computed over an older text of the note — the record's fingerprint, see {@link EmbeddingStore}, no longer
     * matches), the text is embedded now and stored: one embedding request per artifact over the lifetime of one
     * version of its text. The relatedness is on the same scale as {@link query} uses, `(cosine + 1) / 2`. When
     * the embedding cannot be generated right now, the relatedness is 0 (with an empty embedding) and it is
     * retried on the next call, never failing the caller.
     *
     * @param notePath the note file the artifact was parsed from; drives the validity rule of the old-format
     *                 records (which say nothing about their input) — a fingerprintless record of a note newer
     *                 than the record itself is treated as absent. May be empty when the note file is unknown.
     */
    AFuture<EmbeddingAndRelatedness> embedAndRelatedness(AString id, AString text,
                                                         const std::valarray<double>& context,
                                                         APath notePath = {});

    /**
     * @brief The result of {@link diaryMigrate}.
     */
    struct MigrationResult {
        /**
         * @brief Number of entries converted (in a dry run: that would be converted).
         */
        int migrated = 0;

        /**
         * @brief Ids of the entries whose body was cleaned of leaked tool-call markup. Their legacy embeddings were
         *        dropped along with the markup (the vectors were computed over the dirty text), so those entries are
         *        left without a sidecar record: {@link embedMissing} fills the gap right away, the first query would
         *        do it lazily.
         */
        AVector<AString> cleanedEntryIds;

        /**
         * @brief Sidecar records of the old format (no input fingerprint) that were stamped with the fingerprint of
         *        their note's current text, keeping the stored vector — the adoption of the pre-fingerprint records
         *        without a single embedding request. Records whose note changed after the record was written are
         *        not adopted (a hand edit may not be covered by the stored vector); they stay fingerprintless and
         *        are re-embedded by the first query that touches them. A dry run stamps nothing.
         */
        int stampedRecords = 0;
    };

    /**
     * @brief Converts a legacy diary directory (`<unix-seconds>.md` files with one-line JSON headers) in place.
     * @details
     * Each legacy entry gets the block-YAML header, its embedding moved into the sidecar store (stamped with the
     * fingerprint of the migrated text), and a new name built from the title in `titlesJson` (a flat
     * `{"<id>": "<title>"}` object), else from the first line of its body. Every file whose stem consists only of
     * digits counts as legacy: new-format names start with a `YYYY-MM-DD HH-MM-SS` timestamp or a title, and
     * `fileNameFor` falls back to the sanitised id for ids that are no unix seconds (13-digit ids included). Leaked
     * tool-call markup is removed from the body first; when something was removed, the legacy embedding is
     * discarded (it was computed over the dirty text). After the conversion (never in a dry run) the records of
     * the old format — written by an older binary, before the fingerprints existed — are adopted without any model
     * call: the fingerprint of each note's current text is stamped into its record ({@link
     * stampRecordsMissingFingerprint}); a record whose note changed after the record was written is left alone for
     * the next query to re-embed. Idempotent and safe to re-run.
     *
     * @param titlesJson optional flat object mapping entry ids to titles.
     * @param dryRun print what would happen without touching the files.
     * @return the number of migrated entries, the ids of the cleaned ones, and the number of stamped records.
     */
    static MigrationResult diaryMigrate(const APath& diaryDir, const AOptional<AString>& titlesJson, bool dryRun);

    /**
     * @brief The outcome of {@link embedMissing}.
     */
    struct EmbedMissingResult {
        /**
         * @brief Entries that have a sidecar embedding when the call ends: embedded now, or already had one.
         */
        std::size_t embedded = 0;

        /**
         * @brief Entries that still have no embedding: the request failed (such an entry is retried by the first
         *        query, as the lazy path does) or was not found. An entry whose body is empty is counted in neither:
         *        it is never sent to the embedding endpoint at all.
         */
        std::size_t failed = 0;
    };

    /**
     * @brief Generates and stores the embeddings of the named entries, so a migration leaves the diary query-ready.
     * @details
     * The migration of a cleaned entry drops its legacy embedding (it was computed over the dirty text); without
     * this step the first query after the migration embeds such entries one by one (measured on a rehearsal: 1,352
     * entries, 365 seconds). The text is embedded the same way the lazy path ({@link entryIsRelated}) does it, over
     * the same endpoint and through the same {@link EmbeddingGate}, so at most
     * {@link MAX_LAZY_EMBEDDINGS_IN_FLIGHT} requests are in flight. A failure leaves the entry without an embedding
     * and never fails the whole run. An entry that already carries a sidecar record that is current for its text
     * (the fingerprint matches; an old fingerprintless record passes while the note has not changed since the
     * record was written), or whose body is empty, is not sent to the endpoint.
     */
    AFuture<EmbedMissingResult> embedMissing(AVector<AString> ids);

    /**
     * @brief What {@link findEmbeddingsMissing} found: the notes of the requested kinds that have no current
     *       sidecar record ({@link EmbeddingStore::isCurrent}) and are to be embedded, next to the scan counts.
     * @details
     * `currentEntries` counts the notes that need no embedding request: a current record, or an empty body (such
     * an entry is scored without an embedding and never sent to the endpoint). Digests always have an input (the
     * title at least), so `currentDigests` counts only the current records. `scanned` is the sum on both sides:
     * `scannedEntries == currentEntries + entryIds.size()` and the same for digests.
     */
    struct MissingEmbeddings {
        int scannedEntries = 0;
        int currentEntries = 0;

        /**
         * @brief Ids of the entries without a current record, in listing order.
         */
        AVector<AString> entryIds;

        int scannedDigests = 0;
        int currentDigests = 0;

        /**
         * @brief The digests without a current record, in listing order.
         */
        AVector<Digests::Digest> digests;

        int scannedPages = 0;
        int currentPages = 0;
    };

    /**
     * @brief Scans the cached diary and the digest pyramid for the notes whose sidecar record is missing, stale
     *       (the note's text changed since the vector was computed) or unreadable — everything {@link
     *       EmbeddingStore::isCurrent} treats as a miss.
     * @details
     * The selection step of `kuni diary-embed`: the command embeds what this returns through {@link
     * embedMissing} and {@link embedMissingDigests}. Makes no request of any kind: the embedding endpoint is
     * never touched, the store is only read.
     *
     * @param scanEntries count and collect the entries of the vault root.
     * @param scanDigests count and collect the digests of the pyramid.
     * @param scanPages count the page vectors, whose gaps are filled by warmPageVectors().
     * @return the counts and the notes to embed. The listing the scan runs over is the cached one: the first call
     *       parses the vault, {@link embedMissing} then reuses it instead of reading the folder a second time.
     */
    [[nodiscard]]
    MissingEmbeddings findEmbeddingsMissing(bool scanEntries, bool scanDigests, bool scanPages = false);

    /**
     * @brief Generates and stores the embeddings of the named digests, so a rebuild of the store leaves the
     *       pyramid query-ready, the way {@link embedMissing} does it for the entries.
     * @details
     * The input of each digest is {@link Digests::embeddingInput} of its parsed note — the exact string the
     * search embeds it by — and the record is stored with the fingerprint of that input. A digest that gained a
     * current record since the scan is not sent (a request would be wasted); a failure leaves the digest without
     * an embedding and never fails the whole run — a second run picks it up. At most {@link
     * MAX_LAZY_EMBEDDINGS_IN_FLIGHT} requests are in flight, through the same gate as every other lazy
     * embedding.
     */
    AFuture<EmbedMissingResult> embedMissingDigests(AVector<Digests::Digest> digests);

    /**
     * @brief The exact text a page's whole-text embedding is computed over: the title and the visible note text.
     * @details
     * The one definition shared by the page-vector reader ({@link pageVector}) and the warm-up ({@link
     * warmPageVectors}): the sidecar record's fingerprint (see {@link EmbeddingStore}) is taken over this
     * string, so an edit of the visible text in Obsidian invalidates the stored vector without a model call.
     */
    [[nodiscard]]
    static AString pageEmbeddingInput(const Pages::Page& page) {
        return page.title + "\n" + embeddingInput(page.note);
    }

    /**
     * @brief The sidecar key of a page vector: the `page/` prefix over the page's file stem.
     * @details
     * The same trick the injection's pageCooldownKey uses: a file stem - and so an entry id or a digest id -
     * can never carry the prefix, so the three keyspaces of one sidecar folder cannot collide.
     */
    [[nodiscard]]
    static AString pageVectorKey(AStringView fileStem) { return "page/{}"_format(fileStem); }

    /**
     * @brief The page's stored vector when the sidecar holds a record that is current for the page's current
     *       text ({@link pageEmbeddingInput}) and has the expected dimension (0 accepts any nonempty vector).
     * @details
     * The read-only half of the lazy page-vector path - the page analogue of the record check in {@link
     * entryIsRelated}. Never talks to the embedding endpoint and writes nothing. Nullopt means "not warm":
     * the caller may schedule {@link warmPageVectors} and carry on without the vector.
     */
    [[nodiscard]]
    AOptional<std::valarray<double>> pageVector(const Pages::Page& page, std::size_t dimension) const;

    /**
     * @brief Warm-up of the page vectors: the pages whose sidecar records are missing, stale or of another
     *       dimension are embedded and stored, one page at a time.
     * @details
     * The lazy path of the short-alias confirmation of the injection (misc.diary_injection_short_aliases): a
     * turn must never wait for the whole page set, so the gaps are filled here, off the turn's critical path,
     * the way {@link embedMissing} fills the entries' gaps - over the same endpoint, through the same {@link
     * EmbeddingGate} (at most one request of this warm-up in flight), the record stored with the fingerprint
     * of {@link pageEmbeddingInput}. The `dimension` is the vector size the confirmation ranks with (the
     * caller passes its query vector's size): a record of another dimension - the embedding model was
     * switched - counts as missing and is replaced. At startup and from the CLI, dimension 0 fills missing or
     * stale vectors before the first query determines the dimension. A request that fails is retried by the
     * next warm-up. Concurrent warm-ups on this diary share the same guard.
     */
    AFuture<EmbedMissingResult> warmPageVectors(std::size_t dimension = 0);

    /**
     * @brief Stamps the fingerprint of each note's current embedding input into its fingerprintless sidecar record,
     *       keeping the stored vector: the adoption of the old-format records without a single embedding request.
     * @details
     * Covers the entries of the vault root and the digests — everything that goes through the lazy embedding path;
     * pages are never embedded. A record whose note changed after the record itself was written is NOT adopted: a
     * hand edit made before the stamp may not be covered by the stored vector, so the record stays fingerprintless
     * and the first query that touches it re-embeds the note ({@link EmbeddingStore::isCurrent}).
     *
     * @return how many records were stamped.
     */
    static int stampRecordsMissingFingerprint(const APath& diaryDir, EmbeddingStore& store);

    /**
     * @brief Retrieve the cached list of extended entries.
     *
     * The list is lazily initialized on first access.
     */
    [[nodiscard]]
    const std::list<EntryEx>& list() const {
        return *mCachedDiary;
    }

    /**
     * @brief Normalizes a note name for tolerant by-name lookup: ends trimmed, runs of whitespace collapsed to
     *        one space, case-folded (ASCII and Cyrillic, see {@link util::foldCase}).
     * @details
     * That is how Obsidian resolves `[[wikilinks]]`: `My Note`, `my note` and `My  Note` are the same note. The
     * digest sources are written and checked against the vault by the same rule (`digest_links_check.py`), so the
     * reader must not be stricter than the writer.
     */
    [[nodiscard]]
    static AString foldedNoteName(AStringView noteName) {
        AString result;
        result.reserve(noteName.size());
        bool pendingSpace = false;
        for (char c : util::foldCase(noteName)) {
            if (util::isSpaceAscii(c)) {
                pendingSpace = true;
                continue;
            }
            if (pendingSpace && !result.empty()) {
                result += ' ';
            }
            pendingSpace = false;
            result += c;
        }
        return result;
    }

    /**
     * @brief The targets of a note's `[[wikilinks]]`, case-folded ({@link util::foldCase}) and deduplicated:
     *        `[[Title]]`, `[[Title|as written]]` and `[[Title#heading]]` give one target.
     * @details
     * The same links the page tools resolve ({@link page_tools::outgoingLinks}); entries, digests and pages all
     * keep them in the note text, so counting who links where needs nothing but the note itself.
     */
    [[nodiscard]]
    static ASet<AString> foldedLinkTargets(AStringView note) {
        ASet<AString> result;
        const auto bytes = AStringView(note).bytes();
        for (auto pos = bytes.find("[["); pos != std::string_view::npos;) {
            const auto end = bytes.find("]]", pos + 2);
            if (end == std::string_view::npos) {
                break;
            }
            auto target = AString(bytes.substr(pos + 2, end - pos - 2));
            if (auto bar = target.find('|'); bar != AString::NPOS) {
                // Obsidian display syntax: [[page|shown text]]
                target = AString(AStringView(target).substr(0, bar).trim());
            }
            if (auto anchor = target.find('#'); anchor != AString::NPOS) {
                // Obsidian anchor syntax: [[page#heading]]
                target = AString(AStringView(target).substr(0, anchor).trim());
            }
            target = target.trim();
            pos = bytes.find("[[", end + 2);
            if (!target.empty()) {
                result.emplace(util::foldCase(target));
            }
        }
        return result;
    }

    /**
     * @brief Per folded link target ({@link foldedLinkTargets}), how many distinct notes of the vault link with
     *        this target. One index over every kind of note: entries, digests and pages.
     * @details
     * Serves the search-engine ranking of the tools: the more notes link to a note, the higher it stands in the
     * results (#diary_grep, and the page ordering of #diary_search / #diary_find_pages through {@link
     * page_tools::inboundLinkCounts}). The counts are keyed by the folded target, not by the note a target
     * resolves to, so the index outlives renames: resolving a target onto a note (a title claim beats an alias
     * claim, the way {@link page_tools::findPage} resolves) happens at query time against the listings as they
     * are then. The sources are the entries of the cached listing, the digests' pre-parsed links ({@link
     * Digests::Digest::links}) and the pages' notes. A digest is also linked by each of its sources (a link of a
     * digest that names an entry or another digest counts in both directions), so a digest stands above the
     * facts it summarises; a page's own note does not count for the page itself. Built lazily over the cached
     * listings like {@link NameIndex} and reset wherever that one is: the counts answer for the listings they
     * were built over.
     */
    [[nodiscard]]
    const AMap<AString, int>& noteLinkCounts() const {
        return *mNoteLinkCounts;
    }

    /**
     * @brief Finds a cached entry by its note name (the file name without `.md`).
     * @details
     * Digests cite their sources as note names (see {@link Digests}); the digest tools resolve a name over the
     * already parsed cache, without a second scan of the folder. An entry with no file name yet is matched by
     * its id. Exact match first; when none, the lookup repeats case- and whitespace-tolerantly
     * ({@link foldedNoteName}), the way Obsidian would resolve the link. Both passes answer from the name index
     * ({@link NameIndex}) instead of scanning the listing per link.
     * @return pointer into the cached listing, valid while this Diary is alive; null when no entry carries
     *         this name.
     */
    [[nodiscard]]
    const EntryEx* entryByNoteName(AStringView noteName) const {
        const auto& index = *mNameIndex;
        if (auto it = index.byExactName.find(AString(noteName)); it != index.byExactName.end()) {
            return it->second;
        }
        if (auto it = index.byFoldedName.find(foldedNoteName(noteName)); it != index.byFoldedName.end()) {
            return it->second;
        }
        return nullptr;
    }

    /**
     * @brief Invalidate the cached diary so that it will be reloaded on next access.
     */
    void reload() {
        ALOG_TRACE("Diary") << "reload";
        mCachedDiary.reset();
        // the indexes hold pointers into, and answer for, the old listing
        mNameIndex.reset();
        mSubjectUpdates.reset();
        mMemoryUpdates.reset();
        mPageClarifications.reset();
        mNoteLinkCounts.reset();
    }

    /**
     * @brief Drops the all-notes link index: the next ranking rebuilds it over the listings as they are now.
     * @details
     * Called where the links of the vault change without the entries listing changing: a page write hooks it
     * through Pages::Init::onSaved (the pages' notes are part of the index), and the nightly pyramid step calls
     * it after the digest notes it wrote (their links are part of it too). Entries writes go through
     * reload()/unload(), which reset the same index along with the listings they invalidate.
     */
    void invalidateLinkIndex() { mNoteLinkCounts.reset(); }
    void invalidateDigestViews() {
        mMemoryUpdates.reset();
        invalidateLinkIndex();
    }

    /**
     * @brief At most this many embedding requests the lazy embedding path keeps in flight at once.
     * @details
     * The first query on a fresh instance (no sidecar embeddings yet) fires one embedding request per entry or
     * digest; unbounded, that is hundreds or thousands of concurrent requests, which overload the embedding endpoint
     * (measured on a pilot instance: 360 concurrent requests, 103 s, several of them failed). A small bound keeps the
     * endpoint alive; the requests are I/O-bound, so the wait stays shallow.
     */
    static constexpr std::size_t MAX_LAZY_EMBEDDINGS_IN_FLIGHT = 4;

    [[nodiscard]] _<IOpenAIChat> openAI() const noexcept { return mInit.openAI; }

private:
    /**
     * @brief Coroutine-friendly gate bounding how many embedding requests are in flight at once.
     * @details
     * A caller that finds all slots held is suspended (its resolver waits in a queue) instead of blocking a thread.
     * A released slot is passed straight to the first waiter. Supplying happens outside the mutex: a slot dropped on
     * a cancelled waiter releases right back into the gate, and a resolver handed a slot reports the cancellation by
     * silently ignoring the supply.
     */
    class EmbeddingGate {
    public:
        /**
         * @brief How many requests may be in flight at once; {@link MAX_LAZY_EMBEDDINGS_IN_FLIGHT} unless the
         *       caller narrows it ({@link Init::maxEmbeddingsInFlight}).
         */
        explicit EmbeddingGate(std::size_t maxInFlight) : mMaxInFlight(maxInFlight) {}

        /**
         * @brief A held slot; released when it goes out of scope, on every path (exceptions and abandoned
         *       coroutines included, since the slot lives in the caller's coroutine frame).
         */
        class Slot {
        public:
            Slot(Slot&& rhs) noexcept : mGate(std::exchange(rhs.mGate, nullptr)) {}
            Slot& operator=(Slot&& rhs) noexcept {
                if (this != &rhs) {
                    release();
                    mGate = std::exchange(rhs.mGate, nullptr);
                }
                return *this;
            }
            ~Slot() { release(); }
            Slot(const Slot&) = delete;
            Slot& operator=(const Slot&) = delete;

        private:
            friend class EmbeddingGate;
            explicit Slot(EmbeddingGate& gate) : mGate(&gate) {}

            void release() {
                if (auto* gate = std::exchange(mGate, nullptr)) {
                    gate->releaseSlot();
                }
            }

            EmbeddingGate* mGate = nullptr;
        };

        /**
         * @brief Acquires a slot, suspending the caller until one is released when all are held.
         */
        AFuture<Slot> acquire() {
            {
                std::unique_lock lock(mMutex);
                if (mInFlight < mMaxInFlight) {
                    ++mInFlight;
                    return AFuture<Slot>::fromValue(Slot(*this));
                }
            }
            return AFuture<Slot>::create([this](AFuture<Slot>::Resolver resolver) {
                std::unique_lock lock(mMutex);
                if (mInFlight < mMaxInFlight) {
                    // a slot was released between the check above and now: take it instead of queueing, otherwise it
                    // would sit idle until the next release
                    ++mInFlight;
                    lock.unlock();
                    resolver.supplyValue(Slot(*this));
                    return;
                }
                mWaiters << std::move(resolver);
            });
        }

    private:
        /**
         * @brief Gives the slot back: to the first waiter, or to the counter when nobody waits.
         */
        void releaseSlot() {
            std::optional<AFuture<Slot>::Resolver> toWake;
            {
                std::unique_lock lock(mMutex);
                if (mWaiters.empty()) {
                    --mInFlight;
                    return;
                }
                toWake.emplace(std::move(mWaiters.front()));
                mWaiters.erase(mWaiters.begin());
                // the slot is handed straight to the waiter, so the counter stays as is
            }
            toWake->supplyValue(Slot(*this));
        }

        std::mutex mMutex;
        std::size_t mMaxInFlight;
        std::size_t mInFlight = 0;
        AVector<AFuture<Slot>::Resolver> mWaiters;
    };

    const Init mInit;

    /**
     * @brief Sidecar cache of embedding vectors, `<diaryDir>/.kuni/embeddings`.
     */
    EmbeddingStore mEmbeddingStore;

    /**
     * @brief Pages of the vault, `<diaryDir>/pages`.
     */
    Pages mPages;

    /**
     * @brief The digest pyramid, `<diaryDir>/digests`.
     */
    Digests mDigests;

    /**
     * @brief The gate of the lazy embedding path, shared by the entry and the digest paths of this diary.
     * @details
     * Lives behind a shared pointer: Diary handles may be copied, and the copies talk to
     * one and the same embedding endpoint, so they share one gate.
     */
    _<EmbeddingGate> mEmbeddingGate = _new<EmbeddingGate>(mInit.maxEmbeddingsInFlight);

    // Shared by copies of a Diary, like the embedding gate.
    _<std::atomic_bool> mPageWarmupRunning = _new<std::atomic_bool>(false);

    // The Diary is constructed on the application's event-loop thread, before proxy handlers start.
    _<AAbstractThread> mEventThread = AThread::current();

    /**
     * @brief Lazily cached list of parsed diary entries.
     */
    aui::lazy<std::list<EntryEx>> mCachedDiary = [this] { return parseAndRead(); };

    /**
     * @brief An index of the cached listing by note name: exact note names in {@link NameIndex::byExactName}, the
     *       folded forms ({@link foldedNoteName}) in {@link NameIndex::byFoldedName}.
     * @details
     * The digest tools resolve every [[wikilink]] of a note against the listing; a linear scan per link over tens
     * of thousands of entries (two scans when the exact match fails) made an overview over 50 digests pay seconds
     * (see DiaryNameIndexPerf). {@link entryByNoteName} answers from here; the first entry wins on a duplicated
     * name, the way the linear scan answered. The index lives exactly as long as {@link mCachedDiary}: it is
     * built lazily on the first use and reset wherever the cached listing is reset or mutated.
     */
    struct NameIndex {
        AMap<AString, const EntryEx*> byExactName;
        AMap<AString, const EntryEx*> byFoldedName;
    };

    /**
     * @brief The name index of the cached listing, built lazily on the first use (see {@link NameIndex}).
     */
    aui::lazy<NameIndex> mNameIndex = [this] { return buildNameIndex(*mCachedDiary); };

    using SubjectUpdates = AMap<std::int64_t, AVector<memory_update::Update>>;
    static SubjectUpdates buildSubjectUpdates(const std::list<EntryEx>& listing);
    aui::lazy<SubjectUpdates> mSubjectUpdates = [this] { return buildSubjectUpdates(*mCachedDiary); };
    aui::lazy<memory_updates::Index> mMemoryUpdates = [this] { return memory_updates::buildIndex(*this); };
    aui::lazy<AMap<AString, AString>> mPageClarifications = [this] {
        return memory_updates::buildPageClarifications(*this);
    };

    /**
     * @brief The per-target link counts of the vault (see {@link noteLinkCounts}), built lazily on the first use
     *       and reset wherever the listing or the name index is.
     */
    aui::lazy<AMap<AString, int>> mNoteLinkCounts = [this] { return buildNoteLinkCounts(*this, *mCachedDiary); };

    /**
     * @brief Builds a name index over the given listing (see {@link NameIndex}).
     */
    static NameIndex buildNameIndex(const std::list<EntryEx>& listing);

    /**
     * @brief Builds the per-target link counts of the vault over the given entry listing (see {@link
     *       noteLinkCounts}): the entries of the listing, the digests' pre-parsed links and the pages' notes in
     *       one pass.
     */
    static AMap<AString, int> buildNoteLinkCounts(Diary& diary, const std::list<EntryEx>& listing);

    /**
     * @brief Read all markdown files from the diary directory.
     *
     * The method scans the directory for files with the `.md` extension and returns a vector of {@link Entry} objects
     * containing the raw file content.
     */
    static AVector<Entry> read(const APath& path);

    [[nodiscard]]
    APath pathTo(AStringView fileStem) const { return mInit.diaryDir / "{}.md"_format(fileStem); }

    /**
     * @brief The page's sidecar record when it is current for the page's current text; nullopt otherwise.
     * @details
     * The one staleness rule for both readers of the page vectors ({@link pageVector} and {@link
     * warmPageVectors}): {@link EmbeddingStore::isCurrent} over the fingerprint of {@link pageEmbeddingInput};
     * a fingerprintless record (not written by this code) is trusted only while the page file has not changed
     * since the record was written, the way the entries' records are.
     */
    [[nodiscard]]
    AOptional<EmbeddingStore::Record> currentPageRecord(const Pages::Page& page) const;

    std::list<EntryEx> parseAndRead();
};

AJSON_FIELDS(Diary::EntryEx::Metadata, AJSON_FIELDS_ENTRY(score) (confidence, "confidence", AJsonFieldFlags::OPTIONAL) AJSON_FIELDS_ENTRY(lastUsed)
                                           AJSON_FIELDS_ENTRY(usageCount) (embedding, "embedding", AJsonFieldFlags::OPTIONAL))
