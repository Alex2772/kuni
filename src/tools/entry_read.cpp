//
// entry_read: opens a single diary entry for the model verbatim, and counts the reading (usageCount
// and lastUsed) - the only tool of the entry_* family that touches the usage metadata. The output ends
// with the digests whose sources include the entry (часть дайджеста, highest level first), so the model
// can go up from a fact to its digest.
//

#include "entry_read.h"

#include <algorithm>
#include <range/v3/view/take.hpp>

#include "AUI/Logging/ALogger.h"
#include "config.h"
#include "entry_common.h"
#include "util/context_dedup.h"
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

// Alex2772 (13 Dec 2026): the citing digests are computed from the digests listing on every read, and
// nothing is written into the entry: the digests are a rebuildable cache over the entries (Diary's own
// rule - anything derived from the entries must be a cache), so an entry rewritten to carry its digests
// would drift.
/**
 * @brief The tail of #entry_read: one line naming the digests whose sources include the entry, highest level
 *       first, `часть дайджеста: [[<note name>]]` - or an empty string when nothing cites the entry.
 * @details
 * One classification path (Digests::classifySources) decides which links of a digest are sources; a digest
 * citing the entry through several spellings is listed once. The stable sort keeps the listing order (level
 * then id) among digests of one level.
 */
AString citingDigestsLine(Diary& diary, const Diary::EntryEx& entry) {
    const auto allDigests = diary.digests().list();
    AVector<const Digests::Digest*> citing;
    for (const auto& digest : allDigests) {
        for (const auto& source : Digests::classifySources(diary, allDigests, digest)) {
            if (source.kind == Digests::Source::Kind::ENTRY && source.id == entry.id) {
                citing << &digest;
                break;
            }
        }
    }
    if (citing.empty()) {
        return {};
    }
    std::stable_sort(citing.begin(), citing.end(), [](const Digests::Digest* a, const Digests::Digest* b) {
        return a->level > b->level;
    });
    AString out = "\nчасть дайджеста:";
    for (const auto* digest : citing) {
        out += " [[{}]]"_format(digest->fileName);
    }
    return out;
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
                       "#entry_search (pass the id from a card) or #entry_grep (pass the note name from a "
                       "heading) when an excerpt looks relevant. Reading counts towards the entry's usage "
                       "stats, so read an entry only when you actually need it. If nothing matches, the "
                       "closest entries are suggested. The output ends with the digests citing the entry "
                       "(часть дайджеста, highest level first): go up from a fact to the digest that "
                       "summarises it with #digest_read. Asking for a note that is already in the context "
                       "returns a one-line reference instead of the content.",
        .parameters =
            {
                .properties =
                    {
                        {"id", {.type = "string", .description = "Id of the entry, as given by #entry_search cards. The note name (the file name without .md, as #entry_grep prints it in a heading) also works."}},
                    },
                .required = {"id"},
            },
        .dedupWhenRepeated = true,
        .handler = [&diary](OpenAITools::Ctx ctx) -> AFuture<AString> {
            const auto requestedId = stripMdSuffix(ctx.args["id"].asStringOpt().valueOrException("id string is required"));

            const auto& listing = diary.list();
            const auto it = std::find_if(listing.begin(), listing.end(), [&](const Diary::EntryEx& entry) {
                return entry.id == requestedId;
            });
            // Alex2772 (13 Dec 2026): the id is the identity and stays the first lookup; when it misses, the
            // request resolves as a note name - #entry_grep heads its hits with exactly that name (the file
            // stem, "YYYY-MM-DD HH-MM-SS <title>" on a migrated diary, where the numeric id rides in the
            // frontmatter), exact spelling first, then folded, the way Obsidian resolves [[wikilinks]].
            const Diary::EntryEx* found = it != listing.end() ? &*it : diary.entryByNoteName(requestedId);
            if (found != nullptr && config().toolsDedup) {
                // misc.tools_dedup rule 2: a complete earlier read of this entry is already in the context
                // (by other arguments - the id vs the note name - or the same content under another spelling).
                // The stub goes out before the usage bump: a repeated read must not count as reading.
                if (auto openedWith = context_dedup::noteOpenedInContext(
                        ctx.temporaryContext, { requestedId, found->id, found->fileStemOrId() })) {
                    co_return "[[{}]] is already in the context above (opened with #{}); not repeated."_format(
                        requestedId, *openedWith);
                }
            }
            if (found == nullptr) {
                // neither the id nor the note name matched: the request is likely a stale or mistyped
                // identifier, so the nearest entries are suggested.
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
            auto& entry = const_cast<Diary::EntryEx&>(*found);

            // the usage counter is bumped by #entry_read only: opening an entry is reading, and it is
            // the character's own reading that should show up in usageCount/lastUsed. Skimming cards
            // in #entry_search does not count.
            entry.incrementUsageCount();
            diary.save(entry);

            AString out = "<diary_entry id=\"{}\">\n{}\n</diary_entry>"_format(entry.id, entry.freeformBody);
            out += citingDigestsLine(diary, entry);
            co_return out;
        },
    };
}
