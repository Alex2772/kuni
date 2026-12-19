//
// Tests for the pyramid clustering: the deterministic partition, the cut of an inseparable cluster, the size
// bounds. The build loop over these clusters is covered in PyramidBuildUnitTest.
//

#include <PyramidCluster.h>

#include <gtest/gtest.h>

#include <cmath>
#include <numeric>

namespace {

/**
 * @brief Unit-length rows out of plain vectors, the way the builder feeds the stored embeddings in.
 */
pyramid_cluster::VectorMatrix normalizedRows(const AVector<AVector<double>>& rows) {
    pyramid_cluster::VectorMatrix matrix { .dimension = rows.empty() ? 0 : rows.first().size() };
    for (const auto& row : rows) {
        double squared = 0.0;
        for (const auto v : row) {
            squared += v * v;
        }
        const auto norm = std::sqrt(squared);
        for (const auto v : row) {
            matrix.cells << static_cast<float>(v / norm);
        }
    }
    return matrix;
}

std::size_t totalMembers(const AVector<AVector<std::size_t>>& clusters) {
    return std::accumulate(clusters.begin(), clusters.end(), std::size_t { 0 },
                           [](std::size_t sum, const AVector<std::size_t>& c) { return sum + c.size(); });
}

}   // namespace

// Two tight groups of six far apart: the expected partition, members in index order, clusters by first member.
TEST(PyramidClusterTest, TwoTightGroupsSplit) {
    AVector<AVector<double>> rows;
    for (int i = 0; i < 6; ++i) {
        rows << AVector<double> { 1.0, 0.01 * (i + 1) };   // a tight group around [1, 0]
    }
    for (int i = 0; i < 6; ++i) {
        rows << AVector<double> { 0.01 * (i + 1), 1.0 };   // another around [0, 1], orthogonal to the first
    }

    const auto clusters = pyramid_cluster::clusterVectors(normalizedRows(rows));

    ASSERT_EQ(clusters.size(), 2);
    ASSERT_EQ(clusters[0].size(), 6);
    ASSERT_EQ(clusters[1].size(), 6);
    for (std::size_t i = 0; i < 6; ++i) {
        EXPECT_EQ(clusters[0][i], i);
        EXPECT_EQ(clusters[1][i], i + 6);
    }
}

// A cluster of near-identical vectors cannot be separated by k-means (every point ties for every center): after
// the repair steps give up, it is cut by index, as equal as array_split makes the pieces.
TEST(PyramidClusterTest, InseparableClusterCutByIndex) {
    AVector<AVector<double>> rows;
    for (int i = 0; i < 13; ++i) {
        rows << AVector<double> { 1.0, 0.0 };   // thirteen copies of one templated entry
    }

    const auto clusters = pyramid_cluster::clusterVectors(normalizedRows(rows));

    // cut into ceil(13 / 12) = 2 equal pieces, sizes 7 + 6 (which points land in which piece is up to the seed:
    // the cluster is cut in its working order, the way array_split cuts it in the Python builder)
    ASSERT_EQ(clusters.size(), 2);
    EXPECT_EQ(totalMembers(clusters), std::size_t { 13 });
    EXPECT_TRUE((clusters[0].size() == 7 && clusters[1].size() == 6) ||
                (clusters[0].size() == 6 && clusters[1].size() == 7));
    for (const auto& cluster : clusters) {
        for (std::size_t i = 1; i < cluster.size(); ++i) {
            EXPECT_LT(cluster[i - 1], cluster[i]);
        }
    }

    // a multiple of MAX_SIZE cuts evenly
    AVector<AVector<double>> twoDozen;
    for (int i = 0; i < 24; ++i) {
        twoDozen << AVector<double> { 1.0, 0.0 };
    }
    const auto dozen = pyramid_cluster::clusterVectors(normalizedRows(twoDozen));
    ASSERT_EQ(dozen.size(), 2);
    ASSERT_EQ(dozen[0].size(), 12);
    ASSERT_EQ(dozen[1].size(), 12);
    EXPECT_EQ(totalMembers(dozen), std::size_t { 24 });
}

// The reseed step keeps every point clustered and no cluster empty; the result is a partition either way.
TEST(PyramidClusterTest, ReseedingKeepsThePartitionComplete) {
    for (const int count : { 7, 30 }) {
        AVector<AVector<double>> rows;
        for (int i = 0; i < count; ++i) {
            rows << AVector<double> { 1.0, 0.0 };
        }
        const auto clusters = pyramid_cluster::clusterVectors(normalizedRows(rows));
        EXPECT_GT(clusters.size(), std::size_t { 0 });
        EXPECT_EQ(totalMembers(clusters), static_cast<std::size_t>(count));
        for (const auto& cluster : clusters) {
            EXPECT_FALSE(cluster.empty());
            EXPECT_LE(cluster.size(), pyramid_cluster::MAX_SIZE);
        }
        // members ascending, clusters ordered by their smallest member
        for (const auto& cluster : clusters) {
            for (std::size_t i = 1; i < cluster.size(); ++i) {
                EXPECT_LT(cluster[i - 1], cluster[i]);
            }
        }
        for (std::size_t i = 1; i < clusters.size(); ++i) {
            EXPECT_LT(clusters[i - 1].front(), clusters[i].front());
        }
    }
}

// The same vectors and the same seed give the same partition, run after run.
TEST(PyramidClusterTest, DeterministicForFixedSeed) {
    AVector<AVector<double>> rows;
    for (int i = 0; i < 20; ++i) {
        rows << AVector<double> { std::sin(i * 1.7), std::cos(i * 0.9) };
    }
    const auto first = pyramid_cluster::clusterVectors(normalizedRows(rows), 2026'12'10);
    const auto second = pyramid_cluster::clusterVectors(normalizedRows(rows), 2026'12'10);
    ASSERT_EQ(first.size(), second.size());
    for (std::size_t c = 0; c < first.size(); ++c) {
        ASSERT_EQ(first[c].size(), second[c].size());
        for (std::size_t i = 0; i < first[c].size(); ++i) {
            EXPECT_EQ(first[c][i], second[c][i]);
        }
    }
}

// cutByIndex directly: pieces of at most MAX_SIZE, as equal as array_split makes them.
TEST(PyramidClusterTest, CutByIndexPieces) {
    auto thirteen = pyramid_cluster::cutByIndex(13);
    ASSERT_EQ(thirteen.size(), 2);
    ASSERT_EQ(thirteen[0].size(), 7);
    ASSERT_EQ(thirteen[1].size(), 6);
    EXPECT_EQ(thirteen[1].front(), 7);

    auto twelve = pyramid_cluster::cutByIndex(12);
    ASSERT_EQ(twelve.size(), 1);
    EXPECT_EQ(twelve[0].size(), 12);

    auto one = pyramid_cluster::cutByIndex(1);
    ASSERT_EQ(one.size(), 1);
    EXPECT_EQ(one[0].front(), 0);
}
