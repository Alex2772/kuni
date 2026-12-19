//
// digest_overview: the table of contents of the memory - the digests of the highest level present, one line each.
// A handful of lines instead of thousands of raw entries.
//

#include "digest_overview.h"

#include <algorithm>

#include "digest_common.h"

OpenAITools::Tool tools::digestOverview(Diary& diary) {
    return {
        .name = "digest_overview",
        .description = "Shows the table of contents of YOUR long-term memory: the top-level digests - short "
                       "summaries kuni pyramid-build makes over groups of your diary entries. One line each: id, "
                       "level, how many sources it covers, the title and the first line of the digest. Use it to "
                       "refresh the big picture of what you remember without reading thousands of raw entries; "
                       "follow up with #digest_read on a promising id, then with #entry_read on its sources.",
        .parameters =
            {
                .properties = {},
                .required = {},
            },
        .handler = [&diary](OpenAITools::Ctx ctx) -> AFuture<AString> {
            const auto all = diary.digests().list();
            if (all.empty()) {
                co_return "You have no memory digests yet: they are built by kuni pyramid-build over groups of your diary entries.";
            }

            // list() is sorted by level then id, so the highest level is at the end; only it is the table of
            // contents - lower levels are opened on demand through the sources of a higher-level digest.
            const auto topLevel = all.last().level;
            AVector<const Digests::Digest*> topLevelDigests;
            for (const auto& digest : all) {
                if (digest.level != topLevel) {
                    continue;
                }
                topLevelDigests << &digest;
            }

            AString out = "<memory_digests level=\"{}\" total=\"{}\" shown=\"{}\">\n"_format(
                topLevel, topLevelDigests.size(), std::min(topLevelDigests.size(), digest_tools::MAX_OVERVIEW_LINES));
            int index = 1;
            for (const auto* digest : topLevelDigests) {
                if (index > int(digest_tools::MAX_OVERVIEW_LINES)) {
                    break;
                }
                // the honest count: entity links of the text are not sources and do not show up in the card
                out += digest_tools::renderDigestLine(index++, *digest, Digests::classifySources(diary, all, *digest)) + "\n";
            }
            out += "</memory_digests>";
            if (topLevelDigests.size() > digest_tools::MAX_OVERVIEW_LINES) {
                const auto hidden = topLevelDigests.size() - digest_tools::MAX_OVERVIEW_LINES;
                out += "\n{} more digests of level {} are not shown."_format(hidden, topLevel);
            }
            co_return out;
        },
    };
}
