//
// digest_read: opens one digest of the pyramid in full and resolves its links through the one classification path
// (Digests::classifySources): a link that names an entry (open with #entry_read) or another digest (open with
// #digest_read) is a source, a dangling link in the shape of a note name is a missing source, the remaining entity
// links are resolved against the pages the same way #page_read resolves the links of a page.
//

#include "digest_read.h"

#include <AUI/Common/ASet.h>

#include "config.h"
#include "entry_common.h"
#include "page_common.h"
#include "util/context_dedup.h"

namespace {
constexpr std::size_t HINT_COUNT = 5;
constexpr std::size_t SOURCE_EXCERPT_CODEPOINTS = 160;

AString stripMdSuffix(AStringView id) {
    AString result = AString(id.trim());
    if (result.endsWith(".md")) {
        result = AString(AStringView(result).substr(0, result.length() - 3));
    }
    return result;
}

/**
 * @brief The line of a source that resolves to a diary entry: an excerpt of the entry's title line.
 */
AString entrySourceLine(const Digests::Source& source) {
    return "entry id={} | {}"_format(source.id, entry_tools::excerpt(source.title, SOURCE_EXCERPT_CODEPOINTS));
}
}   // namespace

OpenAITools::Tool tools::digestRead(Diary& diary) {
    return {
        .name = "digest_read",
        .description = "Opens one of YOUR memory digests in full: a short summary the pyramid builder (kuni pyramid-build) made over a "
                       "group of diary entries (level 1) or over lower-level digests (higher levels). Every "
                       "[[wikilink]] of the note naming an entry or another digest is listed as a source - the one "
                       "link form the diary uses: open an entry source with #entry_read, a digest source with "
                       "#digest_read; a source marked missing points at a note that no longer exists. The remaining "
                       "[[entity links]] are resolved against your pages, like in #page_read. Pass the id as given "
                       "by #digest_overview or #entry_search. Asking for a note that is already in the context "
                       "returns a one-line reference instead of the content.",
        .parameters =
            {
                .properties =
                    {
                        {"id", {.type = "string", .description = "Id of the digest, as given by #digest_overview or #entry_search (the full file name also works)."}},
                    },
                .required = {"id"},
            },
        .dedupWhenRepeated = true,
        .handler = [&diary](OpenAITools::Ctx ctx) -> AFuture<AString> {
            const auto requestedId = stripMdSuffix(ctx.args["id"].asStringOpt().valueOrException("id string is required"));

            // the folder is read once: the digest itself and its digest sources are looked up in the same listing
            const auto allDigests = diary.digests().list();
            auto digest = Digests::findIn(allDigests, requestedId);
            if (!digest) {
                AStringVector hints;
                for (const auto& d : allDigests) {
                    hints << d.id;
                    if (hints.size() >= HINT_COUNT) {
                        break;
                    }
                }
                if (hints.empty()) {
                    co_return "Digest \"{}\" not found: you have no memory digests yet. They are built by kuni pyramid-build over "
                              "groups of your diary entries."_format(requestedId);
                }
                co_return "Digest \"{}\" not found. Existing digests: {}."_format(requestedId, hints.join(", "));
            }
            if (config().toolsDedup) {
                // misc.tools_dedup rule 2: the digest is already fully in the context (opened by its id or its
                // file name).
                if (auto openedWith = context_dedup::noteOpenedInContext(
                        ctx.temporaryContext, { requestedId, digest->id, digest->fileName })) {
                    co_return "[[{}]] is already in the context above (opened with #{}); not repeated."_format(
                        requestedId, *openedWith);
                }
            }

            AString out = "<digest id=\"{}\" level=\"{}\" title=\"{}\">\n{}\n</digest>\n"_format(digest->id,
                                                                                                 digest->level,
                                                                                                 digest->title,
                                                                                                 digest->text);
            // one classification path (Digests::classifySources): the entry, digest and missing sources in the
            // order of the links; the lines open with the link as written, the rest keeps what the tool calls
            // need (the id for #entry_read / #digest_read)
            const auto sources = Digests::classifySources(diary, allDigests, *digest);
            AString sourcesBlock;
            AString linksBlock;
            for (const auto& source : sources) {
                switch (source.kind) {
                case Digests::Source::Kind::ENTRY:
                    sourcesBlock += "\n- [[{}]] - {} (open with #entry_read)"_format(source.noteName,
                                                                                     entrySourceLine(source));
                    break;
                case Digests::Source::Kind::DIGEST:
                    sourcesBlock += "\n- [[{}]] - digest id={} level={} | {} (open with #digest_read)"_format(
                        source.noteName, source.id, source.level, source.title);
                    break;
                case Digests::Source::Kind::MISSING:
                    sourcesBlock += "\n- missing [[{}]]"_format(source.noteName);
                    break;
                }
            }
            // the entity links: the ones classifySources did not claim; resolved the same way #page_read
            // resolves the links of a page. The text is printed verbatim above, links included, so the model
            // sees them in place
            const auto classified = [&] {
                ASet<AString> result;
                for (const auto& source : sources) {
                    result << source.link;
                }
                return result;
            }();
            for (const auto& link : digest->links) {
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
            co_return out;
        },
    };
}
