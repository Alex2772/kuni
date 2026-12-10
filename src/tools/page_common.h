#pragma once

#include <Diary.h>
#include <Pages.h>

#include <AUI/Common/ASet.h>

#include <algorithm>
#include <range/v3/range/conversion.hpp>
#include <range/v3/view/filter.hpp>
#include <range/v3/view/take.hpp>

#include "entry_common.h"
#include "util/frontmatter.h"

// Alex2772 (10 Dec 2026):
// Pages are her working notes about people, chats and topics (one mechanism for all: no fixed entity
// types). They are written only by the mandatory dump response; these helpers are shared by the
// page_* tools (#page_find, #page_read) and by the open-chat injection.

namespace page_tools {

constexpr std::size_t MAX_ATTACHED_SHOWN = 30;
constexpr std::size_t ATTACHED_EXCERPT_CODEPOINTS = 160;
constexpr std::size_t CARD_EXCERPT_CODEPOINTS = 120;

/**
 * @brief Normalizes a name for by-name page matching: case-folded (ASCII and Cyrillic), one leading '@' ignored.
 */
inline AString foldName(AStringView name) {
    auto trimmed = AString(name.trim());
    if (trimmed.startsWith('@')) {
        trimmed = AString(AStringView(trimmed).substr(1));
    }
    return entry_tools::foldCase(trimmed);
}

/**
 * @brief Words of a case-folded name that a query may name it by: runs of letters and digits (any alphabet) of at
 *        least three bytes.
 * @details
 * "лиса-хитрюга" and "Лиса Хитрюга" are the same name spelled differently; their words "лиса" and "хитрюга" are what they share.
 */
inline AVector<AString> nameWords(AStringView foldedName) {
    constexpr auto isWordByte = [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return byte >= 0x80 || (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9');
    };
    constexpr std::size_t MIN_WORD_BYTES = 3;

    AVector<AString> words;
    std::size_t start = AStringView::NPOS;
    for (std::size_t i = 0; i <= foldedName.length(); ++i) {
        if (i < foldedName.length() && isWordByte(foldedName[i])) {
            if (start == AStringView::NPOS) {
                start = i;
            }
        } else if (start != AStringView::NPOS) {
            if (i - start >= MIN_WORD_BYTES) {
                words << AString(foldedName.substr(start, i - start));
            }
            start = AStringView::NPOS;
        }
    }
    return words;
}

/**
 * @brief True when the query names the page.
 * @details
 * A page is rarely asked for the way its title is spelled: "лиса-хитрюга" against "Лиса Хитрюга", "кто такая сестра Белки"
 * against an alias "сестра Белки". The query names the page when it contains the title or an alias, when the
 * title or an alias contains the whole query, or when they share a word.
 */
inline bool matchesByQuery(const Pages::Page& page, AStringView query) {
    const auto foldedQuery = entry_tools::foldCase(AString(query.trim()));
    if (foldedQuery.empty()) {
        return false;
    }
    const auto queryWords = nameWords(foldedQuery);
    const auto isNamed = [&](AStringView name) {
        const auto foldedName = entry_tools::foldCase(name);
        if (foldedName.empty()) {
            return false;
        }
        if (foldedName.contains(foldedQuery) || foldedQuery.contains(foldedName)) {
            return true;
        }
        for (const auto& word : nameWords(foldedName)) {
            if (queryWords.contains(word)) {
                return true;
            }
        }
        return false;
    };
    if (isNamed(page.title)) {
        return true;
    }
    for (const auto& alias : page.aliases) {
        if (isNamed(alias)) {
            return true;
        }
    }
    return false;
}

/**
 * @brief The pages a query names, at most `limit`, in the order of the pages folder.
 */
inline AVector<Pages::Page> pagesNamedBy(const AVector<Pages::Page>& pages, AStringView query, std::size_t limit) {
    return pages | ranges::views::filter([&](const Pages::Page& page) { return matchesByQuery(page, query); })
           | ranges::view::take(limit) | ranges::to<AVector<Pages::Page>>;
}

/**
 * @brief True when the page matches the given chat title or @username by name.
 * @details
 * By-name matching is for pages without a numeric identity; names are aliases and may be spoofed, which is why
 * numeric ids always take precedence (see the spoofing guard in llmui::formatOpenChatPages).
 */
inline bool matchesByName(const Pages::Page& page, AStringView chatTitle) {
    const auto folded = foldName(chatTitle);
    if (folded.empty()) {
        return false;
    }
    if (foldName(page.title) == folded) {
        return true;
    }
    for (const auto& alias : page.aliases) {
        if (foldName(alias) == folded) {
            return true;
        }
    }
    return false;
}

/**
 * @brief Looks up a page by its exact title, then by an alias, then by file name (case-insensitive, Cyrillic
 * included).
 */
inline AOptional<Pages::Page> findPage(const Pages& pages, AStringView title) {
    const auto folded = entry_tools::foldCase(title);
    AOptional<Pages::Page> byAlias;
    AOptional<Pages::Page> byFile;
    for (const auto& page : pages.list()) {
        if (entry_tools::foldCase(page.title) == folded) {
            return page;
        }
        for (const auto& alias : page.aliases) {
            if (!byAlias && entry_tools::foldCase(alias) == folded) {
                byAlias = page;
            }
        }
        if (!byFile && page.fileName == title) {
            byFile = page;
        }
    }
    if (byAlias) {
        return byAlias;
    }
    return byFile;
}

/**
 * @brief An entry attached to a page.
 */
struct AttachedEntry {
    const Diary::EntryEx* entry;

    /**
     * @brief True when the entry is attached via the validated `users` ids; false when it merely mentions the page
     * title or an alias (the old, name-based attachment).
     */
    bool byId;
};

/**
 * @brief Entries attached to the page: by id first, then by mention, newest first within each group.
 * @details
 * An entry attached both ways is listed once, in the by-id group. "Newest first" compares the entry ids (they grow
 * with time, as unix seconds).
 */
inline AVector<AttachedEntry> attachedEntries(const std::list<Diary::EntryEx>& entries, const Pages::Page& page) {
    const auto foldedTitle = entry_tools::foldCase(page.title);
    AVector<AString> foldedAliases;
    foldedAliases.reserve(page.aliases.size());
    for (const auto& alias : page.aliases) {
        auto folded = entry_tools::foldCase(alias);
        if (!folded.empty()) {
            foldedAliases << std::move(folded);
        }
    }
    auto mentions = [&](const Diary::EntryEx& entry) {
        const auto foldedBody = entry_tools::foldCase(entry.freeformBody);
        if (!foldedTitle.empty() && foldedBody.contains(foldedTitle)) {
            return true;
        }
        for (const auto& foldedAlias : foldedAliases) {
            if (foldedBody.contains(foldedAlias)) {
                return true;
            }
        }
        return false;
    };

    AVector<AttachedEntry> result;
    for (const auto& entry : entries) {
        const bool attachedById = page.id &&
                                  std::find(entry.users.begin(), entry.users.end(), *page.id) != entry.users.end();
        if (attachedById || mentions(entry)) {
            result << AttachedEntry { .entry = &entry, .byId = attachedById };
        }
    }
    std::stable_sort(result.begin(), result.end(), [](const AttachedEntry& a, const AttachedEntry& b) {
        // by id first, then by mention; newest first (larger id = newer) within each group
        if (a.byId != b.byId) {
            return a.byId;
        }
        return a.entry->id > b.entry->id;
    });
    return result;
}

/**
 * @brief The outgoing `[[links]]` of a note, resolved against the existing pages (by title or alias); an unresolved
 * link is a stub.
 */
struct PageLink {
    AString target;

    /**
     * @brief True when a page with this title (or alias) exists.
     */
    bool resolved;

    /**
     * @brief Title of the page the link resolved to; empty for a stub.
     */
    AString resolvedTo;
};

inline AVector<PageLink> outgoingLinks(const Pages& pages, AStringView note) {
    AVector<PageLink> result;
    ASet<AString> seen;
    const auto bytes = note.bytes();
    for (auto pos = bytes.find("[["); pos != std::string_view::npos;) {
        const auto end = bytes.find("]]", pos + 2);
        if (end == std::string_view::npos) {
            break;
        }
        auto target = AString(bytes.substr(pos + 2, end - pos - 2));
        if (auto bar = target.find('|'); bar != AString::NPOS) {
            // Obsidian display syntax: [[page|shown text]]
            target = AString(AStringView(target).substr(0, bar).trim());
        }
        if (auto anchor = target.find('#'); anchor != AString::NPOS) {
            // Obsidian anchor syntax: [[page#heading]]
            target = AString(AStringView(target).substr(0, anchor).trim());
        }
        target = target.trim();
        pos = bytes.find("[[", end + 2);
        if (target.empty() || seen.contains(target)) {
            continue;
        }
        seen << target;
        if (auto resolved = findPage(pages, target)) {
            result << PageLink { .target = std::move(target), .resolved = true, .resolvedTo = resolved->title };
        } else {
            result << PageLink { .target = std::move(target), .resolved = false, .resolvedTo = {} };
        }
    }
    return result;
}

/**
 * @brief Rewrites the `[[links]]` of a saved piece so they point at the canonical page names.
 * @details
 * The model writes whatever it remembers — [[Лиса]], [[лисичка]], [[Лиса Смирнова]] may be the same person — and
 * the saved note must link the way the vault reads. Every link is normalized against the existing pages through
 * {@link findPage} (title, then alias, then file name; case- and whitespace-tolerant), never by similarity: a name
 * is not an identity, two people can share one. `[[X|X]]` collapses to `[[X]]`; a target that is the page's title
 * (up to case and spacing) becomes the exact title; a target that is a known alias or file name of a page becomes
 * `[[<title>|<target as written>]]`, so the link resolves to the main page and the visible word stays as written.
 * A target that names a diary entry or a digest, and anything that names no page at all, is untouched. Idempotent:
 * normalized links normalize to themselves.
 */
inline AString normalizeLinks(Diary& diary, AStringView note) {
    AString result;
    const auto bytes = note.bytes();
    std::size_t copied = 0;
    for (auto pos = bytes.find("[["); pos != std::string_view::npos;) {
        const auto end = bytes.find("]]", pos + 2);
        if (end == std::string_view::npos) {
            break;
        }
        auto target = AString(bytes.substr(pos + 2, end - pos - 2));
        AString alias;
        if (auto bar = target.find('|'); bar != AString::NPOS) {
            alias = AString(AStringView(target).substr(bar + 1).trim());
            target = AString(AStringView(target).substr(0, bar).trim());
        }
        if (alias == target) {
            alias.clear();   // [[X|X]] is just [[X]]
        }
        result += AString(bytes.substr(copied, pos - copied));
        if (auto page = findPage(diary.pages(), target)) {
            if (Diary::foldedNoteName(target) == Diary::foldedNoteName(page->title)) {
                // already the page's title (up to case and spacing): canonicalize the spelling
                if (alias.empty()) {
                    result += "[[{}]]"_format(page->title);
                } else {
                    result += "[[{}|{}]]"_format(page->title, alias);
                }
            } else {
                // a known alias or file name: link the main page, the visible word stays as written
                result += "[[{}|{}]]"_format(page->title, alias.empty() ? target : alias);
            }
        } else {
            // an entry, a digest, or a name that names nothing: untouched
            if (alias.empty()) {
                result += "[[{}]]"_format(target);
            } else {
                result += "[[{}|{}]]"_format(target, alias);
            }
        }
        copied = end + 2;
        pos = bytes.find("[[", copied);
    }
    return result + AString(bytes.substr(copied));
}

/**
 * @brief The full page output of #page_read (also returned by #page_find on an exactly one match): the note
 * verbatim, the resolved [[links]], and the attached entries as compact cards.
 */
inline AString renderPageFull(Diary& diary, const Pages::Page& page) {
    AString out = "<page title=\"{}\""_format(page.title);
    if (page.id) {
        out += " id=\"{}\""_format(*page.id);
    }
    if (!page.aliases.empty()) {
        out += " aliases=\"{}\""_format(page.aliases.join(", "));
    }
    out += ">\n{}\n</page>"_format(page.note);

    const auto links = outgoingLinks(diary.pages(), page.note);
    if (!links.empty()) {
        out += "\nlinks:";
        for (const auto& link : links) {
            if (link.resolved) {
                out += " [[{}]] -> page \"{}\";"_format(link.target, link.resolvedTo);
            } else {
                out += " [[{}]] -> stub (no page yet);"_format(link.target);
            }
        }
    }

    const auto attached = attachedEntries(diary.list(), page);
    if (!attached.empty()) {
        out += "\n<entries_attached total=\"{}\" shown=\"{}\">\n"_format(
            attached.size(), std::min(attached.size(), MAX_ATTACHED_SHOWN));
        int index = 1;
        for (const auto& attachedEntry : attached | ranges::view::take(MAX_ATTACHED_SHOWN)) {
            out += "[{}] id={} {} {} | {}\n"_format(
                index++,
                attachedEntry.entry->id,
                attachedEntry.byId ? "users" : "mention",
                entry_tools::readStats(*attachedEntry.entry),
                entry_tools::excerpt(entry_tools::singleLine(attachedEntry.entry->freeformBody),
                                     ATTACHED_EXCERPT_CODEPOINTS));
        }
        out += "</entries_attached>";
        if (attached.size() > MAX_ATTACHED_SHOWN) {
            out += "\n{} more: use entry_search / entry_grep"_format(attached.size() - MAX_ATTACHED_SHOWN);
        }
    }
    return out;
}

/**
 * @brief The card line of #page_find: title, id, aliases and the first line of the note.
 */
inline AString renderPageCard(int index, const Pages::Page& page) {
    AString out = "[{}] title=\"{}\""_format(index, page.title);
    if (page.id) {
        out += " id={}"_format(*page.id);
    }
    if (!page.aliases.empty()) {
        out += " aliases=\"{}\""_format(page.aliases.join(", "));
    }
    auto firstLine = page.note.split('\n').first();
    out += " | {}\n"_format(entry_tools::excerpt(firstLine, CARD_EXCERPT_CODEPOINTS));
    return out;
}

}   // namespace page_tools
