#pragma once

#include <AUI/Common/AString.h>

namespace page_sections {

inline constexpr AStringView DETAILS = "## Details\n";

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
