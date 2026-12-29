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
                const auto suffix = " ({})"_format(*id);
                if (page.title.endsWith(suffix)) {
                    mQualifiedNames << base(page.title);
                }
            }
            for (const auto& name : { page.title, page.fileName }) {
                if (!name.empty()) {
                    claim(mTitles, Diary::foldedNoteName(name), i);
                }
            }
            for (const auto& alias : page.aliases) {
                claim(mAliases, base(alias), i);
            }
        }
    }

    Match resolve(AStringView name, AOptional<std::int64_t> id = {}) const {
        if (id) {
            const auto it = mIds.find(*id);
            return it == mIds.end() ? Match {} : it->second;
        }
        if (const auto it = mTitles.find(Diary::foldedNoteName(name)); it != mTitles.end()) {
            return it->second;
        }
        const auto it = mAliases.find(base(name));
        if (it == mAliases.end() || !it->second) {
            return {};
        }
        const auto& page = mPages[*it->second];
        if (std::ranges::any_of(page.aliases, [&](const auto& alias) {
                return Diary::foldedNoteName(alias) == Diary::foldedNoteName(name);
            })) {
            return it->second;
        }
        return {};
    }

    // A qualified page may already cover this spelling. The bare name alone carries
    // no proof of identity, so defer creation instead of implicitly attaching facts.
    bool hasQualifiedName(AStringView name) const {
        return mQualifiedNames.contains(Diary::foldedNoteName(name));
    }

    bool ambiguous(AStringView name) const {
        if (const auto it = mTitles.find(Diary::foldedNoteName(name)); it != mTitles.end()) {
            return !it->second;
        }
        const auto it = mAliases.find(base(name));
        return it != mAliases.end() && !it->second;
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
                (page && ambiguous(label) && !mPages[*page].id())) {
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
    static AString base(AStringView alias) {
        return Diary::foldedNoteName(alias.substr(0, alias.find(" (")));
    }

    template<typename Key>
    static void claim(AMap<Key, Match>& index, const Key& key, std::size_t page) {
        auto [it, inserted] = index.try_emplace(key, page);
        if (!inserted && it->second && *it->second != page) {
            it->second.reset();
        }
    }

    const AVector<Pages::Page>& mPages;
    AMap<AString, Match> mTitles;
    AMap<AString, Match> mAliases;
    ASet<AString> mQualifiedNames;
    AMap<std::int64_t, Match> mIds;
};
