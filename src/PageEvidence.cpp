#include "PageEvidence.h"

#include "util/frontmatter.h"

#include <array>
#include <functional>
#include <tuple>

namespace page_evidence {
namespace {

constexpr std::size_t MAX_PASSAGES = 36;
constexpr std::size_t LINKED_PASSAGES = 13;
constexpr std::size_t MIN_PASSAGE_CODEPOINTS = 16;
constexpr std::size_t MAX_PASSAGE_CODEPOINTS = 285;
constexpr std::size_t MAX_SCOPED_NOTES = 256;
constexpr std::size_t MAX_CHILDREN_PER_NOTE = 24;
constexpr std::size_t MAX_SCOPE_DEPTH = 2;
constexpr std::array SOURCE_WEIGHTS { 4u, 3u, 1u, 1u, 1u };

struct SubjectNames {
    ASet<AString> plain;
    ASet<AString> canonical;
};

bool samePage(const Pages::Page& a, const Pages::Page& b) {
    if (&a == &b) {
        return true;
    }
    if (!a.fileName.empty() && !b.fileName.empty()) {
        return a.fileName == b.fileName && a.id() == b.id();
    }
    return a.title == b.title && a.id() == b.id() && a.aliases == b.aliases;
}

SubjectNames namesFor(const Pages::Page& subject, const AVector<Pages::Page>& pages) {
    SubjectNames names;
    const auto addPlain = [&](AStringView name) {
        auto folded = page_view::foldName(name);
        if (!folded.empty() && !std::ranges::all_of(folded.bytes(), [](char c) { return c >= '0' && c <= '9'; })) {
            names.plain << std::move(folded);
        }
    };
    addPlain(subject.title);
    for (const auto& alias : subject.aliases) {
        addPlain(alias);
    }
    for (const auto& spelling : { std::cref(subject.title), std::cref(subject.fileName) }) {
        auto folded = Diary::foldedNoteName(spelling.get());
        if (!folded.empty()) {
            names.canonical << std::move(folded);
        }
    }

    for (const auto& other : pages) {
        if (samePage(subject, other)) {
            continue;
        }
        names.plain.erase(page_view::foldName(other.title));
        names.plain.erase(page_view::foldName(other.fileName));
        names.canonical.erase(Diary::foldedNoteName(other.title));
        names.canonical.erase(Diary::foldedNoteName(other.fileName));
        for (const auto& alias : other.aliases) {
            names.plain.erase(page_view::foldName(alias));
        }
    }
    return names;
}

bool namesSubject(AStringView plainText, const ASet<AString>& names) {
    const auto folded = Diary::foldedNoteName(plainText);
    for (const auto& name : names) {
        for (auto position = folded.find(name); position != AString::NPOS; position = folded.find(name, position + name.size())) {
            auto left = position;
            if (left > 0 && folded[left - 1] == '@') {
                --left;
            }
            const auto right = position + name.size();
            if (!page_tools::isWordCodepoint(page_tools::codepointBefore(folded, left)) &&
                !page_tools::isWordCodepoint(page_tools::decodeCodepoint(folded, right))) {
                return true;
            }
        }
    }
    return false;
}

bool linksSubject(AStringView target, const ASet<AString>& canonical) {
    target = target.substr(0, target.find_first_of("|#")).trim();
    if (target.startsWith("pages/")) {
        target.remove_prefix(6);
    }
    if (target.endsWith(".md")) {
        target.remove_suffix(3);
    }
    return canonical.contains(Diary::foldedNoteName(target));
}

/** Wiki labels belong to the linked page. Only words outside link markup can be independent name matches. */
struct LineAnchor {
    AString plain;
    bool linked = false;
};

LineAnchor lineAnchor(AStringView line, const ASet<AString>& canonical) {
    LineAnchor anchor;
    std::size_t copied = 0;
    for (auto opening = line.find("[["); opening != AStringView::NPOS; opening = line.find("[[", copied)) {
        const auto closing = line.find("]]", opening + 2);
        anchor.plain += AString(line.substr(copied, opening - copied));
        if (closing == AStringView::NPOS) {
            return anchor;
        }
        const auto target = line.substr(opening + 2, closing - opening - 2);
        if (opening == 0 || line[opening - 1] != '!') {
            anchor.linked |= linksSubject(target, canonical);
        }
        anchor.plain += '\x01';
        copied = closing + 2;
    }
    anchor.plain += AString(line.substr(copied));
    return anchor;
}

bool navigationHeading(AStringView heading) {
    const auto folded = Diary::foldedNoteName(heading.trimRight(":# "));
    static constexpr std::array<AStringView, 13> NAVIGATION = {
        "sources",           "see also",  "references", "related", "metadata",           "contents",
        "table of contents", "источники", "см. также",  "ссылки",  "тематические связи", "метаданные",
        "оглавление",
    };
    return std::ranges::find(NAVIGATION, AStringView(folded)) != NAVIGATION.end();
}

struct RankedPassage {
    Passage passage;
    std::size_t positionInSource = 0;
    std::size_t sourceInLevel = 0;
    std::size_t depth = 0;
    bool linked = false;
};

void collectPassages(
    const page_view::Source& source,
    const SubjectNames& names,
    AStringView overview,
    std::size_t sourceInLevel,
    std::size_t depth,
    AVector<RankedPassage>& result) {
    auto text = AStringView(source.text);
    if (const auto frontmatter = util::findFrontmatter(text)) {
        text = frontmatter->body;
    }

    const auto begin = result.size();
    ASet<AStringView> seen;
    const auto collect = [&](AStringView verbatim) {
        const auto length = page_tools::lengthInCodepoints(verbatim);
        if (length < MIN_PASSAGE_CODEPOINTS || length > MAX_PASSAGE_CODEPOINTS || seen.contains(verbatim)) {
            return false;
        }
        const auto anchor = lineAnchor(verbatim, names.canonical);
        if (!anchor.linked && !namesSubject(anchor.plain, names.plain)) {
            return false;
        }
        if (anchor.linked && page_tools::nameWords(Diary::foldedNoteName(anchor.plain)).empty()) {
            return false;   // link-only navigation rows carry no evidence of their own
        }
        if (!overview.empty() && overview.contains(Diary::foldedNoteName(verbatim))) {
            return false;
        }

        seen << verbatim;
        result << RankedPassage {
            .passage = { .note = source.note, .level = source.level, .text = AString(verbatim) },
            .sourceInLevel = sourceInLevel,
            .depth = depth,
            .linked = anchor.linked
        };
        return true;
    };

    std::size_t navigationLevel = 0;
    AStringView fence;
    while (!text.empty()) {
        const auto eol = text.find('\n');
        auto line = text.substr(0, eol).trim();
        text.remove_prefix(eol == AStringView::NPOS ? text.size() : eol + 1);
        if (!fence.empty()) {
            if (line.startsWith(fence)) {
                fence = {};
            }
            continue;
        }
        if (line.startsWith("```") || line.startsWith("~~~")) {
            fence = line.substr(0, 3);
            continue;
        }

        const auto headingLevel = std::min(line.find_first_not_of('#'), line.size());
        if (headingLevel > 0 && headingLevel <= 6 && AStringView(line.substr(headingLevel)).startsWith(' ')) {
            if (navigationLevel != 0 && headingLevel <= navigationLevel) {
                navigationLevel = 0;
            }
            line = line.substr(headingLevel).trim();
            if (navigationHeading(line) && navigationLevel == 0) {
                navigationLevel = headingLevel;
            }
        }
        if (line.empty() || navigationLevel != 0) {
            continue;
        }
        if (line.startsWith("- ") || line.startsWith("* ") || line.startsWith("+ ")) {
            line = line.substr(2).trim();
        }

        if (page_tools::lengthInCodepoints(line) <= MAX_PASSAGE_CODEPOINTS) {
            collect(line);
            continue;
        }

        AVector<std::size_t> sentenceEnds { 0 };
        for (std::size_t i = 0; i < line.size(); ++i) {
            if (line[i] == '[' && line.substr(i).startsWith("[[")) {
                const auto closing = line.find("]]", i + 2);
                if (closing != AStringView::NPOS) {
                    i = closing + 1;
                    continue;
                }
            }
            if (AStringView(".!?").find(line[i]) == AStringView::NPOS) {
                continue;
            }
            if (i + 1 == line.size() || util::isSpaceAscii(line[i + 1])) {
                sentenceEnds << i + 1;
            }
        }
        if (sentenceEnds.last() != line.size()) {
            sentenceEnds << line.size();
        }
        for (std::size_t i = 0; i + 1 < sentenceEnds.size(); ++i) {
            const auto start = sentenceEnds[i];
            if (i + 2 < sentenceEnds.size() && collect(line.substr(start, sentenceEnds[i + 2] - start).trim())) {
                ++i;
                continue;
            }
            collect(line.substr(start, sentenceEnds[i + 1] - start).trim());
        }
    }

    const auto sourceBegin = result.begin() + static_cast<std::ptrdiff_t>(begin);
    std::ranges::stable_sort(std::ranges::subrange(sourceBegin, result.end()), [](const auto& a, const auto& b) {
        return a.linked > b.linked;
    });
    for (std::size_t i = begin; i < result.size(); ++i) {
        result[i].positionInSource = i - begin;
    }
}

AString sourceKey(AStringView name) {
    const auto folded = Diary::foldedNoteName(name);
    auto key = AStringView(folded);
    if (key.startsWith("digests/")) {
        key.remove_prefix(AStringView("digests/").size());
    }
    if (key.endsWith(".md")) {
        key.remove_suffix(AStringView(".md").size());
    }
    return AString(key);
}

void rank(AVector<RankedPassage>& candidates) {
    // Visit other notes before reading a second excerpt from the same note.
    std::ranges::stable_sort(candidates, {}, [](const RankedPassage& candidate) {
        const auto level = static_cast<std::size_t>(candidate.passage.level);
        return std::tuple {
            candidate.positionInSource,
            candidate.sourceInLevel / SOURCE_WEIGHTS[level] + candidate.depth,
            !candidate.linked,
            candidate.depth,
            level,
            candidate.sourceInLevel
        };
    });
}

}   // namespace

Index::Index(const page_view::Digests& sources) {
    mSources.reserve(sources.entries.size() + sources.digests.size());
    const auto add = [&](const page_view::Source& source) {
        if (!source.note.empty() && !source.text.empty() && source.level >= 0 &&
            static_cast<std::size_t>(source.level) < SOURCE_WEIGHTS.size()) {
            const auto key = sourceKey(source.note);
            mSourceByName.emplace(key, mSources.size());
            if (key.startsWith("digest-l")) {
                mSourceByName.emplace(AString(AStringView(key).substr(0, key.find(' '))), mSources.size());
            }
            mSources << IndexedSource { .source = std::cref(source), .foldedText = Diary::foldedNoteName(source.text) };
        }
    };
    std::ranges::for_each(sources.entries, add);
    std::ranges::for_each(sources.digests, add);
}

AVector<Passage>
Index::select(const Pages::Page& subject, const AVector<Pages::Page>& pages, AStringView referenceBody) const {
    const auto names = namesFor(subject, pages);
    const auto overview = Diary::foldedNoteName(subject.note);

    struct ScopeNote {
        std::size_t index;
        std::size_t depth;
    };
    AVector<ScopeNote> scope;
    ASet<std::size_t> visited;
    const auto visit = [&](AStringView link, std::size_t depth, int maxLevel) {
        const auto it = mSourceByName.find(sourceKey(link));
        if (it == mSourceByName.end() || mSources[it->second].source.get().level > maxLevel ||
            scope.size() == MAX_SCOPED_NOTES || !visited.insert(it->second).second) {
            return false;
        }
        scope << ScopeNote { .index = it->second, .depth = depth };
        return true;
    };
    for (const auto& target : Diary::foldedLinkTargets(referenceBody.empty() ? AStringView(subject.note) : referenceBody)) {
        visit(target, 0, static_cast<int>(SOURCE_WEIGHTS.size() - 1));
    }
    for (std::size_t i = 0; i < scope.size() && scope[i].depth < MAX_SCOPE_DEPTH; ++i) {
        const auto& source = mSources[scope[i].index].source.get();
        std::size_t children = 0;
        const auto childDepth = scope[i].depth + 1;
        for (const auto& link : source.links) {
            if (visit(link, childDepth, source.level - 1) && ++children == MAX_CHILDREN_PER_NOTE) {
                break;
            }
        }
    }

    using SourceOrder = std::array<std::size_t, SOURCE_WEIGHTS.size()>;
    const auto add = [&](std::size_t index, std::size_t depth, SourceOrder& order, AVector<RankedPassage>& candidates) {
        const auto& entry = mSources[index];
        const auto contains = [&](const AString& folded) { return entry.foldedText.contains(folded); };
        if (!std::ranges::any_of(names.plain, contains) && !std::ranges::any_of(names.canonical, contains)) {
            return;
        }
        const auto& source = entry.source.get();
        const auto previousSize = candidates.size();
        auto& nextSource = order[static_cast<std::size_t>(source.level)];
        collectPassages(source, names, overview, nextSource, depth, candidates);
        nextSource += candidates.size() != previousSize;
    };

    AVector<RankedPassage> scoped;
    std::array<SourceOrder, MAX_SCOPE_DEPTH + 1> scopedOrder {};
    for (const auto& [index, depth] : scope) {
        add(index, depth, scopedOrder[depth], scoped);
    }
    rank(scoped);

    AVector<RankedPassage> global;
    SourceOrder globalOrder {};
    for (std::size_t i = 0; i < mSources.size(); ++i) {
        const auto index = scope.empty() ? i : mSources.size() - i - 1;
        const auto level = static_cast<std::size_t>(mSources[index].source.get().level);
        if (!visited.contains(index) && globalOrder[level] < MAX_PASSAGES) {
            add(index, 0, globalOrder, global);
        }
    }
    rank(global);

    ASet<AString> seen;
    AVector<Passage> selected;
    const auto append = [&](const AVector<RankedPassage>& candidates, std::size_t limit, auto accept) {
        for (const auto& candidate : candidates) {
            if (selected.size() >= limit) {
                break;
            }
            if (accept(candidate) && seen.insert(candidate.passage.text).second) {
                selected << candidate.passage;
            }
        }
    };
    const auto any = [](const RankedPassage&) { return true; };
    if (scoped.empty()) {
        append(global, MAX_PASSAGES, any);
        return selected;
    }

    // Keep the evidence packet small when the page already identifies its own branch.
    const auto raw = [](const RankedPassage& passage) { return passage.passage.level == 0; };
    const auto digest = [&](const RankedPassage& passage) { return !raw(passage); };
    append(scoped, 8, raw);
    append(global, selected.size() + 2, raw);
    append(scoped, selected.size() + 3, digest);
    append(global, LINKED_PASSAGES, digest);
    append(scoped, LINKED_PASSAGES, any);
    append(global, LINKED_PASSAGES, any);
    return selected;
}

AVector<Passage>
select(const Pages::Page& subject, const AVector<Pages::Page>& pages, const page_view::Digests& sources, AStringView referenceBody) {
    return Index(sources).select(subject, pages, referenceBody);
}

AVector<Passage>
passagesFor(const Pages::Page& subject, const AVector<Pages::Page>& pages, std::span<const page_view::Source> sources) {
    const auto names = namesFor(subject, pages);
    AVector<RankedPassage> ranked;
    for (const auto& source : sources) {
        collectPassages(source, names, {}, 0, 0, ranked);
    }
    AVector<Passage> result;
    result.reserve(ranked.size());
    for (auto& passage : ranked) {
        result << std::move(passage.passage);
    }
    return result;
}

}   // namespace page_evidence
