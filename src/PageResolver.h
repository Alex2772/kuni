#pragma once

#include "Diary.h"
#include "Pages.h"
#include <AUI/Common/AMap.h>
#include <AUI/Common/ASet.h>
#include <algorithm>

// A resolver borrows one immutable listing for the duration of a generation pass.
class PageResolver {
public:
    using Match = AOptional<std::size_t>;

    explicit PageResolver(const AVector<Pages::Page>& pages) : mPages(pages) {
        for (std::size_t i = 0; i < pages.size(); ++i) {
            const auto& page = pages[i];
            if (const auto id = page.id()) {
                claim(mIds, *id, i);
            }
            registerName(page.title, i);
            registerName(page.fileName, i);
            for (const auto& alias : page.aliases) {
                registerName(alias, i);
            }
        }
    }

    Match resolve(AStringView name, AOptional<std::int64_t> id = {}) const {
        if (id) {
            const auto it = mIds.find(*id);
            return it == mIds.end() ? Match {} : it->second;
        }
        const auto key = Diary::foldedNoteName(name);
        const auto it = mNames.find(key);
        return it == mNames.end() || mAmbiguous.contains(key) ? Match {} : it->second;
    }

    // A qualified spelling reserves its base but never makes it an implicit alias.
    bool hasQualifiedName(AStringView name) const {
        return mQualifiedNames.contains(Diary::foldedNoteName(name));
    }

    bool ambiguous(AStringView name) const {
        return mAmbiguous.contains(Diary::foldedNoteName(name));
    }

    const auto& ambiguousNames() const {
        return mAmbiguous;
    }

    // Unknown targets may be original notes, digests or future pages. Leave those intact.
    struct Checked {
        AString text;
        AStringVector conflicts;
    };

    Checked check(AStringView text) const {
        Checked result;
        const auto bytes = text.bytes();
        std::size_t copied = 0;
        for (auto pos = bytes.find("[["); pos != std::string_view::npos; pos = bytes.find("[[", copied)) {
            const auto end = bytes.find("]]", pos + 2);
            if (end == std::string_view::npos) {
                break;
            }
            const AString link(bytes.substr(pos + 2, end - pos - 2));
            const auto bar = link.find('|');
            const auto target = AString(AStringView(link).substr(0, bar).trim());
            const auto label = bar == AString::NPOS ? target : AString(AStringView(link).substr(bar + 1).trim());
            const auto page = resolve(target);
            const auto named = resolve(label);
            result.text += AString(bytes.substr(copied, pos - copied));
            if (ambiguous(target) || (page && named && *page != *named) ||
                (page && ambiguous(label) && !claimsLabel(mPages[*page], label))) {
                result.conflicts << link;
                result.text += label;
            } else if (page) {
                const auto& item = mPages[*page];
                const auto& file = item.fileName.empty() ? item.title : item.fileName;
                const bool canonical = label == file ||
                    (label == target && Diary::foldedNoteName(target) == Diary::foldedNoteName(file));
                result.text += canonical ? "[[{}]]"_format(file) : "[[{}|{}]]"_format(file, label);
            } else {
                result.text += label == target ? "[[{}]]"_format(target) : "[[{}]]"_format(link);
            }
            copied = end + 2;
        }
        result.text += AString(bytes.substr(copied));
        return result;
    }

private:
    // A display label may be shared if this specific destination actually uses it.
    // An annotated alias alone is only a warning against guessing from the bare name.
    static bool claimsLabel(const Pages::Page& page, AStringView label) {
        const auto key = Diary::foldedNoteName(label);
        return Diary::foldedNoteName(AStringView(page.title).substr(0, page.title.find(" ("))) == key ||
               std::ranges::any_of(page.aliases, [&](const auto& alias) {
                   return Diary::foldedNoteName(alias) == key;
               });
    }

    void registerName(AStringView name, std::size_t page) {
        const auto key = Diary::foldedNoteName(name);
        if (key.empty()) {
            return;
        }
        claim(mNames, key, page);
        registerCandidate(key, page);
        if (const auto pos = key.find(" ("); pos != AString::NPOS) {
            const auto base = key.substr(0, pos);
            mQualifiedNames << base;
            registerCandidate(base, page);
        }
    }

    void registerCandidate(const AString& key, std::size_t page) {
        const auto [it, inserted] = mFirst.try_emplace(key, page);
        if (!inserted && it->second != page) {
            mAmbiguous[key] << it->second << page;
        }
    }

    template<typename Key>
    static void claim(AMap<Key, Match>& index, const Key& key, std::size_t page) {
        auto [it, inserted] = index.try_emplace(key, page);
        if (!inserted && it->second && *it->second != page) {
            it->second.reset();
        }
    }

    const AVector<Pages::Page>& mPages;
    AMap<AString, Match> mNames;
    AMap<AString, std::size_t> mFirst;
    AMap<AString, ASet<std::size_t>> mAmbiguous;
    ASet<AString> mQualifiedNames;
    AMap<std::int64_t, Match> mIds;
};
