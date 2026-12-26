#pragma once

#include "PageView.h"

#include <span>

namespace page_evidence {

struct Passage {
    AString note;
    int level = 0;
    AString text;
};

/** Enumerates attributable passages from a caller's bounded set of source notes, before ranking. */
[[nodiscard]] AVector<Passage>
passagesFor(const Pages::Page& subject, const AVector<Pages::Page>& pages, std::span<const page_view::Source> sources);

}   // namespace page_evidence
