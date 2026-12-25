#pragma once

#include <Digests.h>

#include "entry_common.h"

// Alex2772 (10 Dec 2026):
// The digest pyramid exists to load a brief overview of the whole memory without flooding the
// context: the top level fits into a handful of lines, each level below is opened on demand. The
// digests are a rebuildable cache over the raw entries, produced by the offline indexer; the
// behaviour guidance lives in the tool descriptions, not in prompts. These helpers are shared by
// the digest_* tools (#diary_overview, #diary_read) and by #diary_search, which lists the
// digests closest to the query.

namespace digest_tools {

constexpr std::size_t LINE_EXCERPT_CODEPOINTS = 120;
constexpr std::size_t MAX_OVERVIEW_LINES = 50;

/**
 * @brief The first line of the digest text, cut to the card width.
 */
inline AString firstLineOf(const Digests::Digest& digest) {
    auto lines = digest.text.split('\n');
    if (lines.empty()) {
        return {};
    }
    return entry_tools::excerpt(lines.first(), LINE_EXCERPT_CODEPOINTS);
}

/**
 * @brief The one-line card of a digest: id, level, number of sources, title and the first line of the text. No
 *       trailing newline: callers append one (and may append a pointer to the tool that opens the digest).
 * @details
 * The same fields everywhere a digest is listed (#diary_overview, #diary_search), so the model
 * meets one uniform format. `sources` counts what {@link Digests::classifySources} classified as sources — entry,
 * digest and missing ones; the entity links of the text are not sources and do not count.
 */
inline AString
renderDigestLine(const Diary& diary, int index, const Digests::Digest& digest, const AVector<Digests::Source>& sources,
                 bool includeContent = true) {
    auto out = "[{}] id={} level={} sources={} title=\"{}\""_format(
        index, digest.id, digest.level, sources.size(), diary.digestTitleForModel(digest));
    if (includeContent) {
        const auto& updates = diary.memoryUpdates().digests;
        if (auto it = updates.find(digest.id); it != updates.end()) {
            out += "\n" + AString(memory_updates::render(it->second).trim());
        } else {
            out += " | " + firstLineOf(digest);
        }
    }
    return out;
}

}   // namespace digest_tools
