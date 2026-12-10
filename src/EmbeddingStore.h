#pragma once

#include "AUI/Common/AOptional.h"
#include "AUI/Common/AString.h"
#include "AUI/IO/APath.h"

#include <cstdint>
#include <valarray>

/**
 * @brief Rebuildable cache of embedding vectors stored alongside the diary in `<diaryDir>/.kuni/embeddings`.
 *
 * One binary record per entry id: `<id>.bin`. The records hold the vectors that used to live in the entry header,
 * so the Markdown notes stay readable in Obsidian (a 1024-number property in every note is neither readable nor
 * editable by a human). The store is a cache: an entry without a record (a note written by hand, a wiped folder)
 * simply has no embedding until one is generated on demand.
 */
class EmbeddingStore {
public:
    /**
     * @brief Contents of one record.
     * @details
     * Vector #0 is the embedding of the whole entry text. The further vectors are embeddings of body chunks; nothing
     * computes them yet, so a record written by Kuni has exactly one vector.
     */
    struct Record {
        std::valarray<double> wholeText;

        /**
         * @brief Embeddings of overlapping body chunks. Exposed on the entry read-only; ignored by query and ranking.
         */
        AVector<std::valarray<double>> chunkEmbeddings;

        [[nodiscard]]
        bool empty() const noexcept { return wholeText.size() == 0 && chunkEmbeddings.empty(); }
    };

    explicit EmbeddingStore(APath dir) : mDir(std::move(dir)) {}

    /**
     * @brief Reads the record of the entry. A missing, empty, truncated or corrupted record yields std::nullopt.
     */
    [[nodiscard]]
    AOptional<Record> load(AStringView id) const;

    /**
     * @brief Writes the record of the entry, atomically replacing any previous one.
     */
    void store(AStringView id, const Record& record) const;

    /**
     * @brief Convenience overload for an entry that has only the whole-text embedding.
     */
    void store(AStringView id, const std::valarray<double>& wholeText) const { store(id, Record { .wholeText = wholeText }); }

    [[nodiscard]]
    APath pathTo(AStringView id) const { return mDir / "{}.bin"_format(id); }

private:
    APath mDir;
};
