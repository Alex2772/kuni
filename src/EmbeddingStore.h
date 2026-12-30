#pragma once

#include "AUI/Common/AOptional.h"
#include "AUI/Common/AString.h"
#include "AUI/IO/APath.h"

#include <cstdint>
#include <valarray>

/**
 * @brief Rebuildable cache of embedding vectors stored alongside the diary in `<diaryDir>/.kuni/embeddings`.
 *
 * One binary record per note id: `<id>.bin`. The records hold the vectors that used to live in the entry header,
 * so the Markdown notes stay readable in Obsidian (a 1024-number property in every note is neither readable nor
 * editable by a human). The store is a cache: a note without a valid record (a note written by hand, a wiped
 * folder) simply has no embedding until one is generated on demand.
 *
 * Every record written by this code carries a fingerprint of the exact text its vector was computed from (the
 * visible text of the note; see {@link fingerprint}), so the owner fixing notes by hand in Obsidian does not leave
 * the search ranking by the pre-edit text: on the next query a record whose fingerprint differs from the note's
 * current input is treated as absent, and the usual lazy path re-embeds the note. Records of the format version 1
 * (written before the fingerprint existed) carry no fingerprint; {@link isCurrent} is the one rule for how long
 * such a record may be trusted.
 */
class EmbeddingStore {
public:
    /**
     * @brief Contents of one record.
     * @details
     * Vector #0 is the embedding of the whole note text. The further vectors are embeddings of body chunks; nothing
     * computes them yet, so a record written by Kuni has exactly one vector.
     */
    struct Record {
        std::valarray<double> wholeText;

        /**
         * @brief Embeddings of overlapping body chunks. Exposed on the entry read-only; ignored by query and ranking.
         */
        AVector<std::valarray<double>> chunkEmbeddings;

        /**
         * @brief {@link fingerprint} of the exact embedding input the {@link wholeText} vector was computed over.
         * @details
         * 0 when the record does not say: a record of the format version 1, written before the fingerprint existed.
         * Such a record is adopted by `kuni diary-migrate` (the migration stamps the fingerprints without any model
         * call) and, until then, is valid only while its note stays unchanged ({@link isCurrent}).
         */
        std::uint64_t inputFingerprint = 0;

        /**
         * @brief Modification time of the record file this record was loaded from, seconds since the epoch; 0 when
         *       the record was not loaded from disk.
         * @details
         * Load metadata, never written back: {@link store} stamps a fresh file. Drives the validity rule of the
         * old-format records ({@link isCurrent}).
         */
        std::int64_t storedAt = 0;

        [[nodiscard]]
        bool empty() const noexcept { return wholeText.size() == 0 && chunkEmbeddings.empty(); }
    };

    explicit EmbeddingStore(APath dir) : mDir(std::move(dir)) {}

    /**
     * @brief 64-bit fingerprint of an embedding input: stable across runs, compilers and machines.
     * @details
     * FNV-1a 64 over the UTF-8 bytes: a published, byte-wise algorithm with no seeding and no platform-dependent
     * behaviour — `std::hash` is none of those (its seeding and avalanche differ between builds, and a changed
     * value would invalidate every stored record at once). It is not cryptographic and need not be: a collision
     * would only keep one stale vector a bit longer, never corrupt anything.
     */
    [[nodiscard]]
    static std::uint64_t fingerprint(AStringView input);

    /**
     * @brief Whether the stored record may still be used as the embedding of the note's current input. The one
     *       staleness rule for every reader of the store.
     * @details
     * A record that carries a fingerprint is valid while the fingerprint matches the current input. A record
     * without one (the old format, version 1) is valid only until its note changes: the note's modification time
     * must not be newer than the record's own time ({@link Record::storedAt}). A record written by the old binary
     * always precedes the note it was saved with (the store is written first), and both land within the same
     * second — that is why an equal time still counts as unchanged; a hand edit made later is always caught, a
     * hand edit squeezed into the very second of the record's writing is not detectable. `noteModifiedAt` of 0
     * (the note file is gone or unknown) leaves an old-format record adopted: there is nothing to compare against.
     */
    [[nodiscard]]
    static bool isCurrent(const Record& record, std::uint64_t fingerprintOfInput, std::int64_t noteModifiedAt);

    /**
     * @brief Reads the record of the note. A missing, empty, truncated or corrupted record yields std::nullopt.
     * @details
     * Records of both format versions are read; {@link Record::inputFingerprint} is 0 for the old one.
     */
    [[nodiscard]]
    AOptional<Record> load(AStringView id) const;

    /**
     * @brief Writes the record of the note, atomically replacing any previous one. The record is written in the
     *       current format version with its {@link Record::inputFingerprint}; a record without a fingerprint
     *       would follow the (strictly weaker) old-format rule of {@link isCurrent}, so callers that know their
     *       input should always pass it.
     */
    void store(AStringView id, const Record& record) const;

    /**
     * @brief Convenience overload for a note that has only the whole-text embedding.
     */
    void store(AStringView id, const std::valarray<double>& wholeText, std::uint64_t inputFingerprint) const {
        store(id, Record { .wholeText = wholeText, .inputFingerprint = inputFingerprint });
    }

    /**
     * @brief The vector in the precision it is stored in: every component rounded through float32, the way
     *       {@link store} writes and {@link load} reads it back.
     * @details
     * The embedding endpoint answers in doubles, the store keeps float32. A fresh embedding scored over the
     * unrounded doubles would move in the second decimal of the relatedness on the very next query, which reads
     * the float32 copy from the sidecar or from memory — enough for a card at a relatedness boundary to swap.
     * Round on receipt, before scoring and before storing; a vector loaded from the sidecar is unchanged by
     * construction, and rounding an already rounded vector changes nothing.
     */
    [[nodiscard]]
    static std::valarray<double> storedPrecision(std::valarray<double> embedding);

    [[nodiscard]]
    APath pathTo(AStringView id) const { return mDir / "{}.bin"_format(id); }

private:
    APath mDir;
};
