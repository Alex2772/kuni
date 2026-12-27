#include "diary_read.h"

#include <algorithm>
#include <range/v3/view/take.hpp>

#include "AUI/Logging/ALogger.h"
#include "config.h"
#include "entry_common.h"
#include "page_common.h"
#include "util/context_dedup.h"
#include "util/cosine_similarity.h"

namespace {
using context_dedup::NoteKind;
constexpr auto LOG_TAG = "diary_read";
constexpr std::size_t HINT_COUNT = 5;
constexpr std::size_t SOURCE_EXCERPT_CODEPOINTS = 160;

// Alex2772 (13 Dec 2026): the citing digests are computed from the digests listing on every read, and
// nothing is written into the entry: the digests are a rebuildable cache over the entries (Diary's own
// rule - anything derived from the entries must be a cache), so an entry rewritten to carry its digests
// would drift.
/**
 * @brief The tail of #diary_read: one line naming the digests whose sources include the entry, highest level
 *       first, `часть дайджеста: [[<note name>]]` - or an empty string when nothing cites the entry.
 * @details
 * One classification path (Digests::classifySources) decides which links of a digest are sources; a digest
 * citing the entry through several spellings is listed once. The stable sort keeps the listing order (level
 * then id) among digests of one level.
 */
AString citingDigestsLine(Diary& diary, const Diary::EntryEx& entry, const AVector<Digests::Digest>& allDigests) {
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
        lookupEmbedding = co_await diary.openAI()->embedding({ .config = config().embedding }, std::move(lookupText));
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

const Diary::EntryEx* findEntry(Diary& diary, AStringView name) {
    const auto& listing = diary.list();
    const auto it = std::find_if(listing.begin(), listing.end(), [&](const Diary::EntryEx& entry) {
        return entry.id == name;
    });
    return it != listing.end() ? &*it : diary.entryByNoteName(name);
}

AOptional<Pages::Page> findPage(const AVector<Pages::Page>& pages, AStringView name, bool explicitPath) {
    if (explicitPath) {
        if (auto page = std::find_if(pages.begin(), pages.end(), [&](const Pages::Page& p) { return p.fileName == name; });
            page != pages.end()) {
            return *page;
        }
    }
    return page_tools::findPage(pages, name);
}

AString alreadyOpened(AStringView name, AStringView openedWith) {
    return "[[{}]] is already in the context above (opened with #{}); not repeated."_format(name, openedWith);
}

AString readEntry(
    Diary& diary,
    const Diary::EntryEx& found,
    AStringView requestedId,
    const AVector<Digests::Digest>& allDigests,
    const IOpenAIChat::Session& context,
    tools::DiaryReadUsage usage) {
    if (config().toolsDedup) {
        if (auto openedWith = context_dedup::noteOpenedInContext(
                context, { AString(requestedId), found.id, found.fileStemOrId() }, NoteKind::ENTRY)) {
            return alreadyOpened(requestedId, *openedWith);
        }
    }
    if (usage == tools::DiaryReadUsage::TRACK) {
        // Diary::list() is const-only, but the cached entry itself is mutable, for usage tracking.
        auto& entry = const_cast<Diary::EntryEx&>(found);
        entry.incrementUsageCount();
        diary.save(entry);
    }
    return "<diary_entry id=\"{}\">\n{}\n</diary_entry>"_format(found.id, diary.entryTextForModel(found)) +
           citingDigestsLine(diary, found, allDigests);
}

AString readPage(Diary& diary, const Pages::Page& page, AStringView name, const IOpenAIChat::Session& context) {
    if (config().toolsDedup) {
        AVector<AString> names { AString(name), page.title, page.fileName };
        names.insertAll(page.aliases);
        if (auto openedWith = context_dedup::noteOpenedInContext(context, names, NoteKind::PAGE)) {
            return alreadyOpened(name, *openedWith);
        }
    }
    return page_tools::renderPageFull(diary, page);
}

AString entrySourceLine(const Digests::Source& source) {
    return "entry id={} | {}"_format(source.id, entry_tools::excerpt(source.title, SOURCE_EXCERPT_CODEPOINTS));
}

AString readDigest(
    Diary& diary,
    const Digests::Digest& digest,
    AStringView requestedId,
    const AVector<Digests::Digest>& allDigests,
    const IOpenAIChat::Session& context) {
    if (config().toolsDedup) {
        if (auto openedWith = context_dedup::noteOpenedInContext(
                context, { AString(requestedId), digest.id, digest.fileName }, NoteKind::DIGEST)) {
            return alreadyOpened(requestedId, *openedWith);
        }
    }
    AString out = "<digest id=\"{}\" level=\"{}\" title=\"{}\">\n{}\n</digest>\n"_format(
        digest.id, digest.level, diary.digestTitleForModel(digest), diary.digestTextForModel(digest));
    // one classification path (Digests::classifySources): the entry, digest and missing sources in the
    // order of the links; the lines open with the link as written, the rest keeps what the tool calls
    // need (the id for #diary_read)
    const auto sources = Digests::classifySources(diary, allDigests, digest);
    AString sourcesBlock;
    AString linksBlock;
    for (const auto& source : sources) {
        switch (source.kind) {
            case Digests::Source::Kind::ENTRY:
                sourcesBlock += "\n- [[{}]] - {} (open with #diary_read)"_format(source.noteName, entrySourceLine(source));
                break;
            case Digests::Source::Kind::DIGEST: {
                const bool pending = diary.memoryUpdates().pendingNoteNames.contains(source.noteName);
                sourcesBlock += "\n- [[{}]] - digest id={} level={} | {} (open with #diary_read)"_format(
                    source.noteName, source.id, source.level, pending ? AString("Awaiting rebuild") : source.title);
                break;
            }
            case Digests::Source::Kind::MISSING:
                sourcesBlock += "\n- missing [[{}]]"_format(source.noteName);
                break;
        }
    }
    // the entity links: the ones classifySources did not claim; resolved the same way #diary_read
    // resolves the links of a page. The text is printed verbatim above, links included, so the model
    // sees them in place
    const auto classified = [&] {
        ASet<AString> result;
        for (const auto& source : sources) {
            result << source.link;
        }
        return result;
    }();
    for (const auto& link : digest.links) {
        if (classified.contains(link)) {
            continue;
        }
        if (auto page = page_tools::findPage(diary.pages(), link)) {
            linksBlock += " [[{}]] -> page \"{}\";"_format(link, page->title);
        } else {
            linksBlock += " [[{}]] -> stub (no page yet);"_format(link);
        }
    }
    if (sources.empty()) {
        out += "sources: none";
    } else {
        out += "sources ({}):"_format(sources.size());
        out += sourcesBlock;
    }
    if (!linksBlock.empty()) {
        out += "\nlinks:";
        out += linksBlock;
    }
    return out;
}

AFuture<AString> missingEntry(Diary& diary, AString requestedId) {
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

AString missingDigest(AStringView name, const AVector<Digests::Digest>& digests) {
    AStringVector hints;
    for (const auto& digest : digests | ranges::view::take(HINT_COUNT)) {
        hints << digest.id;
    }
    if (hints.empty()) {
        return "Digest \"{}\" not found: you have no memory digests yet."_format(name);
    }
    return "Digest \"{}\" not found. Existing digests: {}."_format(name, hints.join(", "));
}

AString missingPage(AStringView name, const AVector<Pages::Page>& pages) {
    AStringVector hints;
    for (const auto& page : pages | ranges::view::take(HINT_COUNT)) {
        hints << page.title;
    }
    if (hints.empty()) {
        return "Note \"{}\" not found. Use #diary_search or #diary_grep to find a note."_format(name);
    }
    return "Note \"{}\" not found. Your pages: {}. Use #diary_search or #diary_grep to find a note."_format(
        name, hints.join(", "));
}

bool looksLikeEntry(AStringView name) {
    return std::all_of(name.begin(), name.end(), [](char c) { return c >= '0' && c <= '9'; }) ||
           (name.size() >= 10 && name[4] == '-' && name[7] == '-');
}

}   // namespace

OpenAITools::Tool tools::diaryRead(Diary& diary, DiaryReadUsage usage) {
    return {
        .name = "diary_read",
        .description = "Opens any of YOUR diary notes in full: an entry, page or digest. Pass the note's ID, "
                       "name, alias or [[wikilink]] from a search result or another note. Entries show their "
                       "citing digests, pages show their links and newest attached entries, digests show their "
                       "sources. Follow any of these links with the same tool. Re-reading a note already in "
                       "the context returns a reference instead of repeating it.",
        .parameters = {
            .properties = {
                { "note", { .type = "string", .description = "Note ID, name, alias or [[wikilink]]. If ambiguous, use the relative path suggested by the tool." } },
            },
            .required = { "note" },
        },
        .dedupWhenRepeated = true,
        .handler = [&diary, usage](OpenAITools::Ctx ctx) -> AFuture<AString> {
            const auto reference = context_dedup::parseNoteReference(
                ctx.args["note"].asStringOpt().valueOrException("note string is required"));
            const auto& name = reference.name;
            if (name.empty()) {
                co_return "Specify a diary note to open.";
            }
            const auto mayBe = [&](NoteKind kind) { return !reference.kind || *reference.kind == kind; };
            const auto* entry = mayBe(NoteKind::ENTRY) ? findEntry(diary, name) : nullptr;
            if (reference.kind == NoteKind::ENTRY) {
                if (const auto* byName = diary.entryByNoteName(name)) {
                    entry = byName;
                }
            }
            const auto pages = mayBe(NoteKind::PAGE) ? diary.pages().list() : AVector<Pages::Page> {};
            const auto page = findPage(pages, name, reference.kind == NoteKind::PAGE);
            // Entry reads also need the digest listing to show citing digests. Share this listing with lookup.
            const auto digests = (mayBe(NoteKind::DIGEST) || entry != nullptr) ? diary.digests().list()
                                                                               : AVector<Digests::Digest> {};
            const auto digest = mayBe(NoteKind::DIGEST) ? Digests::findIn(digests, name) : AOptional<Digests::Digest> {};

            AStringVector matches;
            if (entry) {
                matches << "./" + entry->fileStemOrId();
            }
            if (page) {
                matches << "pages/" + page->fileName;
            }
            if (digest) {
                matches << "digests/" + digest->fileName;
            }
            if (matches.size() > 1) {
                co_return "Note \"{}\" is ambiguous. Open one of: {}."_format(name, matches.join(", "));
            }
            if (entry) {
                co_return readEntry(diary, *entry, name, digests, ctx.temporaryContext, usage);
            }
            if (page) {
                co_return readPage(diary, *page, name, ctx.temporaryContext);
            }
            if (digest) {
                co_return readDigest(diary, *digest, name, digests, ctx.temporaryContext);
            }
            if (reference.kind == NoteKind::ENTRY || (!reference.kind && looksLikeEntry(name))) {
                co_return co_await missingEntry(diary, name);
            }
            if (reference.kind == NoteKind::DIGEST || (!reference.kind && context_dedup::noteNameKey(name).startsWith("digest-l"))) {
                co_return missingDigest(name, digests);
            }
            co_return missingPage(name, pages);
        },
    };
}
