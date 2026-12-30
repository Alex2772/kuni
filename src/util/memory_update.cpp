#include "memory_update.h"

#include <AUI/Common/AVector.h>
#include <AUI/Json/AJson.h>
#include <AUI/Util/kAUI.h>

#include <algorithm>

namespace memory_update {
namespace {

constexpr AStringView PIECE_PREFIX = "Correction:";
constexpr AStringView PROPERTY_PREFIX = "page_correction:";
constexpr AStringView UPDATE_PREFIX = "Update:";
constexpr AStringView UPDATE_PROPERTY = "memory_update:";
constexpr std::size_t MAX_TEXT_BYTES = 1'600;

AOptional<Update> parse(AStringView jsonText, bool update, bool stored = false) {
    try {
        const auto json = AJson::fromString(AString(jsonText));
        if (!json.isObject()) {
            return std::nullopt;
        }
        const auto pageId = json["page_id"].asLongIntOpt().valueOr(0);
        const auto source = json["source"].asStringOpt().valueOr("");
        const auto oldText = json["old"].asStringOpt().valueOr("");
        const auto quote = json["quote"].asStringOpt().valueOr("");
        const auto relation = json["relation"].asStringOpt().valueOr("");
        auto target = json["target"].asStringOpt().valueOr("");
        const bool supplements = update && relation == "supplements";
        const auto validText = [](AStringView text) {
            return !text.trim().empty() && text.size() <= MAX_TEXT_BYTES && !text.contains("\n") &&
                   !text.contains("\r");
        };
        if (pageId == 0 || !validText(source) || !validText(quote) ||
            (supplements ? !oldText.empty() : !validText(oldText) || oldText == quote)) {
            return std::nullopt;
        }
        if (update && ((!supplements && relation != "replaces") || !validText(target))) {
            return std::nullopt;
        }
        Update result {
            .pageId = pageId,
            .source = source,
            .oldText = oldText,
            .quote = quote,
            .target = !update || target == "page" ? AString() : std::move(target),
            .supplements = supplements
        };
        if (stored) {
            if (const auto entries = json["source_entries"].asArrayOpt()) {
                for (const auto& entry : *entries) {
                    if (auto id = entry.asStringOpt();
                        id && !id->empty() &&
                        std::all_of(id->begin(), id->end(), [](char c) { return c >= '0' && c <= '9'; })) {
                        result.sourceEntries << std::move(*id);
                    }
                }
            }
        }
        return result;
    } catch (const AException&) {
        return std::nullopt;
    }
}

}   // namespace

bool isPiece(AStringView piece) {
    return piece.startsWith(PIECE_PREFIX) || piece.startsWith("**Correction:") || piece.startsWith(UPDATE_PREFIX) ||
           piece.startsWith("**Update:");
}

AOptional<Update> fromPiece(AStringView piece) {
    if (piece.startsWith("**") && piece.endsWith("**")) {
        piece = piece.substr(2, piece.size() - 4);
    }
    if (piece.startsWith(UPDATE_PREFIX)) {
        return parse(piece.substr(UPDATE_PREFIX.size()).trim(), true);
    }
    return piece.startsWith(PIECE_PREFIX) ? parse(piece.substr(PIECE_PREFIX.size()).trim(), false) : std::nullopt;
}

AOptional<Update> fromProperty(AStringView line) {
    if (line.startsWith(UPDATE_PROPERTY)) {
        return parse(line.substr(UPDATE_PROPERTY.size()).trim(), true, true);
    }
    return line.startsWith(PROPERTY_PREFIX) ? parse(line.substr(PROPERTY_PREFIX.size()).trim(), false) : std::nullopt;
}

AString property(const Update& correction) {
    AJson::Array entries;
    for (const auto& id : correction.sourceEntries) {
        entries << id;
    }
    return AString(UPDATE_PROPERTY) + " " +
           AJson::toString(AJson::Object {
             { "page_id", correction.pageId },
             { "source", correction.source },
             { "old", correction.oldText },
             { "quote", correction.quote },
             { "target", correction.target.empty() ? AString("page") : correction.target },
             { "relation", correction.supplements ? "supplements" : "replaces" },
             { "source_entries", std::move(entries) },
           });
}

AOptional<std::size_t> uniqueMatch(AStringView note, AStringView oldText) {
    const auto at = note.find(oldText);
    if (oldText.empty() || at == AStringView::npos || note.find(oldText, at + 1) != AStringView::npos) {
        return std::nullopt;
    }
    return at;
}

AString quotedText(const Update& correction) {
    auto quote = correction.quote;
    quote.replaceAll("&", "&amp;");
    quote.replaceAll("<", "&lt;");
    quote.replaceAll(">", "&gt;");
    return quote;
}

AString apply(AStringView note, std::span<const Update> newestFirst) {
    struct Replacement {
        std::size_t begin;
        std::size_t end;
        AString text;
    };
    AVector<Replacement> replacements;
    for (const auto& correction : newestFirst) {
        const auto begin = uniqueMatch(note, correction.oldText);
        if (!begin) {
            continue;
        }
        const auto end = *begin + correction.oldText.size();
        if (std::any_of(replacements.begin(), replacements.end(), [&](const Replacement& replacement) {
                return *begin < replacement.end && replacement.begin < end;
            })) {
            continue;
        }
        replacements << Replacement {
            .begin = *begin,
            .end = end,
            .text = "[Verified update from the subject: «{}»]"_format(quotedText(correction)),
        };
    }
    std::sort(replacements.begin(), replacements.end(), [](const Replacement& a, const Replacement& b) {
        return a.begin < b.begin;
    });
    AString result;
    std::size_t copied = 0;
    for (const auto& replacement : replacements) {
        result += note.substr(copied, replacement.begin - copied);
        result += replacement.text;
        copied = replacement.end;
    }
    result += note.substr(copied);
    return result;
}

}   // namespace memory_update
