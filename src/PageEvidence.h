#pragma once

#include "PageView.h"

#include <functional>
#include <span>

namespace page_evidence {

struct Passage {
    AString note;
    int level = 0;
    AString text;
};

/** Reuses a coarse name search across pages. The immutable sources must outlive the index. */
class Index {
public:
    explicit Index(const page_view::Digests& sources);

    [[nodiscard]] AVector<Passage>
    select(const Pages::Page& subject, const AVector<Pages::Page>& pages, AStringView referenceBody = {}) const;

private:
    struct IndexedSource {
        std::reference_wrapper<const page_view::Source> source;
        AString foldedText;
    };

    AVector<IndexedSource> mSources;
    AMap<AString, std::size_t> mSourceByName;
};

/** Returns verbatim source passages with an explicit reference to the subject. */
[[nodiscard]] AVector<Passage>
select(const Pages::Page& subject, const AVector<Pages::Page>& pages, const page_view::Digests& sources, AStringView referenceBody = {});

/** Enumerates attributable passages from a caller's bounded set of source notes, before ranking. */
[[nodiscard]] AVector<Passage>
passagesFor(const Pages::Page& subject, const AVector<Pages::Page>& pages, std::span<const page_view::Source> sources);

}   // namespace page_evidence
