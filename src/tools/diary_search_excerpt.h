#pragma once

#include "util/context_dedup.h"
#include <AUI/Common/ASet.h>

namespace entry_tools {

using SkimmedExcerpts = AMap<AString, ASet<AString>>;

inline AString excerptKey(AStringView passage) {
    return AString(passage.replacedAll("**", "").trim());
}

/** Excerpts already shown by the search tools. Different passages from one note remain readable. */
inline SkimmedExcerpts skimmedExcerpts(const IOpenAIChat::Session& context) {
    SkimmedExcerpts result;
    for (const auto& message : context) {
        if (message.role != IOpenAIChat::Message::Role::TOOL) {
            continue;
        }
        const auto bytes = message.content.bytes();
        for (const auto tag : { std::string_view("diary_search"), std::string_view("diary_grep") }) {
            const auto open = "<{} "_format(tag);
            const auto close = "</{}>"_format(tag);
            const auto begin = bytes.find(open.bytes());
            if (begin == std::string_view::npos) {
                continue;
            }
            const auto start = bytes.find('>', begin);
            const auto end = bytes.find(close.bytes(), begin);
            if (start == std::string_view::npos || end == std::string_view::npos || start >= end) {
                continue;
            }
            const auto text = bytes.substr(start + 1, end - start - 1);
            for (auto heading = text.find("## [["); heading != std::string_view::npos;
                 heading = text.find("## [[", heading + 5)) {
                const auto nameStart = heading + 5;
                const auto nameEnd = text.find("]]", nameStart);
                if (nameEnd == std::string_view::npos || !text.substr(nameEnd + 2).starts_with("\n\n")) {
                    continue;
                }
                auto passageStart = nameEnd + 4;
                if (text.substr(passageStart).starts_with("id=")) {
                    const auto lineEnd = text.find('\n', passageStart);
                    if (lineEnd == std::string_view::npos) {
                        continue;
                    }
                    passageStart = lineEnd + 1;
                }
                const auto passageEnd = text.find("\n\n", passageStart);
                const auto passage = excerptKey(AStringView(text.substr(passageStart, passageEnd - passageStart)));
                if (!passage.empty()) {
                    result[context_dedup::noteNameKey(AStringView(text.substr(nameStart, nameEnd - nameStart)))] << passage;
                }
            }
        }
    }
    return result;
}

inline bool alreadySkimmed(const SkimmedExcerpts& shown, AStringView name, AStringView passage) {
    if (passage.empty()) {
        return false;
    }
    const auto it = shown.find(context_dedup::noteNameKey(name));
    return it != shown.end() && it->second.contains(excerptKey(passage));
}

}   // namespace entry_tools
