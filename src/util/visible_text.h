#pragma once

#include <AUI/Common/AString.h>

#include <string_view>

namespace util {

/**
 * @brief Text with the `[[wikilinks]]` replaced by their visible part: `[[target|alias]]` reads as `alias`,
 *        `[[target]]` as `target`; everything else stays verbatim.
 * @details
 * A link is a reference to a page, not part of what a reader sees. This is the one rule for "the text as a reader
 * sees it", shared by everything that embeds a note (entries, digests) and by the digest titles: the embedding
 * input is the visible text, so adding links to a note never invalidates its stored vector and a linkified old
 * note needs no re-embedding. The digest builder applies the same rule (`pyramid_build.strip_links`).
 */
inline AString visibleText(AStringView text) {
    AString result;
    const auto bytes = text.bytes();
    std::size_t copied = 0;
    for (auto pos = bytes.find("[["); pos != std::string_view::npos;) {
        const auto end = bytes.find("]]", pos + 2);
        if (end == std::string_view::npos) {
            break;
        }
        const auto inner = bytes.substr(pos + 2, end - pos - 2);
        const auto bar = inner.find('|');
        const auto target = bar == std::string_view::npos ? inner : inner.substr(0, bar);
        const auto alias = bar == std::string_view::npos ? inner : inner.substr(bar + 1);
        result += AString(bytes.substr(copied, pos - copied));
        result += AString(alias.empty() ? target : alias);
        copied = end + 2;
        pos = bytes.find("[[", copied);
    }
    return result + AString(bytes.substr(copied));
}

}   // namespace util
