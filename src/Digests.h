#pragma once

#include <AUI/Common/AMap.h>
#include <AUI/Common/AOptional.h>
#include <AUI/Common/AString.h>
#include <AUI/Common/AStringVector.h>
#include <AUI/Common/AVector.h>
#include <AUI/IO/APath.h>
#include <AUI/Thread/AFuture.h>

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string_view>
#include <valarray>

class Diary;

/**
 * @brief The digest pyramid: cached digests over groups of neighbouring diary entries, stored in the `digests`
 * subfolder of the diary vault (so the folder stays openable as an Obsidian vault).
 * @details
 * A level-1 digest summarises about six raw entries; a level-N digest summarises about six level-(N-1) digests, so a
 * brief overview of the whole memory can be loaded without flooding the context. Digests are a cache over the raw
 * entries: they are built by the binary itself (`kuni pyramid-build`, see PyramidBuild.h) and are rebuildable from
 * scratch. Sleep adds digests and rebuilds branches affected by verified diary updates.
 *
 * The digest file is a plain Markdown note:
 *
 * ```
 * # <title>
 * <digest text, may carry [[entity links]]>
 *
 * ## Sources
 * - [[2026-04-16 12-59-21 Anna moved to Prague]]
 * - [[digest-L1-0003 Week of December 1st]]
 * ```
 *
 * A source is cited as a `[[wikilink]]` naming a note: a diary entry of the vault root (level 1) or another digest
 * (higher levels); the note name is the source file's name without the `.md` extension. Every `[[wikilink]]` of the
 * note body (the `## Sources` section included when it exists) is a candidate; what each names is decided by
 * {@link classifySources} against the listings: a link to an entry or a digest is a source, a dangling link that has
 * the shape of a note name is a missing source, anything else is an entity link of the text. The `## Sources`
 * heading is a convention the
 * builder writes for the human reader; the reader does not depend on it. `[[name|alias]]` and
 * `[[name#heading]]` cite the same `name`. The digest's own id is the file stem up to the first space, e.g.
 * `digest-L1-0003`, and the level rides in the id (`digest-L3-0007` -> 3). A hand-written note whose name carries no
 * level: 1 when it has no source digests among its links, otherwise one more than the lowest level among them
 * (their names carry the level, no lookup needed). The optional `memory_updates` frontmatter records the update
 * ids incorporated in this digest revision.
 *
 * The title is the visible text: link markup is stripped from it (`# [[Куни|Куня]] week` -> `Куня week`), the way
 * the Python builder titles its digests. Source names resolve the way Obsidian resolves `[[links]]` — exact match
 * first, then case- and whitespace-tolerantly (see `Diary::entryByNoteName`). The digest is embedded without the
 * link markup: the vector describes what a reader sees.
 *
 * The digest's embedding lives in the same {@link EmbeddingStore} sidecar as the entry embeddings, under the
 * digest's id (entry ids are digits, so there is no clash). The builder writes the sidecars; a digest without one
 * (built by something else, or the record lost) is embedded lazily on first use, the same way entries are.
 */
class Digests {
public:
    struct Init {
        /**
         * @brief Directory of the diary vault; the digests live in its `digests` subfolder.
         */
        APath diaryDir;
    };

    struct Digest {
        /**
         * @brief Identity of the digest: the file stem up to the first space, e.g. `digest-L1-0003`.
         */
        AString id;

        /**
         * @brief Level of the digest in the pyramid: 1 = summarises raw entries, N = summarises level-(N-1) digests.
         * @details
         * Taken from the id (`digest-L3-0007` -> 3); a hand-written note whose name carries no level derives it
         * from its sources (see the class docs).
         */
        int level = 0;

        /**
         * @brief Title of the digest: the heading of the note, falling back to the rest of the file stem. Without
         *       the `[[…]]` markup: the visible text.
         */
        AString title;

        /**
         * @brief Targets of every `[[wikilink]]` of the note body (the `## Sources` section included when it
         *       exists), in order, without duplicates.
         * @details
         * Named `links`, not `sources`, deliberately: most of them are usually entity links of the text, and a
         * field called `sources` that also holds them reads as a source count that lies (a digest over 2 entries
         * with 5 entity links would claim 7). What each target names — an entry, a digest, a missing note or just
         * an entity of the text — is decided against the listings by {@link classifySources}.
         */
        AStringVector links;

        /**
         * @brief The digest text, verbatim: everything between the `# <title>` heading and the `## Sources`
         *       section. `[[entity links]]` stay in place.
         */
        AString text;

        /**
         * @brief File stem the digest is stored under, e.g. `digest-L1-0003 Week of December 1st`.
         */
        AString fileName;
        /** Stable ids of the diary updates incorporated when this revision was built. */
        AStringVector appliedUpdates;
    };

    /**
     * @brief The pyramid level encoded in a digest id (`digest-L3-0007` -> 3), 0 when the id carries none.
     */
    [[nodiscard]]
    static int levelFromId(AStringView id) {
        constexpr std::string_view PREFIX = "digest-L";
        if (!id.starts_with(PREFIX)) {
            return 0;
        }
        const auto dash = id.find('-', PREFIX.size());
        if (dash == std::string_view::npos) {
            return 0;
        }
        const auto digits = id.substr(PREFIX.size(), dash - PREFIX.size());
        if (digits.empty()) {
            return 0;
        }
        for (char c : digits) {
            if (c < '0' || c > '9') {
                return 0;
            }
        }
        return static_cast<int>(AString(digits).toLong().valueOr(0));
    }

    /**
     * @brief True when the name has the shape of a digest note name (`digest-L<digits>-…`, level included), so a
     *       dangling link to it is a missing digest source, not an entity link.
     */
    [[nodiscard]]
    static bool shapedLikeDigest(AStringView name) {
        // the id of a digest is its name up to the first space (`digest-L2-0010 December`)
        const auto space = name.find(' ');
        return levelFromId(space == AStringView::NPOS ? name : name.substr(0, space)) > 0;
    }

    /**
     * @brief True when the whole string is ASCII digits (a legacy entry id).
     */
    [[nodiscard]]
    static bool isAllDigits(AStringView name) {
        const auto bytes = name.bytes();
        return !bytes.empty() && bytes.find_first_not_of("0123456789") == std::string_view::npos;
    }

    /**
     * @brief The exact text a digest's whole-text embedding is computed over: the visible title, a newline, the
     *       visible text ({@link util::visibleText}, the `[[…]]` markup stripped).
     * @details
     * The one definition shared by the search ({@link related}), the pyramid builder (which stamps the sidecar
     * record with its fingerprint) and the digest part of the migration's stamping step: the fingerprint of this
     * string is what makes a stored digest vector invalidatable by a hand edit of the note, and adding `[[links]]`
     * does not invalidate it. The title and the text are trimmed first — the parsed note always carries them
     * trimmed, and the builder's in-memory copies may not.
     */
    [[nodiscard]]
    static AString embeddingInput(AStringView title, AStringView text);

    /**
     * @brief True when the line is a heading naming the Sources section (`## Sources`) — the convention the
     *       builder writes the sources of a digest under.
     */
    [[nodiscard]]
    static bool isSourcesHeading(AStringView line);

    /**
     * @brief True when the name has the shape of an entry note name (`YYYY-MM-DD HH-MM-SS <title>`, or a digits-only
     *       legacy id), so a dangling link to it is a missing entry source, not an entity link.
     */
    [[nodiscard]]
    static bool shapedLikeEntry(AStringView name) {
        const auto bytes = name.bytes();
        // a legacy id: digits only
        if (isAllDigits(name)) {
            return true;
        }
        // the timestamp prefix entries are named by: `2026-04-16 12-59-21 Anna moved`
        if (bytes.size() < 19 || (bytes.size() > 19 && bytes[19] != ' ')) {
            return false;
        }
        for (std::size_t i = 0; i < 19; ++i) {
            const bool separator = i == 4 || i == 7 || i == 13 || i == 16;   // '-'
            const bool space = i == 10;                                      // between the date and the time
            if (separator ? bytes[i] != '-' : space ? bytes[i] != ' ' : !(bytes[i] >= '0' && bytes[i] <= '9')) {
                return false;
            }
        }
        return true;
    }

    /**
     * @brief One source of a digest, classified by {@link classifySources}.
     */
    struct Source {
        enum class Kind {
            /**
             * @brief The link names a diary entry of the vault root.
             */
            ENTRY,

            /**
             * @brief The link names another digest of the pyramid.
             */
            DIGEST,

            /**
             * @brief A dangling link in the shape of a note name: the note it pointed at no longer exists.
             */
            MISSING,
        };

        /**
         * @brief The `[[wikilink]]` target as written in the note.
         */
        AString link;

        Kind kind = Kind::MISSING;

        /**
         * @brief Id of the entry ({@link Diary::EntryEx::id}) or the digest ({@link Digest::id}) the link resolves
         *       to; empty for a missing source.
         */
        AString id;

        /**
         * @brief The note name the source is cited by in the vault: the entry's file stem
         *       ({@link Diary::EntryEx::fileStemOrId}) or the digest's file name ({@link Digest::fileName}); the
         *       link itself for a missing source.
         */
        AString noteName;

        /**
         * @brief Level of the digest source ({@link Digest::level}); 0 for an entry or a missing source.
         */
        int level = 0;

        /**
         * @brief The title line of the entry body or the digest's {@link Digest::title}; empty for a missing
         *       source.
         */
        AString title;
    };

    /**
     * @brief The classified sources of the digest: what each `[[wikilink]]` of its {@link Digest::links} names,
     *       decided against the diary and the digest listing (see the class docs).
     * @details
     * One classification path for every reader: #diary_read renders from it, #diary_search's covered-check and the
     * `sources=` count of the digest cards come from it, #diary_grep's ranking and #diary_read's citing line answer
     * from it. The entity links of the text name pages, not notes: they are not sources and are not returned.
     *
     * A digest of the digests listing is answered from the per-listing source map ({@link classifiedSources}),
     * resolved once per listing; a digest outside the listing is classified against `digests` on the spot.
     */
    [[nodiscard]]
    static AVector<Source> classifySources(const Diary& diary, const AVector<Digest>& digests, const Digest& digest);

    struct DigestAndRelatedness {
        Digest digest;

        /**
         * @brief Normalized similarity on the same scale Diary uses: 0 = unrelated, 1 = copypasta.
         */
        double relatedness = 0;
    };

    explicit Digests(Init init) : mDiaryDir(std::move(init.diaryDir)) {}

    /**
     * @brief Directory the digest files are stored in.
     */
    [[nodiscard]] APath directory() const { return mDiaryDir / "digests"; }

    /**
     * @brief All digests, sorted by level then id, served from the in-memory cache.
     * @details
     * The folder is re-read only when it may have changed: the cache is keyed on the folder's modification time
     * (which notices notes added, removed or renamed by the pyramid builder right away) with a small TTL
     * ({@link CACHE_TTL}) so that an in-place edit of a note (by hand in Obsidian) is picked up eventually without
     * making every call pay a full re-read. The cache is thread-safe (tools come from several threads: the proxy
     * does that).
     */
    [[nodiscard]] AVector<Digest> list() const;

    /**
     * @brief Finds a digest by its exact id (case-insensitive); the full file stem is accepted as well.
     */
    [[nodiscard]] AOptional<Digest> find(AStringView id) const;

    /**
     * @brief Same lookup over an already read listing (see {@link list}), so callers listing the folder once can
     *       resolve many ids without re-reading it.
     */
    [[nodiscard]] static AOptional<Digest> findIn(const AVector<Digest>& digests, AStringView id);

    /**
     * @brief The digests whose stored embedding is closest to the query vector, at most `maxCount`, best first.
     * @details
     * Relatedness is on the same scale as Diary uses, `(cosine + 1) / 2`. Embeddings are kept in memory: a digest
     * whose cached vector matches the query dimension is scored without touching the sidecar store or the embedding
     * endpoint; the rest go through the lazy embedding path (see {@link Diary::embedAndRelatedness}) and their
     * freshly obtained vectors land in the cache. A digest that cannot be embedded right now is scored 0 and ranks
     * last.
     */
    AFuture<AVector<DigestAndRelatedness>> related(Diary& diary, const std::valarray<double>& queryVector,
                                                   std::size_t maxCount) const;

#ifdef AUI_TESTS_MODULE
    /**
     * @brief How many times the digests folder was actually read from disk, as far as the cache remembers.
     * @details
     * Test-only introspection: lets a test tell a served-from-cache call from a folder re-read.
     */
    [[nodiscard]] std::size_t listingReadsForTests() const {
        std::unique_lock lock(mCache->mutex);
        return mCache->listingReads;
    }
#endif

private:
    /**
     * @brief The classified sources of one digest of the cache's listing, together with the links they were
     *       classified over.
     * @details
     * The links are the identity check of a cache hit: a caller may pass a digest with the same id but different
     * links (a hand-built one, a listing read before a refresh) — such a digest is classified on the spot instead
     * of being answered from the map.
     */
    struct ClassifiedSources {
        AStringVector links;
        AVector<Source> sources;
    };

    APath mDiaryDir;

    /**
     * @brief How long the cached listing is served before the folder is re-read even when its modification time is
     *       unchanged.
     * @details
     * The folder's mtime notices notes added, removed or renamed right away; an in-place edit of a note (by hand in
     * Obsidian) touches the file only, so without a TTL such an edit would go unnoticed forever.
     */
    static constexpr auto CACHE_TTL = std::chrono::seconds { 60 };

    /**
     * @brief A digest embedding held in memory together with the fingerprint of the input it was computed over.
     */
    struct CachedEmbedding {
        std::valarray<double> vector;

        /**
         * @brief {@link EmbeddingStore::fingerprint} of the embedding input ({@link embeddingInput}) the vector
         *       was computed over.
         */
        std::uint64_t fingerprint = 0;
    };

    /**
     * @brief The mutable state of the cache, guarded by its own mutex which is never held across a co_await.
     * @details
     * Lives behind a shared pointer: Diary handles may be copied, and the copies serve one
     * and the same folder, so they share one cache instead of racing each other with their own mutexes.
     */
    struct Cache {
        /**
         * @brief The parsed listing of the digests folder.
         */
        AVector<Digest> listing;

        /**
         * @brief The classified sources of {@link listing}'s digests, by digest id: a map from a digest's id to
         *       the ids and names of the notes it cites.
         * @details
         * Alex2772 (13 Dec 2026): resolved once per listing, kept with the listing and dropped with it. Measured
         * on a real-size copy (6,482 digests x ~15 source links): classified per call, the two paths that walk
         * every digest — the build of Diary::noteLinkCounts and the «часть дайджеста» line of #diary_read — went
         * quadratic in the number of digests (minutes per tool call); the map answers each digest with the
         * sources it was resolved over when the listing was built.
         */
        AMap<AString, ClassifiedSources> sources;

        /**
         * @brief Whether {@link sources} was built over the current {@link listing}.
         */
        bool sourcesBuilt = false;

        /**
         * @brief Whether {@link listing} was loaded from disk at least once; an empty vector is a valid listing (no
         *       digests yet), so the flag is what tells the states apart.
         */
        bool listingLoaded = false;

        /**
         * @brief Modification time of the digests folder as of {@link listing}: the cache key.
         */
        std::int64_t listingMtimeKey = 0;

        /**
         * @brief When {@link listing} was loaded; drives {@link CACHE_TTL}.
         */
        std::chrono::steady_clock::time_point listingLoadedAt;

        /**
         * @brief Embeddings of the digests obtained from the sidecar store or lazily, by id.
         * @details
         * Survives listing refreshes: it is keyed by the digest id, which a refresh does not touch. A vector is
         * used only when its dimension matches the query vector and its fingerprint matches the digest's current
         * embedding input (see {@link EmbeddingStore}): a hand-edited digest re-read after the TTL is re-embedded,
         * not scored by its old vector.
         */
        AMap<AString, CachedEmbedding> embeddings;

        std::mutex mutex;

#ifdef AUI_TESTS_MODULE
        std::size_t listingReads = 0;
#endif
    };

    _<Cache> mCache = _new<Cache>();

    /**
     * @brief Serves the cached listing, re-reading the folder when it may have changed. {@link Cache::mutex} held.
     */
    void refreshListingLocked() const;

    /**
     * @brief The classified sources of `digest`: answered from the per-listing source map ({@link
     *       Cache::sources}) when the digest is the listing's own — same id, same links — classified against
     *       `digests` on the spot when it is not (a hand-built digest, a test fixture).
     * @details
     * {@link Cache::mutex} held across the answer: the map is built once per listing on the first call that needs
     * it ({@link buildSourcesLocked}) and dropped with the listing. The map is resolved against the diary of the
     * first caller; copies of Diary share the cache (see {@link Cache}), and they serve one and the same folder.
     */
    [[nodiscard]] AVector<Source> classifiedSources(const Diary& diary, const AVector<Digest>& digests,
                                                    const Digest& digest) const;

    /**
     * @brief Resolves the sources of every digest of the cached listing once. {@link Cache::mutex} held.
     */
    void buildSourcesLocked(const Diary& diary) const;

    /**
     * @brief Reads and parses every note of the digests folder, sorted by level then id.
     */
    [[nodiscard]] AVector<Digest> readListing() const;

    /**
     * @brief The cached embedding of the digest, when it has the requested dimension and was computed over the
     *       same input (the fingerprints match).
     */
    [[nodiscard]] AOptional<std::valarray<double>> cachedEmbedding(AStringView id, std::size_t dimension,
                                                                   std::uint64_t inputFingerprint) const;

    /**
     * @brief Puts a freshly obtained embedding into the cache.
     */
    void cacheEmbedding(AStringView id, std::valarray<double> embedding, std::uint64_t inputFingerprint) const;

    /**
     * @brief Relatedness of one digest to the query vector, through the cache when possible.
     * @details
     * A cached vector of matching dimension and fingerprint is scored right away; otherwise the lazy embedding
     * path runs and the vector it produced is remembered for the next call. A sidecar record computed over an
     * older text of the note (its fingerprint differs) is treated as absent, so the note is embedded again — the
     * record the note has now is stored with the fingerprint of its current text. `id` and `embeddingText` are
     * taken by value so that the coroutine owns them across its suspensions.
     */
    AFuture<double> relatednessOf(Diary& diary, AString id, AString embeddingText,
                                  const std::valarray<double>& queryVector, APath notePath) const;

    /**
     * @brief Parses a digest file read from the vault. Tolerant: a frontmatter added by hand in Obsidian is
     *       skipped, the body only is interpreted; a missing `## Sources` section means no sources.
     * @return nullopt (with a warning log) when the note is not a digest: an empty id.
     */
    [[nodiscard]] static AOptional<Digest> parseFile(AString fileStem, AStringView text);
};
