//
// PyramidFailedCache: the rebuildable cache of the clusters the nightly digest build has given up on
// (<diaryDir>/.kuni/pyramid_failed.json). See PyramidFailedCache.h.
//

#include "PyramidFailedCache.h"

#include <AUI/IO/AFileInputStream.h>
#include <AUI/IO/AFileOutputStream.h>
#include <AUI/Json/AJson.h>
#include <AUI/Logging/ALogger.h>

#include <algorithm>
#include <cstdint>

static constexpr auto LOG_TAG = "PyramidFailedCache";

AJSON_FIELDS(pyramid_failed::Record,
             AJSON_FIELDS_ENTRY(fails)
             AJSON_FIELDS_ENTRY(lastFailed))

AJSON_FIELDS(pyramid_failed::State,
             AJSON_FIELDS_ENTRY(clusters))

namespace pyramid_failed {

AString clusterKey(AVector<AString> sourceIds) {
    std::sort(sourceIds.begin(), sourceIds.end());
    constexpr std::uint64_t OFFSET_BASIS = 1'469'598'103'934'665'603ull;
    constexpr std::uint64_t PRIME = 1'099'511'628'211ull;
    std::uint64_t hash = OFFSET_BASIS;
    for (const auto& id : sourceIds) {
        for (const auto c : id.bytes()) {
            hash = (hash ^ static_cast<std::uint8_t>(c)) * PRIME;
        }
        hash = (hash ^ static_cast<std::uint8_t>('\n')) * PRIME;   // the separator between the ids
    }
    return "{:016x}"_format(hash);
}

State load(const APath& diaryDir) {
    const auto path = diaryDir / ".kuni" / "pyramid_failed.json";
    if (!path.isRegularFileExists()) {
        return {};
    }
    try {
        return aui::from_json<State>(AJson::fromStream(AFileInputStream(path)));
    } catch (const AException& e) {
        // the state is a rebuildable cache: an unreadable file costs the clusters their counters, nothing else
        ALogger::warn(LOG_TAG) << "unreadable give-up state (" << path << "): " << e.getMessage() << "; starting "
                               << "fresh";
        return {};
    }
}

void save(const APath& diaryDir, const State& state) {
    const auto path = diaryDir / ".kuni" / "pyramid_failed.json";
    path.parent().makeDirs();
    const auto temp = AString(path) + ".tmp";
    AFileOutputStream(temp) << AJson::toString(aui::to_json(state));
    APath::move(temp, path);
}

}   // namespace pyramid_failed
