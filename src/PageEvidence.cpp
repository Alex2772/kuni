#include "PageEvidence.h"

#include "util/frontmatter.h"

#include <array>
#include <functional>

namespace page_evidence {
namespace {

constexpr std::size_t MIN_PASSAGE_CODEPOINTS = 16;
constexpr std::size_t MAX_PASSAGE_CODEPOINTS = 285;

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

struct AnchoredPassage {
    Passage passage;
    bool linked = false;
};

void collectPassages(
    const page_view::Source& source,
    const SubjectNames& names,
    AVector<AnchoredPassage>& result) {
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

        seen << verbatim;
        result << AnchoredPassage {
            .passage = { .note = source.note, .level = source.level, .text = AString(verbatim) },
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
}

}   // namespace

AVector<Passage>
passagesFor(const Pages::Page& subject, const AVector<Pages::Page>& pages, std::span<const page_view::Source> sources) {
    const auto names = namesFor(subject, pages);
    AVector<AnchoredPassage> anchored;
    for (const auto& source : sources) {
        collectPassages(source, names, anchored);
    }
    AVector<Passage> result;
    result.reserve(anchored.size());
    for (auto& passage : anchored) {
        result << std::move(passage.passage);
    }
    return result;
}

}   // namespace page_evidence
