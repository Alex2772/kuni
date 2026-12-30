#pragma once

#include <AUI/Common/AString.h>

namespace page_sections {

inline constexpr AStringView DETAILS = "## Details\n";
inline constexpr std::size_t INTRODUCTION_CODEPOINTS = 1'000;

/** Prose can contain wikilinks. A list of references by itself is not prose. */
inline bool isProse(AStringView paragraph) {
    auto text = paragraph.trim();
    if (text.startsWith('#') || text.startsWith('>') || text.startsWith("- ") || text.startsWith("* ") ||
        text.startsWith("+ ") || text.startsWith("```") || text.startsWith("~~~")) {
        return false;
    }
    while (text.startsWith("[[")) {
        const auto end = text.find("]]", 2);
        if (end == AStringView::NPOS) {
            return false;
        }
        text = text.substr(end + 2).trimLeft(" \t\r\n,;.");
    }
    return !text.empty();
}

/** Present generated details before the overview when the model reads or excerpts the page. */
inline AString forRecall(AStringView note) {
    const auto heading = note.find(DETAILS);
    if (heading == AStringView::NPOS || heading == 0 || note[heading - 1] != '\n') {
        return AString(note);
    }
    const auto footer = note.find("\n## See also\n", heading + DETAILS.size());
    if (footer == AStringView::NPOS) {
        return AString(note);
    }
    return AString(note.substr(heading, footer - heading).trim()) + "\n\n" +
           note.substr(0, heading).trim() + "\n" + note.substr(footer);
}

}   // namespace page_sections
