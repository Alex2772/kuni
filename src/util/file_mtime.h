#pragma once

#include <AUI/IO/APath.h>

#include <cstdint>

namespace util {

/**
 * @brief Modification time of a file, seconds since the epoch; 0 when the file does not exist.
 * @details
 * Second resolution (what APath::fileModifyTime provides) is exactly what the sidecar record staleness rule needs
 * (EmbeddingStore::isCurrent): a record written by the old binary always precedes the note it was saved with, and
 * both land within the same second, so equality counts as unchanged and only a later edit invalidates.
 */
inline std::int64_t modifiedAt(const APath& file) {
    if (!file.isRegularFileExists()) {
        return 0;
    }
    return static_cast<std::int64_t>(file.fileModifyTime());
}

}   // namespace util
