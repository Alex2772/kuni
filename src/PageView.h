#pragma once

#include <Diary.h>
#include <Digests.h>
#include <tools/page_common.h>
#include <Pages.h>
#include <util/page_sections.h>

#include <AUI/Common/AOptional.h>
#include <AUI/Common/AString.h>
#include <AUI/Common/AStringVector.h>
#include <AUI/Common/AVector.h>

#include <range/v3/view/take.hpp>

#include <algorithm>
#include <span>

/**
 * @brief A page as a view of the digest pyramid: verbatim lines of the top layers that name the subject.
 * @details
 * The builder is pure: it reads the digests and the existing pages and returns the page body; nothing is
 * written and no model is called. // Alex2772 (13 Dec 2026): a page is "та же самая суммаризация" as the
 * pyramid layers, keyed by a name, built on the top layer of digests — details are reached through
 * `## See also` and search, and the digests themselves are never rewritten by this code.
 */
namespace page_view {

/// The body budget: units are taken level by level until the body reaches this many codepoints.
constexpr std::size_t PAGE_VIEW_BODY_CODEPOINTS = 4'000;
/// At most this many digests of the level below the body's levels are listed under `## See also`.
constexpr std::size_t PAGE_VIEW_SEE_ALSO_DIGESTS_MAX = 15;
/// When no digest names the subject at the see-also level: at most this many entries naming it instead.
constexpr std::size_t PAGE_VIEW_SEE_ALSO_ENTRIES_MAX = 20;
/// The levels the body is built from, top down (a level-1 digest is a see-also source, never a unit).
constexpr int PAGE_VIEW_LEVELS[] = { 4, 3, 2 };

/**
 * @brief The subject a page is built about: the decided title and the validated aliases.
 */
struct Subject {
    AString title;
    AStringVector aliases;
};

/**
 * @brief A digest or a diary entry the page can be drawn from.
 * @details
 * Level 4/3/2/1 — a digest of that pyramid level (the body is built from levels 4, 3 and 2; level 1 and
 * entries serve the `## See also` section); level 0 — a diary entry.
 */
struct Source {
    AString note;    ///< the note name on disk, as links point at it (e.g. `digest-L4-0001 Тема`).
    int level = 0;   ///< the pyramid level; 0 for a diary entry.
    AString text;    ///< the body available for recall.
    AString revision;
    AStringVector links;   ///< digest source targets as stored in the vault.
};

/**
 * @brief The digests and the diary entries the builder may draw from. Read-only.
 */
struct Digests {
    AVector<Source> digests;   ///< every digest of the pyramid, any level.
    AVector<Source> entries;   ///< the diary entries, level 0.
};

/**
 * @brief The name folded the way the codebase folds names for matching: case, ё, a leading @, whitespace.
 */
inline AString foldName(AStringView name) { return Diary::foldedNoteName(page_tools::foldName(name)); }

/**
 * @brief Whole-word occurrences of the folded name in the folded text.
 * @details
 * The same discipline the title linkify and the mechanical check follow: a match stands between neighbours
 * that are not word codepoints (a letter, a digit, `_`, `@` — the Cyrillic block included), exact folded
 * spelling only.
 */
inline int countOccurrences(AStringView foldedText, AStringView foldedName) {
    if (foldedName.empty()) {
        return 0;
    }
    int count = 0;
    std::size_t pos = foldedText.find(foldedName);
    while (pos != AString::NPOS) {
        const auto end = pos + foldedName.size();
        const bool left_ok = pos == 0 || !page_tools::isWordCodepoint(page_tools::codepointBefore(foldedText, pos));
        const bool right_ok =
            end >= foldedText.size() || !page_tools::isWordCodepoint(page_tools::decodeCodepoint(foldedText, end));
        if (left_ok && right_ok) {
            ++count;
        }
        pos = foldedText.find(foldedName, end);
    }
    return count;
}

/**
 * @brief The subject's names, folded and deduplicated.
 */
inline AVector<AString> subjectFolds(const Subject& subject) {
    AVector<AString> folds;
    auto add = [&](const AString& name) {
        const auto f = foldName(name);
        if (!f.empty() && !folds.contains(f)) {
            folds << f;
        }
    };
    add(subject.title);
    for (const auto& alias : subject.aliases) {
        add(alias);
    }
    return folds;
}

/// True when the folded text names the subject: any of its names, whole words.
inline bool namesSubject(AStringView foldedText, const AVector<AString>& folds) {
    for (const auto& f : folds) {
        if (countOccurrences(foldedText, f) > 0) {
            return true;
        }
    }
    return false;
}

/// Total whole-word mentions of the subject's names in the folded text.
inline int subjectMentions(AStringView foldedText, const AVector<AString>& folds) {
    int count = 0;
    for (const auto& f : folds) {
        count += countOccurrences(foldedText, f);
    }
    return count;
}

namespace {

/// The units of a digest: its bullet lines, or — when the digest is prose — its sentences.
AVector<AString> unitsOf(AStringView text) {
    AVector<AString> units;
    bool any_bullet = false;
    for (const auto& line : AStringView(text).split('\n')) {
        auto trimmed = line.trim();
        if (trimmed.startsWith("- ") || trimmed.startsWith("* ")) {
            any_bullet = true;
            units << trimmed;
        }
    }
    if (any_bullet) {
        return units;   // the bullets are the units
    }
    // prose: the sentences are the units (. ! ? are ASCII, so byte-wise splitting is safe)
    const auto bytes = text.bytes();
    std::size_t start = 0;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        const auto c = bytes[i];
        if (c != '.' && c != '!' && c != '?') {
            continue;
        }
        if (i + 1 < bytes.size() && bytes[i + 1] != ' ' && bytes[i + 1] != '\n') {
            continue;   // an abbreviation's dot, not a sentence end
        }
        // Alex2772 (13 Dec 2026): the AString is copied first on purpose - trim() returns a view, and a
        // view into a temporary AString dangles the moment the temporary dies.
        AString sentence = AString(bytes.data() + start, i + 1 - start).trim();
        if (!sentence.empty()) {
            units << sentence;
        }
        start = i + 1;
    }
    if (start < bytes.size()) {
        // Alex2772 (13 Dec 2026): owned AString, like the loop above - trim() yields a view into the temporary
        AString sentence = AString(bytes.data() + start, bytes.size() - start).trim();
        if (!sentence.empty()) {
            units << sentence;
        }
    }
    return units;
}

}   // namespace

/**
 * @brief Builds the page body for the subject: verbatim units of the top digest layers that name the
 *       subject, then `## See also`, then the counts line.
 * @details
 * Units are taken level by level, 4 → 3 → 2, until the body reaches {@link PAGE_VIEW_BODY_CODEPOINTS} or
 * all three levels are used; a unit is a bullet of a digest or, for a prose digest, a sentence, and it
 * belongs to the subject when it names the subject — the title or an alias, whole words, folded. Each unit
 * goes in verbatim as a bullet followed in parentheses by a link to the digest it came from.
 *
 * `## See also` lists the digests of the level below the lowest level the body used, naming the subject,
 * the most mentions first, at most {@link PAGE_VIEW_SEE_ALSO_DIGESTS_MAX}; when no digest names the
 * subject there, the entries naming it instead, at most {@link PAGE_VIEW_SEE_ALSO_ENTRIES_MAX}; then the
 * pages of the people named in the body, each once (a page does not link itself); the last line carries
 * the counts — digests per level and entries naming the subject.
 *
 * If the upper layers contain no usable units, a sourced prose introduction comes from a level-1 digest
 * or an original entry. The references still follow the text.
 */
struct Overview {
    AString body;
    int lowestLevel = 0;
};

inline Overview overview(const Subject& subject,
                         const Digests& sources,
                         std::size_t bodyBudget = PAGE_VIEW_BODY_CODEPOINTS,
                         std::span<const AString> foldedDigests = {}, bool fillMissingIntroduction = true) {
    const auto folds = subjectFolds(subject);
    Overview result;
    auto& body = result.body;
    std::size_t body_cp = 0;   // the body budget is counted in codepoints
    const auto appendSource = [&](const Source& source, bool prose, std::size_t budget) {
        for (auto line : unitsOf(source.text)) {
            const bool bullet = line.startsWith("- ") || line.startsWith("* ");
            const auto proseUnit = AStringView(line).substr(bullet ? 2 : 0);
            if (!page_sections::isProse(proseUnit) || !namesSubject(foldName(proseUnit), folds)) {
                continue;
            }
            if (prose) {
                if (bullet) {
                    line = AString(proseUnit);
                }
            } else if (!bullet) {
                line = "- " + line;
            }
            line += " ([[" + source.note + "]])";
            const auto line_cp = page_tools::lengthInCodepoints(line) + 1;
            if (body_cp + line_cp > budget) {
                if (!body.empty()) {
                    return false;
                }
                continue;
            }
            body += (body.empty() ? "" : prose ? "\n\n" : "\n") + line;
            body_cp += line_cp + (prose ? 1 : 0);
            result.lowestLevel = source.level;
        }
        return true;
    };
    for (const auto level : PAGE_VIEW_LEVELS) {
        for (std::size_t i = 0; i < sources.digests.size(); ++i) {
            const auto& digest = sources.digests[i];
            if (digest.level != level || (!foldedDigests.empty() && !namesSubject(foldedDigests[i], folds))) {
                continue;
            }
            if (!appendSource(digest, false, bodyBudget)) {
                return result;
            }
        }
    }
    if (!body.empty() || !fillMissingIntroduction) {
        return result;
    }
    const auto introBudget = std::min(bodyBudget, page_sections::INTRODUCTION_CODEPOINTS);
    for (const auto& digest : sources.digests) {
        if (digest.level == 1 && namesSubject(foldName(digest.text), folds)) {
            appendSource(digest, true, introBudget);
            if (!body.empty()) {
                return result;
            }
        }
    }
    for (const auto& entry : sources.entries) {
        if (namesSubject(foldName(entry.text), folds)) {
            appendSource(entry, true, introBudget);
            if (!body.empty()) {
                break;
            }
        }
    }
    return result;
}

inline AString buildWithOverview(const Subject& subject,
                                 const AVector<Pages::Page>& pages,
                                 const Digests& digests,
                                 Overview contents) {
    const auto folds = subjectFolds(subject);
    auto body = std::move(contents.body);
    if (body.empty()) {
        return {};
    }
    const auto lowest_used = contents.lowestLevel;
    // the see-also level: one below the lowest level the body used; level 1 when nothing was used
    const auto see_level = lowest_used > 1 ? lowest_used - 1 : 1;
    AString out = body + "\n\n## See also\n";
    AVector<std::pair<AString, int>> see_digests;
    for (const auto& digest : digests.digests) {
        if (digest.level != see_level) {
            continue;
        }
        const auto folded_text = foldName(digest.text);
        const auto mentions = subjectMentions(folded_text, folds);
        if (mentions >= 1) {
            see_digests << std::pair { digest.note, mentions };
        }
    }
    std::sort(see_digests.begin(), see_digests.end(), [](const auto& a, const auto& b) {
        if (a.second != b.second) {
            return a.second > b.second;
        }
        return foldName(a.first) < foldName(b.first);
    });
    if (see_digests.empty()) {
        // no digest at the see-also level names the subject: the entries naming it instead
        AVector<std::pair<AString, int>> see_entries;
        for (const auto& entry : digests.entries) {
            const auto folded_text = foldName(entry.text);
            const auto mentions = subjectMentions(folded_text, folds);
            if (mentions >= 1) {
                see_entries << std::pair { entry.note, mentions };
            }
        }
        std::sort(see_entries.begin(), see_entries.end(), [](const auto& a, const auto& b) {
            if (a.second != b.second) {
                return a.second > b.second;
            }
            return foldName(a.first) < foldName(b.first);
        });
        for (const auto& [note, mentions] : see_entries | ranges::view::take(PAGE_VIEW_SEE_ALSO_ENTRIES_MAX)) {
            out += "- [[" + note + "]]\n";
        }
    } else {
        for (const auto& [note, mentions] : see_digests | ranges::view::take(PAGE_VIEW_SEE_ALSO_DIGESTS_MAX)) {
            out += "- [[" + note + "]]\n";
        }
    }

    // the pages of the people named in the body, each once; a page does not link itself
    const auto folded_out = foldName(out);
    for (const auto& page : pages) {
        const auto page_fold = foldName(page.title);
        if (page_fold == foldName(subject.title)) {
            continue;   // a page does not link itself
        }
        bool named = countOccurrences(folded_out, page_fold) > 0;
        if (!named) {
            for (const auto& alias : page.aliases) {
                if (countOccurrences(folded_out, foldName(alias)) > 0) {
                    named = true;
                    break;
                }
            }
        }
        if (named) {
            out += "- [[" + page.title + "]]\n";
        }
    }

    // the last line: the counts — digests per level and entries naming the subject
    int l4 = 0, l3 = 0, l2 = 0, l1 = 0, entry_count = 0;
    for (const auto& digest : digests.digests) {
        const auto folded_text = foldName(digest.text);
        if (!namesSubject(folded_text, folds)) {
            continue;
        }
        if (digest.level == 4)
            ++l4;
        else if (digest.level == 3)
            ++l3;
        else if (digest.level == 2)
            ++l2;
        else if (digest.level == 1)
            ++l1;
    }
    for (const auto& entry : digests.entries) {
        if (namesSubject(foldName(entry.text), folds)) {
            ++entry_count;
        }
    }
    out += "Дайджесты по уровням: L4 " + AString::number(l4) + ", L3 " + AString::number(l3) + ", L2 " +
           AString::number(l2) + ", L1 " + AString::number(l1) + "; записей: " + AString::number(entry_count);
    return out;
}

inline AString build(const Subject& subject, const AVector<Pages::Page>& pages, const Digests& digests) {
    return buildWithOverview(subject, pages, digests, overview(subject, digests));
}

}   // namespace page_view
