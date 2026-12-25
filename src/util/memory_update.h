#pragma once

#include <AUI/Common/AOptional.h>
#include <AUI/Common/AString.h>
#include <AUI/Common/AStringVector.h>
#include <AUI/Thread/AFuture.h>

#include <cstdint>
#include <functional>
#include <span>

namespace memory_update {

struct Update {
    std::int64_t pageId;
    AString source;
    AString oldText;
    AString quote;
    // Empty targets the subject's page. Otherwise this is the stable id of an entry or digest.
    AString target;
    bool supplements = false;
    AStringVector sourceEntries;

    // Provenance is resolved by the vault, independently of what the model proposed.
    bool operator==(const Update& other) const {
        return pageId == other.pageId && source == other.source && oldText == other.oldText && quote == other.quote &&
               target == other.target && supplements == other.supplements;
    }
};

/** The channel owns the source reference format and authenticates the quoted statement. */
struct SourceChannel {
    std::function<AFuture<bool>(const Update&)> verify;
    AString instructions;
};

[[nodiscard]] bool isPiece(AStringView piece);
[[nodiscard]] AOptional<Update> fromPiece(AStringView piece);
[[nodiscard]] AOptional<Update> fromProperty(AStringView line);
[[nodiscard]] AString property(const Update& correction);
[[nodiscard]] AOptional<std::size_t> uniqueMatch(AStringView note, AStringView oldText);
[[nodiscard]] AString quotedText(const Update& correction);

/** Projects the newest verified corrections over the original page. Overlapping older spans are skipped. */
[[nodiscard]] AString apply(AStringView note, std::span<const Update> newestFirst);

}   // namespace memory_update
