//
// PyramidCluster: deterministic spherical k-means over diary embeddings, the unit the digest pyramid's levels
// are built over. See PyramidCluster.h.
//

#include "PyramidCluster.h"

#include <AUI/Common/AMap.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <ranges>

namespace pyramid_cluster {

namespace {

// a cluster that stays empty at scale poisons the build (its center stops moving and the oversized remainder
// recurses forever), so the k-means loop is capped
constexpr int MAX_ITER = 50;

/**
 * @brief SplitMix64: a tiny deterministic PRNG playing the role numpy's default_rng plays in the Python builder.
 * @details
 * Not the same bit stream as numpy's — the C++ build clusters by its own fixed stream; what matters is that the
 * same seed gives the same partition.
 */
class Rng {
public:
    explicit Rng(std::uint64_t seed) : mState(seed + 0x9E37'79B9'7F4A'7C15ull) {}

    std::uint64_t next() {
        std::uint64_t z = (mState += 0x9E37'79B9'7F4A'7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58'476D'1CE4'E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D0'49BB'1331'11EBull;
        return z ^ (z >> 31);
    }

    std::size_t below(std::size_t n) { return n == 0 ? 0 : static_cast<std::size_t>(next() % n); }

    double nextReal() { return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0); }

private:
    std::uint64_t mState;
};

double dot(std::span<const float> a, std::span<const float> b) {
    double result = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        result += static_cast<double>(a[i]) * static_cast<double>(b[i]);
    }
    return result;
}

/**
 * @brief k-means++ seeding on cosine distance; deterministic for a given rng state.
 */
AVector<std::size_t> kmeansppInit(const VectorMatrix& e, std::size_t k, Rng& rng) {
    const auto n = e.rowCount();
    AVector<std::size_t> centers;
    centers.reserve(k);
    centers << rng.below(n);
    AVector<double> dist(n);
    for (std::size_t i = 0; i < n; ++i) {
        dist[i] = 1.0 - dot(e.row(i), e.row(centers.front()));
    }
    for (std::size_t c = 1; c < k; ++c) {
        const auto total = std::accumulate(dist.begin(), dist.end(), 0.0);
        if (total <= 1e-12) {
            centers << rng.below(n);
            continue;
        }
        const auto r = rng.nextReal() * total;
        // the first row whose prefix sum of distances reaches r (numpy's searchsorted on the cumsum)
        double running = 0.0;
        std::size_t idx = n - 1;
        for (std::size_t i = 0; i < n; ++i) {
            running += dist[i];
            if (running >= r) {
                idx = i;
                break;
            }
        }
        centers << idx;
        for (std::size_t i = 0; i < n; ++i) {
            dist[i] = std::min(dist[i], 1.0 - dot(e.row(i), e.row(idx)));
        }
    }
    return centers;
}

/**
 * @brief Spherical k-means: assignment of every row to its nearest center, without empty clusters.
 * @details
 * Every cluster keeps at least one point: an empty cluster is reseeded with the worst-fitting point of a cluster
 * that can spare one. Without that a cluster stays empty (k of thousands; on a big diary two empty clusters were
 * given the same point), its center turns into zero, argmax sends every point to the same place and the oversized
 * remainder recurses forever.
 */
AVector<std::size_t> sphericalKmeans(const VectorMatrix& e, std::size_t k, std::uint64_t seed) {
    const auto n = e.rowCount();
    const auto d = e.dimension;
    Rng rng(seed);
    VectorMatrix centers { .dimension = d, .cells = AVector<float>(k * d, 0.0f) };
    // kmeansppInit answers row indices; the centers array is indexed by its own ordinal
    const auto chosen = kmeansppInit(e, k, rng);
    for (std::size_t ordinal = 0; ordinal < chosen.size(); ++ordinal) {
        std::ranges::copy(e.row(chosen[ordinal]), centers.row(ordinal).begin());
    }
    constexpr std::size_t NONE = static_cast<std::size_t>(-1);
    AVector<std::size_t> assign(n, NONE);
    for (int iteration = 0; iteration < MAX_ITER; ++iteration) {
        AVector<std::size_t> newAssign(n, 0);
        AVector<double> bestSim(n, 0.0);
        for (std::size_t i = 0; i < n; ++i) {
            double best = -std::numeric_limits<double>::infinity();
            std::size_t bestCluster = 0;
            for (std::size_t c = 0; c < k; ++c) {
                const auto s = dot(e.row(i), centers.row(c));
                if (s > best) {   // strict: ties keep the first cluster, the way argmax does
                    best = s;
                    bestCluster = c;
                }
            }
            newAssign[i] = bestCluster;
            bestSim[i] = best;
        }

        // reseed empty clusters with the worst-fitting point of a cluster that can spare one
        AVector<std::size_t> counts(k, 0);
        for (const auto a : newAssign) {
            ++counts[a];
        }
        for (std::size_t c = 0; c < k; ++c) {
            if (counts[c] > 0) {
                continue;
            }
            std::size_t victim = NONE;
            double victimSim = std::numeric_limits<double>::infinity();
            for (std::size_t i = 0; i < n; ++i) {
                if (counts[newAssign[i]] > 1 && bestSim[i] < victimSim) {
                    victim = i;
                    victimSim = bestSim[i];
                }
            }
            if (victim == NONE) {
                break;
            }
            --counts[newAssign[victim]];
            ++counts[c];
            newAssign[victim] = c;
        }

        if (newAssign == assign) {
            break;
        }
        assign = newAssign;
        AVector<double> sums(k * d, 0.0);
        for (std::size_t i = 0; i < n; ++i) {
            const auto base = assign[i] * d;
            const auto row = e.row(i);
            for (std::size_t j = 0; j < d; ++j) {
                sums[base + j] += row[j];
            }
        }
        for (std::size_t c = 0; c < k; ++c) {
            const auto base = c * d;
            double norm = 0.0;
            for (std::size_t j = 0; j < d; ++j) {
                norm += sums[base + j] * sums[base + j];
            }
            const auto denominator = std::max(std::sqrt(norm), 1e-12);
            for (std::size_t j = 0; j < d; ++j) {
                centers.row(c)[j] = static_cast<float>(sums[base + j] / denominator);
            }
        }
    }
    return assign;
}

/**
 * @brief Unit-length centroid of a cluster; a zero vector for an empty one.
 */
AVector<float> centroid(const VectorMatrix& e, const AVector<std::size_t>& cluster) {
    AVector<float> result(e.dimension, 0.0f);
    if (cluster.empty()) {
        return result;
    }
    AVector<double> sums(e.dimension, 0.0);
    for (const auto i : cluster) {
        const auto row = e.row(i);
        for (std::size_t j = 0; j < e.dimension; ++j) {
            sums[j] += row[j];
        }
    }
    double norm = 0.0;
    for (std::size_t j = 0; j < e.dimension; ++j) {
        norm += sums[j] * sums[j];
    }
    const auto denominator = std::max(std::sqrt(norm), 1e-12);
    for (std::size_t j = 0; j < e.dimension; ++j) {
        result[j] = static_cast<float>(sums[j] / denominator);
    }
    return result;
}

/**
 * @brief Merges clusters below MIN_SIZE into their nearest neighbour (max cosine of centroids).
 */
AVector<AVector<std::size_t>> mergeTiny(const VectorMatrix& e, AVector<AVector<std::size_t>> clusters) {
    if (clusters.size() < 2) {
        // nothing to merge into; a lone cluster below MIN_SIZE stays (the geometry left no alternative)
        return clusters;
    }
    for (;;) {
        AOptional<std::size_t> smallest;
        for (std::size_t c = 0; c < clusters.size(); ++c) {
            if (clusters[c].size() >= MIN_SIZE) {
                continue;
            }
            if (!smallest.hasValue() || clusters[c].size() < clusters[*smallest].size()) {
                smallest = c;
            }
        }
        if (!smallest.hasValue()) {
            return clusters;
        }
        const auto origin = centroid(e, clusters[*smallest]);
        double bestSim = -2.0;
        AOptional<std::size_t> nearest;
        for (std::size_t c = 0; c < clusters.size(); ++c) {
            if (c == *smallest) {
                continue;
            }
            const auto sim = dot(centroid(e, clusters[c]), origin);
            if (sim > bestSim) {   // strict: ties keep the first cluster, the way argmax does
                bestSim = sim;
                nearest = c;
            }
        }
        if (!nearest.hasValue()) {
            return clusters;
        }
        clusters[*nearest].insert(clusters[*nearest].end(), clusters[*smallest].begin(), clusters[*smallest].end());
        clusters.erase(clusters.begin() + static_cast<std::ptrdiff_t>(*smallest));
    }
}

/**
 * @brief Pieces of at most MAX_SIZE members, in index order: for a cluster the geometry cannot separate.
 */
AVector<AVector<std::size_t>> cutByIndexImpl(std::size_t count) {
    AVector<AVector<std::size_t>> result;
    if (count == 0) {
        return result;
    }
    const auto pieces = (count + MAX_SIZE - 1) / MAX_SIZE;
    const auto base = count / pieces;
    const auto extra = count % pieces;
    std::size_t begin = 0;
    for (std::size_t p = 0; p < pieces; ++p) {
        const auto size = base + (p < extra ? 1 : 0);
        AVector<std::size_t> piece(size);
        std::iota(piece.begin(), piece.end(), begin);
        begin += size;
        result << std::move(piece);
    }
    return result;
}

AVector<AVector<std::size_t>> clusterVectorsImpl(const VectorMatrix& e, std::uint64_t seed, int target, int depth);

/**
 * @brief Splits clusters above MAX_SIZE by clustering their members with the same routine.
 */
AVector<AVector<std::size_t>> splitOversized(const VectorMatrix& e, const AVector<AVector<std::size_t>>& clusters,
                                             std::uint64_t seed, int depth) {
    AVector<AVector<std::size_t>> out;
    for (const auto& c : clusters) {
        if (c.size() <= MAX_SIZE) {
            out << c;
            continue;
        }
        VectorMatrix sub { .dimension = e.dimension, .cells = AVector<float>(c.size() * e.dimension, 0.0f) };
        for (std::size_t r = 0; r < c.size(); ++r) {
            std::ranges::copy(e.row(c[r]), sub.row(r).begin());
        }
        for (auto& g : clusterVectorsImpl(sub, seed + 17 * c.size(), TARGET, depth + 1)) {
            AVector<std::size_t> mapped(g.size());
            std::ranges::transform(g, mapped.begin(), [&](std::size_t i) { return c[i]; });
            out << std::move(mapped);
        }
    }
    return out;
}

AVector<AVector<std::size_t>> clusterVectorsImpl(const VectorMatrix& e, std::uint64_t seed, int target, int depth) {
    const auto n = e.rowCount();
    if (depth > MAX_DEPTH) {
        return cutByIndexImpl(n);
    }
    const auto k = std::max<std::size_t>(
      1, (n + static_cast<std::size_t>(target) - 1) / static_cast<std::size_t>(std::max(target, 1)));
    auto assign = sphericalKmeans(e, k, seed);
    AVector<AVector<std::size_t>> clusters;
    for (std::size_t c = 0; c < k; ++c) {
        AVector<std::size_t> members;
        for (std::size_t i = 0; i < n; ++i) {
            if (assign[i] == c) {
                members << i;
            }
        }
        if (!members.empty()) {   // the reseed step leaves no empties; dropped defensively
            clusters << std::move(members);
        }
    }
    clusters = mergeTiny(e, std::move(clusters));
    for (int round = 0; round < 5; ++round) {   // splitting can create tiny groups and vice versa; cap the ping-pong
        const auto largest = std::ranges::max(clusters, std::ranges::less {}, &AVector<std::size_t>::size).size();
        if (largest <= MAX_SIZE) {
            break;
        }
        clusters = mergeTiny(e, splitOversized(e, clusters, seed, depth));
    }
    AVector<AVector<std::size_t>> out;
    for (auto& c : clusters) {
        if (c.size() > MAX_SIZE) {
            // a cluster of near-identical vectors the repair steps could not break up: cut by index
            for (auto& piece : cutByIndexImpl(c.size())) {
                AVector<std::size_t> mapped(piece.size());
                std::ranges::transform(piece, mapped.begin(), [&](std::size_t i) { return c[i]; });
                out << std::move(mapped);
            }
        } else {
            out << std::move(c);
        }
    }
    for (auto& c : out) {
        std::sort(c.begin(), c.end());
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.front() < b.front(); });
    return out;
}

}   // namespace

AVector<AVector<std::size_t>> clusterVectors(const VectorMatrix& vectors, std::uint64_t seed, int target) {
    if (vectors.rowCount() == 0) {
        return {};
    }
    return clusterVectorsImpl(vectors, seed, target, 0);
}

AVector<AVector<std::size_t>> cutByIndex(std::size_t count) { return cutByIndexImpl(count); }

AString sizeReport(const AVector<AVector<std::size_t>>& clusters) {
    AMap<std::size_t, int> sizes;
    std::size_t outside = 0;
    double total = 0.0;
    for (const auto& c : clusters) {
        ++sizes[c.size()];
        total += static_cast<double>(c.size());
        if (c.size() < MIN_SIZE || c.size() > MAX_SIZE) {
            ++outside;
        }
    }
    const auto mean = clusters.empty() ? 0.0 : total / static_cast<double>(clusters.size());
    AString result = "outside {}..{}: {} clusters; mean {:.2f};"_format(MIN_SIZE, MAX_SIZE, outside, mean);
    for (const auto& [size, count] : sizes) {
        result += " {}:{}"_format(size, count);
    }
    return result;
}

}   // namespace pyramid_cluster
