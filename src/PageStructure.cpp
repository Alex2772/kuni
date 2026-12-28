#include "PageStructure.h"

#include "Diary.h"
#include "util/frontmatter.h"

#include <AUI/Json/AJson.h>

#include <algorithm>
#include <charconv>

namespace page_structure {
namespace {

constexpr auto STRUCTURE = "diary_structure";
constexpr std::size_t MAX_MOVES = 12;

void appendParagraph(AString& body, AStringView paragraph) {
    if (paragraph.trim().empty()) {
        return;
    }
    if (!body.empty()) {
        body += "\n\n";
    }
    body += paragraph;
}

bool linkableTitle(AStringView title) {
    return !title.empty() && title == Diary::sanitizeFileName(title) && !title.contains('[') &&
           !title.contains(']') && !title.contains('#') && !title.contains('|') &&
           title != "." && title != "..";
}

AOptional<std::size_t> readNumber(std::string_view text) {
    std::size_t number = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
    if (error != std::errc {} || end != text.data() + text.size() || number == 0) {
        return {};
    }
    return number;
}

}   // namespace

AVector<AString> blocks(AStringView body) {
    const auto cleaned = Pages::stripWriteHeaders(body);
    AVector<AString> result;
    AString paragraph;
    char fence = '\0';
    const auto flush = [&] {
        if (!paragraph.trim().empty()) {
            result << AString(AStringView(paragraph).trimRight('\n'));
        }
        paragraph.clear();
    };
    for (const auto& line : cleaned.split('\n')) {
        const auto trimmed = line.trim();
        if (!fence && (trimmed.empty() || line.startsWith('#'))) {
            flush();
        }
        if (!fence && trimmed.empty()) {
            continue;
        }
        paragraph += line;
        paragraph += '\n';
        if (trimmed.startsWith("```") || trimmed.startsWith("~~~")) {
            if (!fence) {
                fence = trimmed.front();
            } else if (fence == trimmed.front()) {
                fence = '\0';
            }
        }
    }
    flush();
    if (result.size() <= 40) {
        return result;
    }
    // Keep headings as boundaries. Coalescing adjacent short paragraphs reduces the number of decisions
    // the editor must make while preserving source text and links inside each block.
    AVector<AString> compact;
    for (auto& block : result) {
        if (compact.empty() || block.startsWith('#') ||
            Pages::bodySize(compact.last()) + 2 + Pages::bodySize(block) > 1'250) {
            compact << std::move(block);
        } else {
            appendParagraph(compact.last(), block);
        }
    }
    return compact;
}

AString canonicalTitle(AStringView title) {
    auto fileName = Diary::sanitizeFileName(title.trim());
    if (fileName.size() < title.trim().size() && fileName.size() >= 78) {
        const auto boundary = fileName.rfind(' ');
        if (boundary != AString::NPOS && boundary >= 60) {
            fileName.resize(boundary);
        }
    }
    return fileName;
}

std::variant<Move, AString> parseMove(const AJson& args, std::size_t blockCount) {
    Move move {
        .title = canonicalTitle(args["title"].asStringOpt().valueOr("")),
        .topic = canonicalTitle(args["topic"].asStringOpt().valueOr("")),
        .period = AString(args["period"].asStringOpt().valueOr("").trim()),
        .summary = AString(args["summary"].asStringOpt().valueOr("").trim()),
    };
    if (!linkableTitle(move.title) || (!move.topic.empty() && !linkableTitle(move.topic))) {
        return AString("invalid-topic-title");
    }
    if (move.period.contains('\n') || move.period.contains('#') || Pages::bodySize(move.period) > 40 ||
        move.summary.empty() || move.summary.contains('\n') || Pages::bodySize(move.summary) > 240) {
        return AString("invalid-overview-label");
    }
    if (move.period.empty()) {
        move.period = "События и темы";
    }
    const auto ranges = args["blocks"].asStringOpt().valueOr("");
    if (ranges.trim().empty()) {
        return AString("no-blocks-selected");
    }
    ASet<std::size_t> included;
    for (const auto& label : ranges.split(',')) {
        const auto separator = label.find('-');
        const auto first = readNumber(AStringView(label).substr(0, separator).trim());
        const auto last = separator == AString::NPOS
            ? first : readNumber(AStringView(label).substr(separator + 1).trim());
        if (!first || !last || *last < *first || *last > blockCount) {
            return AString("invalid-block-range");
        }
        for (auto number = *first; number <= *last; ++number) {
            if (!included.insert(number - 1).second) {
                return AString("duplicate-block");
            }
        }
    }
    for (const auto index : included) {
        move.blocks << index;
    }
    std::ranges::sort(move.blocks);
    return move;
}

std::variant<Plan, AString> prepare(const Pages::Page& source, const AVector<AString>& blocks,
                                  const AVector<Move>& moves, const AVector<Pages::Page>& pages) {
    if (moves.size() > MAX_MOVES) {
        return AString("too-many-detail-pages");
    }
    const auto sourceKey = Diary::foldedNoteName(source.fileName);
    AVector<Pages::Page> details;
    AMap<AString, std::size_t> destinations;
    const auto destination = [&](const AString& title, AStringView role) -> AOptional<std::size_t> {
        const auto key = Diary::foldedNoteName(title);
        if (key == sourceKey) {
            return {};
        }
        if (const auto existing = destinations.find(key); existing != destinations.end()) {
            return details[existing->second].property(STRUCTURE) == role
                ? AOptional<std::size_t>(existing->second) : std::nullopt;
        }
        const auto it = std::ranges::find_if(pages, [&](const auto& page) {
            return Diary::foldedNoteName(page.fileName) == key || Diary::foldedNoteName(page.title) == key;
        });
        if (it != pages.end() && (it->title != title || it->fileName != title || it->id() ||
                                  it->property(STRUCTURE) != role)) {
            return {};
        }
        const auto index = details.size();
        destinations.emplace(key, index);
        details << (it == pages.end() ? Pages::Page { .title = title,
            .properties = { { .key = STRUCTURE, .value = AString(role) } } } : *it);
        return index;
    };

    ASet<std::size_t> moved;
    AMap<AString, AStringVector> outline;
    ASet<AString> outlined;
    for (const auto& move : moves) {
        const auto leaf = destination(move.title, "detail");
        if (!leaf) {
            return AString("detail-title-collision");
        }
        for (const auto index : move.blocks) {
            if (index >= blocks.size() || !moved.insert(index).second) {
                return AString("block-moved-more-than-once");
            }
            if (!details[*leaf].note.contains(blocks[index])) {
                appendParagraph(details[*leaf].note, blocks[index]);
            }
        }
        const auto sourceLink = "[[{}]]"_format(source.fileName);
        if (!details[*leaf].note.contains(sourceLink)) {
            appendParagraph(details[*leaf].note, "Обзор: {}."_format(sourceLink));
        }

        auto indexTitle = move.title;
        const auto topicKey = Diary::foldedNoteName(move.topic);
        const bool sourceIsIndex = topicKey == sourceKey || topicKey == Diary::foldedNoteName(source.title);
        if (!move.topic.empty() && move.topic != move.title && !sourceIsIndex) {
            const auto topic = destination(move.topic, "index");
            if (!topic) {
                return AString("topic-title-collision");
            }
            indexTitle = move.topic;
            const auto parentLink = "[[{}]]"_format(move.topic);
            auto& detailBody = details[*leaf].note;
            if (!detailBody.contains(parentLink)) {
                appendParagraph(detailBody, "Общая тема: {}."_format(parentLink));
            }
            const auto leafLink = "[[{}]]"_format(move.title);
            if (!details[*topic].note.contains(leafLink)) {
                appendParagraph(details[*topic].note, "- {} — {}"_format(leafLink, move.summary));
            }
        }

        if (outlined.insert(Diary::foldedNoteName(indexTitle)).second) {
            outline[move.period] << "- [[{}]] — {}"_format(indexTitle, move.summary);
        }
    }

    Plan plan;
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        if (!moved.contains(i)) {
            appendParagraph(plan.overview, blocks[i]);
        }
    }
    for (const auto& [period, topics] : outline) {
        appendParagraph(plan.overview, "## {}\n{}"_format(period, topics.join("\n")));
    }
    if (plan.overview.empty() || Pages::bodySize(plan.overview) > Pages::MAX_BODY_CODEPOINTS) {
        return AString("overview-over-budget");
    }
    for (const auto& page : details) {
        if (Pages::bodySize(page.note) > Pages::MAX_BODY_CODEPOINTS) {
            return "detail-over-budget: {}"_format(page.title);
        }
    }
    plan.details = std::move(details);
    return plan;
}

}   // namespace page_structure
