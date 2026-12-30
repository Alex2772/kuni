#pragma once

#include <AUI/Common/AMap.h>
#include <AUI/Common/AString.h>
#include <AUI/Common/AVector.h>
#include <AUI/IO/APath.h>

namespace pyramid_failed {

/**
 * @brief Nights with a content failure a cluster accumulates before the nightly build stops retrying it.
 * @details
 * A content failure — the endpoint answered, the answer was rejected — repeats at temperature 0: the same cluster
 * fails the same way night after night (the rehearsal vault had clusters of one-line near-identical entries that
 * failed every night and, three of them in a row, aborted the night before the give-up cache existed). After
 * {@link GIVE_UP_AFTER} failed nights the cluster is skipped: journaled, counted, reported by the dry run — and
 * retried once per run behind `--retry-given-up`. A cluster whose membership changed is a new key and starts from
 * zero; a success clears the counter; a transport failure (no answer) never touches it.
 */
constexpr int GIVE_UP_AFTER = 3;

/**
 * @brief One cluster's failed nights: the count and the UTC date of the last content failure.
 */
struct Record {
    int fails = 0;
    AString lastFailed;
};

/**
 * @brief The rebuildable give-up state (`<diaryDir>/.kuni/pyramid_failed.json`): cluster key -> record.
 * @details
 * Deleting the file rebuilds the state from nothing: every cluster is retried again, and the counters re-earn
 * themselves over the next nights.
 */
struct State {
    AMap<AString, Record> clusters;
};

/**
 * @brief Reads the state file; a missing or unreadable file is a fresh state (the cache is rebuildable).
 */
State load(const APath& diaryDir);

/**
 * @brief Writes the state atomically: a temporary file, then a rename over the old one.
 */
void save(const APath& diaryDir, const State& state);

/**
 * @brief The identity of a cluster's membership: a 64-bit FNV-1a hash over the sources' sorted ids.
 * @details
 * The ids are the stable identity (an entry's unix seconds, a digest's `digest-L<n>-<nnnn>`); the note names carry
 * a title that a rename would change and the counter would then quietly start over. Sorted, so the order the
 * clustering produced the members in does not matter; a membership that changed is a different key.
 */
AString clusterKey(AVector<AString> sourceIds);

}   // namespace pyramid_failed
