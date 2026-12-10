//
// entry_read: opens a single diary entry for the model verbatim, and counts the reading (usageCount
// and lastUsed) - the only tool of the entry_* family that touches the usage metadata.
//

#include "entry_read.h"

#include <algorithm>
#include <range/v3/view/take.hpp>

#include "AUI/Logging/ALogger.h"
#include "config.h"
#include "entry_common.h"
#include "util/cosine_similarity.h"

namespace {
constexpr auto LOG_TAG = "entry_read";
constexpr std::size_t HINT_COUNT = 5;

AString stripMdSuffix(AStringView id) {
    AString result = AString(id.trim());
    if (result.endsWith(".md")) {
        result = AString(AStringView(result).substr(0, result.length() - 3));
    }
    return result;
}

/**
 * @brief Ranks entries by embedding similarity to the given lookup text.
 * @details
 * The failed lookup is frequently a mistyped or stale identifier (e.g. an old file stem), so its
 * embedding still points roughly at the topic the model is after. Entries without a usable
 * embedding (or of another dimension) are skipped.
 */
AFuture<AVector<AString>> closestEntryIds(Diary& diary, AString lookupText) {
    std::valarray<double> lookupEmbedding;
    try {
        lookupEmbedding = co_await diary.openAI()->embedding({.config = config().embedding}, std::move(lookupText));
    } catch (const AException& e) {
        ALogger::warn(LOG_TAG) << "can't embed the lookup string for nearest-entry hints: " << e;
        co_return AVector<AString> {};
    }

    AVector<std::pair<double, AString>> ranked;
    for (const auto& entry : diary.list()) {
        if (entry.metadata.embedding.size() != lookupEmbedding.size()) {
            continue;
        }
        ranked << std::make_pair(util::cosine_similarity(lookupEmbedding, entry.metadata.embedding), entry.id);
    }
    std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first > b.first; });

    AVector<AString> result;
    for (const auto& [_, id] : ranked | ranges::view::take(HINT_COUNT)) {
        result << id;
    }
    co_return result;
}
}   // namespace

OpenAITools::Tool tools::entryRead(Diary& diary) {
    return {
        .name = "entry_read",
        .description = "Opens one of YOUR diary entries (long-term memory) in full, verbatim. Use it after "
                       "#entry_search (pass the id from a card) when an excerpt looks relevant. Reading counts "
                       "towards the entry's usage stats, so read an entry only when you actually need it. "
                       "If the id is unknown, the closest entries are suggested.",
        .parameters =
            {
                .properties =
                    {
                        {"id", {.type = "string", .description = "Id of the entry, as given by #entry_search cards (file name without .md also works)."}},
                    },
                .required = {"id"},
            },
        .handler = [&diary](OpenAITools::Ctx ctx) -> AFuture<AString> {
            const auto requestedId = stripMdSuffix(ctx.args["id"].asStringOpt().valueOrException("id string is required"));

            auto it = std::find_if(diary.list().begin(), diary.list().end(), [&](const Diary::EntryEx& entry) {
                return entry.id == requestedId;
            });
            if (it == diary.list().end()) {
                // id and file name are about to diverge (file names become "YYYY-MM-DD HH-MM-SS <title>.md"
                // while ids stay numeric), so lookup by file stem may miss as well.
                AVector<AString> hints = co_await closestEntryIds(diary, requestedId);
                if (hints.empty()) {
                    // no usable embeddings - point at whatever the diary has.
                    for (const auto& entry : diary.list()) {
                        hints << entry.id;
                        if (hints.size() >= HINT_COUNT) {
                            break;
                        }
                    }
                }
                if (hints.empty()) {
                    co_return "Diary entry \"{}\" not found: the diary is empty."_format(requestedId);
                }
                AString hintList;
                for (const auto& hint : hints) {
                    if (!hintList.empty()) {
                        hintList += ", ";
                    }
                    hintList += hint;
                }
                co_return "Diary entry \"{}\" not found. Closest entries: {}."_format(requestedId, hintList);
            }

            // Diary::list() is const-only, but the underlying cache is mutable (the same trick as in
            // tools/ask.cpp); the entry object itself is not const.
            auto& entry = const_cast<Diary::EntryEx&>(*it);

            // the usage counter is bumped by #entry_read only: opening an entry is reading, and it is
            // the character's own reading that should show up in usageCount/lastUsed. Skimming cards
            // in #entry_search does not count.
            entry.incrementUsageCount();
            diary.save(entry);

            co_return "<diary_entry id=\"{}\">\n{}\n</diary_entry>"_format(entry.id, entry.freeformBody);
        },
    };
}
