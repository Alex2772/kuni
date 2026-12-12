#pragma once

#include <AUI/Common/AString.h>
#include <AUI/Common/AVector.h>

#include <cstddef>
#include <cstdint>
#include <span>

/**
 * @brief Deterministic clustering of embeddings into groups of about six — the unit every level of the digest
 *       pyramid is built over.
 * @details
 * A port of the Python builder's clustering (eval/pyramid_cluster.py): spherical k-means over unit-length vectors
 * (k-means++ seeding on cosine distance, fixed seed, k = ceil(n / target)) with two repair steps — clusters smaller
 * than MIN_SIZE are merged into their nearest neighbour (by centroid cosine), clusters larger than MAX_SIZE are
 * split by running the same routine on their members. Deterministic: the same vectors and the same seed give the
 * same partition, so an interrupted build resumes over the same clusters.
 */
namespace pyramid_cluster {

/**
 * @brief Desired group size: 60'000 notes -> 10'000 -> ... dividing by six each level.
 */
constexpr int TARGET = 6;

/**
 * @brief The acceptable cluster size range MIN_SIZE..MAX_SIZE.
 */
constexpr std::size_t MIN_SIZE = 2;
constexpr std::size_t MAX_SIZE = 12;

/**
 * @brief Nested clustering attempts before an inseparable cluster is cut by index.
 */
constexpr int MAX_DEPTH = 2;

/**
 * @brief The default seed (the day the first pyramid was built); any fixed seed gives a fixed partition.
 */
constexpr std::uint64_t DEFAULT_SEED = 2026'12'10;

/**
 * @brief Row-major matrix of unit-length vectors: the embeddings to cluster.
 */
struct VectorMatrix {
    std::size_t dimension = 0;
    AVector<float> cells;

    [[nodiscard]] std::size_t rowCount() const noexcept { return dimension == 0 ? 0 : cells.size() / dimension; }

    [[nodiscard]] std::span<float> row(std::size_t i) noexcept {
        return { cells.data() + i * dimension, dimension };
    }

    [[nodiscard]] std::span<const float> row(std::size_t i) const noexcept {
        return { cells.data() + i * dimension, dimension };
    }
};

/**
 * @brief Partitions the rows of `vectors` into clusters of member row indices.
 * @details
 * Final ordering: clusters sorted by their smallest member index, members ascending. Every cluster has
 * MIN_SIZE..MAX_SIZE members when the geometry allows it and never more than MAX_SIZE: a cluster of near-identical
 * vectors (dozens of copies of a templated entry) cannot be separated by k-means — merging its singletons back
 * recreates it whole, and splitting it again recurses forever. Such a cluster is cut by index, after at most
 * MAX_DEPTH nested attempts and at the end of every call. Violations of MIN_SIZE remain when the geometry forces
 * them (few vectors, many clusters); the caller reports them via {@link sizeReport}.
 */
AVector<AVector<std::size_t>> clusterVectors(const VectorMatrix& vectors, std::uint64_t seed = DEFAULT_SEED,
                                             int target = TARGET);

/**
 * @brief Splits [0, count) into pieces of at most {@link MAX_SIZE} members, in index order, as equal as
 *       numpy's array_split makes them.
 * @details
 * Exposed for tests: this is the last resort for a cluster the geometry cannot separate.
 */
AVector<AVector<std::size_t>> cutByIndex(std::size_t count);

/**
 * @brief One line for the log: how many clusters fall outside MIN_SIZE..MAX_SIZE, the mean size and the size
 *       distribution ("outside 2..12: 0 clusters; mean 6.00; 2:1 6:5").
 */
AString sizeReport(const AVector<AVector<std::size_t>>& clusters);

}   // namespace pyramid_cluster
