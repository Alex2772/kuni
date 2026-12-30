#pragma once

#include <Diary.h>
#include <Pages.h>

#include <AUI/Common/AMap.h>
#include <AUI/Common/ASet.h>
#include <AUI/Common/AUtf8.hpp>

#include <algorithm>
#include <range/v3/range/conversion.hpp>
#include <range/v3/view/filter.hpp>
#include <range/v3/view/take.hpp>
#include <string_view>

#include "entry_common.h"
#include "util/frontmatter.h"
#include "util/visible_text.h"
#include "util/cosine_similarity.h"
#include "PageLifecycle.h"
#include "PageResolver.h"

// Alex2772 (10 Dec 2026):
// Pages are her working notes (one mechanism for all: no fixed entity types). They are written only by
// the mandatory dump response; these helpers are shared by the page_* tools (#diary_find_pages, #diary_read)
// and by the application's page injection. The diary does not know what a page's numeric key denotes;
// the key is data Kuni writes and the diary stores, matches and prints.

namespace page_tools {

constexpr std::size_t MAX_ATTACHED_SHOWN = 5;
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
 * @brief The compact form of a name: case-folded ({@link util::foldCase}), every character that is not a letter
 *        or a digit removed.
 * @details
 * "annamaria" and "Anna-Maria" are the same name spelled differently: what a run-together spelling loses is
 * exactly the separators, so the compact forms of a query and a name are comparable directly. The same strip
 * takes a leading @ off a handle: the query names the page whether it spells the alias with the at sign or not.
 */
inline AString compactName(AStringView name) {
    // the folded string is held: iterating a view of a temporary would read a dead buffer
    const auto folded = util::foldCase(name);
    AString result;
    result.reserve(folded.size());
    for (AChar c : AUtf8View(folded.bytes())) {
        if (entry_tools::isWordCodepoint(c.codepoint())) {
            result += c;
        }
    }
    return result;
}

/**
 * @brief True when the query names the page.
 * @details
 * A page is rarely asked for the way its title is spelled: "лиса-хитрюга" against "Лиса Хитрюга", "кто такая сестра Белки"
 * against an alias "сестра Белки". The query names the page when it contains the title or an alias, when the
 * title or an alias contains the whole query, or when they share a word. On top of that the query matches
 * through the compact form ({@link compactName}): a run-together spelling ("annamaria", "Anna-Maria") names the
 * page it belongs to. A compact form shorter than three letters matches nothing — "KP" would otherwise sit
 * inside half of the dictionary.
 */
inline bool matchesByQuery(const Pages::Page& page, AStringView query) {
    const auto foldedQuery = entry_tools::foldCase(AString(query.trim()));
    if (foldedQuery.empty()) {
        return false;
    }
    const auto queryWords = nameWords(foldedQuery);
    const auto compactQuery = compactName(query);
    const bool compactQueryUsable = entry_tools::codepointLength(compactQuery) >= 3;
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
        if (compactQueryUsable) {
            const auto compactForm = compactName(name);
            if (entry_tools::codepointLength(compactForm) >= 3 &&
                (compactForm.contains(compactQuery) || compactQuery.contains(compactForm))) {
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
 * @brief How many distinct notes link to each page, keyed by the page title.
 * @details
 * The search-engine ordering of the page tools: a page that more notes link to is the main page about the
 * thing a query named, ahead of a page that merely shares a spelling. A note is an entry, a digest or another
 * page; a link counts through any spelling that resolves to the page — `[[Title]]`, `[[Title|as written]]`, a
 * link written through an alias. One note linking twice through one spelling counts once; a page's own note
 * does not count for the page itself.
 *
 * The counts answer from the diary's all-notes link index (built once per listing, see {@link
 * Diary::noteLinkCounts}), the same index #diary_grep ranks its hits by; the pages listing is read fresh on
 * every call, so a page created or renamed since the index was built is answered from its names alone (a page
 * linked by nobody counts as 0, which is what a fresh page's count is).
 */
inline AMap<AString, int> inboundLinkCounts(Diary& diary) {
    const auto pages = diary.pages().list();
    const auto& index = diary.noteLinkCounts();
    AMap<AString, int> counts;
    for (const auto& page : pages) {
        // a page is linked through its title or any of its aliases; the file name spelling included
        AVector<AStringView> names;
        names << page.title;
        names << page.aliases;
        names << page.fileName;
        counts[page.title] = entry_tools::inboundLinkCount(index, names);
    }
    return counts;
}

/** Rank complete names above partial word matches when searching for pages. */
inline int queryNameRank(const Pages::Page& page, AStringView query) {
    const auto foldedQuery = foldName(query);
    const auto compactQuery = compactName(query);
    const auto rank = [&](AStringView name) {
        const auto folded = foldName(name);
        if (folded.empty()) {
            return 0;
        }
        if (folded == foldedQuery || (entry_tools::codepointLength(compactQuery) >= 3 && compactName(name) == compactQuery)) {
            return 1000;
        }
        const auto nameTokens = nameWords(folded);
        const auto queryTokens = nameWords(foldedQuery);
        if (!nameTokens.empty() && std::all_of(nameTokens.begin(), nameTokens.end(), [&](const auto& word) {
                return queryTokens.contains(word);
            })) {
            return int(entry_tools::codepointLength(folded));
        }
        return 0;
    };
    auto best = rank(page.title);
    for (const auto& alias : page.aliases) {
        best = std::max(best, rank(alias));
    }
    return best;
}

/** Pages explicitly named by a search query, strongest spelling match first. */
inline AVector<Pages::Page> pagesNamedBy(Diary& diary, AStringView query, std::size_t limit) {
    if (limit == 0) {
        return {};
    }
    const auto all = diary.pages().list();
    auto matches = all | ranges::views::filter([&](const Pages::Page& page) { return queryNameRank(page, query) > 0; })
                   | ranges::to<AVector<Pages::Page>>;
    if (matches.size() > 1) {
        const auto counts = inboundLinkCounts(diary);
        const auto countOf = [&](const Pages::Page& page) {
            auto it = counts.find(page.title);
            return it == counts.end() ? 0 : it->second;
        };
        std::stable_sort(matches.begin(), matches.end(), [&](const Pages::Page& a, const Pages::Page& b) {
            return std::pair(queryNameRank(a, query), countOf(a)) > std::pair(queryNameRank(b, query), countOf(b));
        });
    }
    return matches | ranges::view::take(limit) | ranges::to<AVector<Pages::Page>>;
}

struct RankedPage {
    const Pages::Page* page;
    double cosine;
};

inline AOptional<AVector<RankedPage>> rankAllPages(Diary& diary, const AVector<Pages::Page>& pages,
                                                  const std::valarray<double>& query) {
    if (query.size() == 0) {
        return std::nullopt;
    }
    AVector<RankedPage> ranking;
    for (const auto& page : pages) {
        const auto vector = diary.pageVector(page, query.size());
        if (!vector) {
            return std::nullopt;
        }
        ranking << RankedPage { .page = &page, .cosine = util::cosine_similarity(query, *vector) };
    }
    std::stable_sort(ranking.begin(), ranking.end(), [](const RankedPage& a, const RankedPage& b) {
        return a.cosine > b.cosine;
    });
    return ranking;
}

inline std::int64_t recentEntryCutoff() {
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return now - 14 * 86'400;
}

/** Activity dates come from immutable entries, not the modification time of a derived page. */
struct RecentPageActivity {
    std::int64_t cutoff = recentEntryCutoff();
    AMap<AString, std::int64_t> byTitle;
    AMap<std::int64_t, std::int64_t> byId;

    void observe(const Diary::EntryEx& entry) {
        const auto date = page_lifecycle::entryDateUnix(entry).valueOr(0);
        if (date < cutoff) {
            return;
        }
        for (const auto& link : Diary::foldedLinkTargets(entry.freeformBody)) {
            byTitle[link] = std::max(byTitle[link], date);
        }
        for (const auto id : entry.users) {
            byId[id] = std::max(byId[id], date);
        }
    }

    double bonus(const Pages::Page& page) const {
        const auto date = [&] {
            if (const auto id = page.id()) {
                const auto it = byId.find(*id);
                return it == byId.end() ? std::int64_t(0) : it->second;
            }
            const auto it = byTitle.find(util::foldCase(page.title));
            return it == byTitle.end() ? std::int64_t(0) : it->second;
        }();
        return 0.05 * std::clamp(double(date - cutoff) / (14 * 86'400), 0.0, 1.0);
    }
};

/** Freshness breaks close semantic matches; every candidate still has to meet the raw similarity bar. */
inline const Pages::Page* freshestRelatedPage(Diary& diary, const AVector<RankedPage>& ranking) {
    constexpr double MIN_COSINE = 0.55;
    if (ranking.empty() || ranking.front().cosine < MIN_COSINE) {
        return nullptr;
    }
    RecentPageActivity activity;
    for (const auto& entry : diary.list()) {
        activity.observe(entry);
    }
    const Pages::Page* best = nullptr;
    double bestScore = 0;
    for (const auto& ranked : ranking) {
        if (ranked.cosine < MIN_COSINE) {
            break;
        }
        const auto score = ranked.cosine + activity.bonus(*ranked.page);
        if (score > bestScore) {
            bestScore = score;
            best = ranked.page;
        }
    }
    return best;
}

inline bool isMemoryUpdate(const Diary::EntryEx& entry) {
    return std::any_of(entry.extraFrontmatter.begin(), entry.extraFrontmatter.end(), [](const AString& property) {
        return property.startsWith("memory_update:") || property.startsWith("page_correction:");
    });
}

/** A bounded recent evidence list for a recalled topic. The entry must explicitly link to the page. */
inline AFuture<AVector<Diary::EntryExAndRelatedness>> recentLinkedEntries(
    Diary& diary, const Pages::Page& page, const std::valarray<double>& query) {
    const auto cutoff = recentEntryCutoff();
    const auto title = util::foldCase(page.title);
    const auto id = page.id();
    auto related = co_await diary.query(query, {
        .maxEntryCount = 10,
        .filter = [&](const Diary::EntryEx& entry) {
            return page_lifecycle::entryDateUnix(entry).valueOr(0) >= cutoff &&
                   !entry.freeformBody.contains("｜") &&
                   (id ? std::find(entry.users.begin(), entry.users.end(), *id) != entry.users.end() :
                         !isMemoryUpdate(entry) && Diary::foldedLinkTargets(entry.freeformBody).contains(title));
        },
    });
    if (related.empty() || related.front().relatedness < 0.65) {
        co_return AVector<Diary::EntryExAndRelatedness> {};
    }
    const auto closeEnd = std::find_if(related.begin(), related.end(), [&](const auto& hit) {
        return hit.relatedness < related.front().relatedness - 0.04;
    });
    const auto latest = std::max_element(related.begin(), closeEnd, [](const auto& a, const auto& b) {
        return page_lifecycle::entryDateUnix(*a.entry).valueOr(0) <
               page_lifecycle::entryDateUnix(*b.entry).valueOr(0);
    });
    AVector<Diary::EntryExAndRelatedness> result { related.front() };
    if (latest != related.begin()) {
        result << *latest;
    }
    co_return result;
}

/**
 * @brief True when the page matches the given name by folded spelling.
 * @details
 * By-name matching is for pages without a numeric key; names are aliases and two different things can share one,
 * which is why a numeric key always takes precedence where the application knows one (the app side decides when
 * that matters, see page_injection::injectPages).
 */
inline bool matchesByName(const Pages::Page& page, AStringView name) {
    const auto folded = foldName(name);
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
 * @brief Looks up a page in a listing by title, file name or unique alias (case-insensitive,
 * Cyrillic included).
 */
inline AOptional<Pages::Page> findPage(const AVector<Pages::Page>& pages, AStringView title) {
    if (const auto match = PageResolver(pages).resolve(title)) {
        return pages[*match];
    }
    return {};
}

/**
 * @brief Looks up a page by title, file name or unique alias (case-insensitive, Cyrillic
 * included).
 */
inline AOptional<Pages::Page> findPage(const Pages& pages, AStringView title) {
    return findPage(pages.list(), title);
}

/**
 * @brief True when the entry is attached to the page: the page's numeric id among the entry's `users`, or the body
 *        mentions the page's title or an alias.
 * @details
 * The attachment rule of {@link attachedEntries}, named so that other callers share it instead of copying the
 * predicate: #diary_search annotates its cards with the pages an entry is attached to by the very same rule.
 */
inline bool entryAttachedToPage(const Diary::EntryEx& entry, const Pages::Page& page) {
    if (page.id() && std::find(entry.users.begin(), entry.users.end(), *page.id()) != entry.users.end()) {
        return true;
    }
    if (isMemoryUpdate(entry)) {
        return false;
    }
    const auto foldedBody = entry_tools::foldCase(entry.freeformBody);
    const auto mentions = [&](AStringView name) {
        const auto folded = entry_tools::foldCase(name);
        return !folded.empty() && foldedBody.contains(folded);
    };
    if (mentions(page.title)) {
        return true;
    }
    for (const auto& alias : page.aliases) {
        if (mentions(alias)) {
            return true;
        }
    }
    return false;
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
    AVector<AttachedEntry> result;
    for (const auto& entry : entries) {
        if (!entryAttachedToPage(entry, page)) {
            continue;
        }
        result << AttachedEntry {
            .entry = &entry,
            .byId = page.id() && std::find(entry.users.begin(), entry.users.end(), *page.id()) != entry.users.end(),
        };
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
    const auto listing = pages.list();
    const PageResolver resolver(listing);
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
        if (auto resolved = resolver.resolve(target)) {
            result << PageLink { .target = std::move(target), .resolved = true, .resolvedTo = listing[*resolved].title };
        } else {
            result << PageLink { .target = std::move(target), .resolved = false, .resolvedTo = {} };
        }
    }
    return result;
}

/**
 * @brief A UTF-8 codepoint decoded at byte offset `i`; zero when `i` is past the end or mid-sequence (the callers
 *       always position on a lead byte).
 */
inline char32_t decodeCodepoint(std::string_view s, std::size_t i) {
    if (i >= s.size()) {
        return 0;
    }
    const auto lead = static_cast<unsigned char>(s[i]);
    char32_t codepoint;
    std::size_t extra;
    if (lead < 0x80) {
        return lead;
    } else if ((lead & 0xE0) == 0xC0) {
        codepoint = lead & 0x1F;
        extra = 1;
    } else if ((lead & 0xF0) == 0xE0) {
        codepoint = lead & 0x0F;
        extra = 2;
    } else if ((lead & 0xF8) == 0xF0) {
        codepoint = lead & 0x07;
        extra = 3;
    } else {
        return 0;
    }
    if (i + extra >= s.size()) {
        return 0;
    }
    for (std::size_t j = 1; j <= extra; ++j) {
        const auto cont = static_cast<unsigned char>(s[i + j]);
        if ((cont & 0xC0) != 0x80) {
            return 0;
        }
        codepoint = (codepoint << 6) | (cont & 0x3F);
    }
    return codepoint;
}

/**
 * @brief The codepoint that ends right before byte offset `i`; zero when `i` is 0 or the bytes before are broken.
 */
inline char32_t codepointBefore(std::string_view s, std::size_t i) {
    if (i == 0) {
        return 0;
    }
    auto start = i - 1;
    while (start > 0 && (static_cast<unsigned char>(s[start]) & 0xC0) == 0x80) {
        --start;
    }
    return decodeCodepoint(s, start);
}

/**
 * @brief True when the codepoint continues a word for whole-word name matching: a letter or a digit, `_` or `@`.
 * @details
 * ASCII is checked by class; every Cyrillic codepoint counts as a letter (that is the alphabet the vault speaks);
 * other non-ASCII characters (dashes, quotes, emoji) break the word.
 */
inline bool isWordCodepoint(char32_t codepoint) {
    if (codepoint >= 0x400 && codepoint <= 0x4FF) {   // А-я, Ё, ё and the rest of the Cyrillic block
        return true;
    }
    return (codepoint >= 'a' && codepoint <= 'z') || (codepoint >= 'A' && codepoint <= 'Z') ||
           (codepoint >= '0' && codepoint <= '9') || codepoint == '_' || codepoint == '@';
}

inline bool mentionsWholeName(std::string_view text, std::string_view name) {
    if (name.empty()) {
        return false;
    }
    for (auto pos = text.find(name); pos != std::string_view::npos; pos = text.find(name, pos + 1)) {
        const auto end = pos + name.size();
        if ((pos == 0 || !isWordCodepoint(codepointBefore(text, pos))) &&
            (end == text.size() || !isWordCodepoint(decodeCodepoint(text, end)))) {
            return true;
        }
    }
    return false;
}

// Keep each set of alternatives together. A truncated set could make a namesake look unique.
inline AString ambiguityHints(const Pages& vault, const AVector<Pages::Page>& pages, const PageResolver& resolver,
                              AStringView text, bool includeDescriptions = true) {
    std::size_t budget = 1'200;
    if (resolver.ambiguousNames().empty()) {
        return {};
    }
    const auto folded = Diary::foldedNoteName(text);
    AString result;
    for (const auto& [name, candidates] : resolver.ambiguousNames()) {
        if (!mentionsWholeName(folded.bytes(), name.bytes())) {
            continue;
        }
        AString group = "\nShared name “{}” — link only when the source identifies the subject, otherwise use "
                        "plain text. Candidate descriptions are for disambiguation only.\n"_format(name);
        for (const auto index : candidates) {
            const auto& page = pages[index];
            const auto& file = page.fileName.empty() ? page.title : page.fileName;
            if (resolver.ambiguous(file)) {
                continue;
            }
            group += "- [[{}]]"_format(file);
            if (includeDescriptions) {
                const auto rendered = vault.noteForModel(page);
                const auto note = AStringView(rendered).trim();
                const auto lead = util::visibleText(note.substr(0, note.find('\n')));
                group += " — " + entry_tools::excerpt(lead, CARD_EXCERPT_CODEPOINTS);
            }
            group += "\n";
        }
        const auto length = entry_tools::codepointLength(group);
        if (length <= budget) {
            result += group;
            budget -= length;
        }
    }
    return result;
}

/**
 * @brief Codepoints of a UTF-8 string.
 */
inline std::size_t lengthInCodepoints(std::string_view s) {
    std::size_t count = 0;
    for (const auto c : s) {
        count += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    }
    return count;
}

/**
 * @brief One candidate of {@link linkifyPageTitles}: a name that may stand in a text and the link it becomes.
 */
struct LinkifyCandidate {
    /**
     * @brief The name exactly as it must stand in the text (case-sensitive).
     */
    AString name;

    /**
     * @brief The replacement: `[[Title]]` for a title, `[[Title|alias]]` for an alias.
     */
    AString link;

    /**
     * @brief Codepoints of {@link name}; the candidates are tried longest first.
     */
    std::size_t length = 0;

    /**
     * @brief False for a page title, true for an alias (titles win among candidates of the same length).
     */
    bool isAlias = false;
};

/**
 * @brief The linkify candidates of a pages listing: every title, longest first — and every unambiguous alias when
 *       `linkAliases` asks for it.
 */
inline AVector<LinkifyCandidate> linkifyCandidates(const AVector<Pages::Page>& pages, bool linkAliases,
                                                  AStringView excludedTitle = {}) {
    const PageResolver resolver(pages);
    AMap<AString, int> aliasClaims;   // folded alias -> how many pages claim it
    for (const auto& page : pages) {
        ASet<AString> seen;
        for (const auto& alias : page.aliases) {
            const auto folded = foldName(alias);
            if (folded.empty() || !seen.insert(folded).second) {
                continue;
            }
            ++aliasClaims[folded];
        }
    }
    AVector<LinkifyCandidate> candidates;
    const auto push = [&](AStringView name, AString&& link, bool isAlias) {
        if (lengthInCodepoints(name) < 3) {
            return;   // a name this short would link half of the dictionary
        }
        candidates << LinkifyCandidate { .name = AString(name),
                                         .link = std::move(link),
                                         .length = lengthInCodepoints(name),
                                         .isAlias = isAlias };
    };
    for (const auto& page : pages) {
        if (!excludedTitle.empty() && page.title == excludedTitle) {
            continue;
        }
        if (!page.title.empty() && !resolver.ambiguous(page.title)) {
            push(page.title, "[[{}]]"_format(page.title), false);
        }
        if (!linkAliases) {
            continue;
        }
        ASet<AString> seen;
        for (const auto& alias : page.aliases) {
            if (alias.trim() == page.title.trim()) {
                continue;   // [[T|T]] is just [[T]]; the title candidate covers it
            }
            const auto folded = foldName(alias);
            if (folded.empty() || !seen.insert(folded).second) {
                continue;
            }
            if (aliasClaims[folded] > 1 || resolver.ambiguous(alias)) {
                continue;   // two pages claim this alias: linking it would choose for the reader
            }
            push(alias, "[[{}|{}]]"_format(page.title, alias), true);
        }
    }
    std::stable_sort(candidates.begin(), candidates.end(), [](const LinkifyCandidate& a, const LinkifyCandidate& b) {
        if (a.length != b.length) {
            return a.length > b.length;   // a multi-word title wins over a word of it
        }
        return a.isAlias < b.isAlias;
    });
    return candidates;
}

/**
 * @brief Every occurrence of an existing page's title in the note becomes a `[[wikilink]]` — in code, so the links
 *       of a saved note never depend on the model alone.
 * @details
 * The candidates are the pages' titles; an unambiguous alias joins them only when `linkAliases` asks for it
 * (an alias that more than one page claims is skipped: ambiguous).
 * A candidate matches where it stands as whole words — the neighbours are not letters, digits, `_` or `@` (Cyrillic
 * included; `@` is part of a word, so `@FoxRunner` does not match an alias `FoxRunner`) — and exactly as the page
 * spells it, longest candidates first, so a multi-word title wins over a word of it. Nothing inside an existing
 * `[[…]]` is touched, so the links the model wrote itself (including those to notes that have no page yet) stay as
 * they are, and a second run changes nothing: idempotent. A title becomes `[[Title]]`, an alias
 * `[[Title|alias]]`. A name the model wrapped in its speaker style, `[<Name>]`, becomes the link whole — the
 * model's own brackets are consumed, not left behind as `[[<Name>]]]` (measured: 4751 such stray brackets in the
 * copy's digest notes alone). Links are made for exact forms only (`Пётр` matches, `Петра` does not); the owner
 * decided against a stem rule (2026-12-11).
 *
 * // Alex2772 (11 Dec 2026): by default the linking matches titles only. Aliases are for resolving — the links the
 * model writes itself (`normalizeLinks`) and the lookups of `diary_find_pages` — not for wrapping: pages carry role words
 * and lowercase spellings as aliases, and wrapping them links wrong (a lowercase alias can be a common word) and
 * adds two and a half times as many links again. `misc.linkify_page_aliases` turns the alias wrapping on.
 */
inline AString linkifyPageTitles(AStringView note, const AVector<Pages::Page>& pages, bool linkAliases = false,
                                 AStringView excludedTitle = {}) {
    if (pages.empty()) {
        return AString(note);
    }
    const auto candidates = linkifyCandidates(pages, linkAliases, excludedTitle);
    AString result;
    const auto bytes = AStringView(note).bytes();
    std::size_t copied = 0;
    std::size_t pos = 0;
    bool inLink = false;
    while (pos < bytes.size()) {
        if (!inLink && pos + 2 <= bytes.size() && bytes.substr(pos, 2) == "[[") {
            inLink = true;   // the model's own links stay as they are
            pos += 2;
            continue;
        }
        if (inLink && pos + 2 <= bytes.size() && bytes.substr(pos, 2) == "]]") {
            inLink = false;
            pos += 2;
            continue;
        }
        bool matched = false;
        if (!inLink) {
            for (const auto& candidate : candidates) {
                const auto end = pos + candidate.name.size();
                if (end > bytes.size() || bytes.compare(pos, candidate.name.size(), candidate.name) != 0) {
                    continue;
                }
                if (pos > 0 && isWordCodepoint(codepointBefore(bytes, pos))) {
                    continue;
                }
                if (end < bytes.size() && isWordCodepoint(decodeCodepoint(bytes, end))) {
                    continue;
                }
                // the model's speaker style `[<Name>]`: the whole bracketed form becomes the link, the model's
                // own brackets are consumed - a title replaced between them would leave a stray closing bracket
                // behind (`[[<Name>]]]`).
                auto linkStart = pos;
                auto linkEnd = end;
                if (linkStart > 0 && bytes[linkStart - 1] == '[' && linkEnd < bytes.size() && bytes[linkEnd] == ']') {
                    --linkStart;
                    ++linkEnd;
                }
                result += AString(bytes.substr(copied, linkStart - copied));
                result += candidate.link;
                copied = linkEnd;
                pos = linkEnd;
                matched = true;
                break;
            }
        }
        if (!matched) {
            pos += 1;
        }
    }
    return result + AString(bytes.substr(copied));
}

/**
 * @brief Rewrites the `[[links]]` of a saved piece so they point at the canonical page names.
 * @details
 * The model writes whatever it remembers — [[Лиса]], [[лисичка]], [[Лиса Смирнова]] may be the same person — and
 * the saved note must link the way the vault reads. Every link is normalized against the existing pages through
 * {@link PageResolver} (title, file name or unique alias, case- and whitespace-tolerant), never by similarity: a name
 * is not an identity, two people can share one. `[[X|X]]` collapses to `[[X]]` — as does a link whose alias is the
 * page's exact title while its target is that title's alias or case/spacing variant, which the as-written collapse
 * above cannot see; a target that is the page's title
 * (up to case and spacing) becomes the exact title; a target that is a known alias or file name of a page becomes
 * `[[<title>|<target as written>]]`, so the link resolves to the main page and the visible word stays as written.
 * A target that names a diary entry or a digest, and anything that names no page at all, is untouched. Idempotent:
 * normalized links normalize to themselves.
 *
 * The overload over a pages listing serves callers that list the pages once and process many notes
 * (`kuni diary-linkify`); the Diary overload reads the pages folder per call, as the save path does.
 */
inline AString normalizeLinks(const AVector<Pages::Page>& pages, AStringView note) {
    return PageResolver(pages).check(note).text;
}

inline AString normalizeLinks(Diary& diary, AStringView note) {
    return normalizeLinks(diary.pages().list(), note);
}

/**
 * @brief Linkifies a page's own note: {@link linkifyPageTitles} with the page itself excluded.
 * @details
 * A page does not link its own title or aliases inside its own body (an alias standing in the note of the page it
 * names is already home). The page is recognized the way {@link Pages} replaces pages: by the exact title or by the
 * numeric id, so a rename (the same id under a new title) leaves no stale candidates behind either.
 */
inline AString linkifyPageOwnNote(AStringView note,
                                  const AVector<Pages::Page>& pages,
                                  const Pages::Page& self,
                                  bool linkAliases = false) {
    AVector<Pages::Page> listing;
    listing.reserve(pages.size() + 1);
    for (const auto& page : pages) {
        const bool isSelf = page.title == self.title || (self.id() && page.id() == *self.id());
        if (!isSelf) {
            listing << page;
        }
    }
    // Self participates in name collisions even though its own links are excluded.
    listing << self;
    return linkifyPageTitles(note, listing, linkAliases, self.title);
}

/**
 * @brief Drops the aliases that belong to another page: a name is claimed by the first page that carries it.
 * @details
 * An alias that folds onto another page's title, or onto an alias another page already carries, is dropped — the
 * first page to claim a name keeps it, so two pages never answer to the same name (a folded spelling resolves to
 * exactly one page, the way {@link findPage} resolves). The page's own title among its aliases is harmless: it
 * does not collide with anything. A page this save replaces (same title or same numeric key) is not another
 * page: a rewrite does not collide with itself.
 *
 * @return the dropped aliases, in order; the page keeps the rest.
 */
inline AStringVector dropCollidingAliases(Pages::Page& page, const AVector<Pages::Page>& pages) {
    ASet<AString> claimed;
    for (const auto& existing : pages) {
        const bool isSelf = existing.title == page.title || (page.id() && existing.id() == *page.id());
        if (isSelf) {
            continue;
        }
        claimed << foldName(existing.title);
        for (const auto& alias : existing.aliases) {
            claimed << foldName(alias);
        }
    }
    AStringVector kept;
    AStringVector dropped;
    for (const auto& alias : page.aliases) {
        if (claimed.contains(foldName(alias))) {
            dropped << alias;
        } else {
            kept << alias;
        }
    }
    page.aliases = std::move(kept);
    return dropped;
}

/**
 * @brief The page and its resolved outgoing `[[links]]`: the head of {@link renderPageFull}, without the attached
 *        entries.
 * @details
 * #diary_search prints this head only: the cards below it already answer the query, and the newest-first attached
 * list (up to 30 lines of whatever was written last) would push those cards out of sight before the first one that
 * matters. The attached list is {@link renderPageFull}'s business (#diary_read): there "what is new about this
 * person" is exactly the question.
 */
inline AString renderPageHead(Diary& diary, const Pages::Page& page) {
    const auto note = diary.pages().noteForModel(page);
    AString out = "<page title=\"{}\""_format(page.title);
    if (page.id()) {
        out += " id=\"{}\""_format(*page.id());
    }
    if (!page.aliases.empty()) {
        out += " aliases=\"{}\""_format(page.aliases.join(", "));
    }
    if (!page.revision.empty() && note == page.note) {
        out += " revision=\"{}\""_format(page.revision);
    }
    out += ">\n{}\n</page>"_format(note);

    const auto links = outgoingLinks(diary.pages(), note);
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
    return out;
}

/**
 * @brief The full page output of #diary_read (also returned by #diary_find_pages on an exactly one match): the note
 * verbatim, the resolved [[links]], how many notes link to the page, and the attached entries as compact
 * cards.
 */
inline AString renderPageFull(Diary& diary, const Pages::Page& page) {
    AString out = renderPageHead(diary, page);

    const auto inbound = inboundLinkCounts(diary);
    if (auto it = inbound.find(page.title); it != inbound.end() && it->second > 0) {
        out += "\n{} notes link to this page: #diary_grep \"[[{}]]\" finds them."_format(it->second, page.title);
    }

    const auto attached = attachedEntries(diary.list(), page);
    if (!attached.empty()) {
        out += "\n<entries_attached total=\"{}\" shown=\"{}\">\n"_format(
            attached.size(), std::min(attached.size(), MAX_ATTACHED_SHOWN));
        int index = 1;
        for (const auto& attachedEntry : attached | ranges::view::take(MAX_ATTACHED_SHOWN)) {
            out += "[{}] id={} {} | [[{}]]\n"_format(
                index++, attachedEntry.entry->id, attachedEntry.byId ? "users" : "mention",
                attachedEntry.entry->fileStemOrId());
        }
        out += "</entries_attached>";
        if (attached.size() > MAX_ATTACHED_SHOWN) {
            out += "\n{} more: use diary_search / diary_grep (include_content=false to list names only)"_format(attached.size() - MAX_ATTACHED_SHOWN);
        }
    }
    return out;
}

/**
 * @brief The card line of #diary_find_pages: title, id, aliases and the first line of the note.
 */
inline AString renderPageCard(int index, const Pages::Page& page) {
    AString out = "[{}] title=\"{}\""_format(index, page.title);
    if (page.id()) {
        out += " id={}"_format(*page.id());
    }
    if (!page.aliases.empty()) {
        out += " aliases=\"{}\""_format(page.aliases.join(", "));
    }
    auto firstLine = page.note.split('\n').first();
    out += " | {}\n"_format(entry_tools::excerpt(firstLine, CARD_EXCERPT_CODEPOINTS));
    return out;
}

}   // namespace page_tools
