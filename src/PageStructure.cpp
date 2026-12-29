#include "PageStructure.h"

#include "Diary.h"
#include "util/frontmatter.h"
#include "util/page_sections.h"

#include <AUI/Json/AJson.h>

#include <algorithm>
#include <charconv>

namespace page_structure {
namespace {

constexpr auto STRUCTURE = "diary_structure";
constexpr AStringView SEE_ALSO = "## See also";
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

AVector<AString> paragraphs(AStringView body) {
    AVector<AString> result;
    AString paragraph;
    char fence = '\0';
    const auto flush = [&] {
        if (!paragraph.trim().empty()) {
            result << AString(AStringView(paragraph).trimRight('\n'));
        }
        paragraph.clear();
    };
    for (const auto& line : body.split('\n')) {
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
    return result;
}

AString moveRelatedLinksToEnd(AString body) {
    if (!body.contains(SEE_ALSO)) {
        return body;
    }
    AString main;
    AStringVector references;
    for (const auto& paragraph : paragraphs(body)) {
        const auto text = AStringView(paragraph);
        const auto lineEnd = text.find('\n');
        if (text.substr(0, lineEnd).trimRight() != SEE_ALSO) {
            appendParagraph(main, text);
            continue;
        }
        if (lineEnd != AStringView::NPOS) {
            references << AString(text.substr(lineEnd + 1));
        }
    }
    appendParagraph(main, references.join("\n"));
    return main;
}

}   // namespace

AVector<AString> blocks(AStringView body) {
    auto result = paragraphs(Pages::stripWriteHeaders(body));
    if (result.size() <= 40) {
        return result;
    }
    // Keep headings as boundaries. Coalescing adjacent short paragraphs reduces the number of decisions
    // the editor must make while preserving source text and links inside each block.
    const auto intro = introductionBlocks(result);
    AVector<AString> compact;
    for (auto& block : result) {
        if (compact.size() <= intro || block.startsWith('#') ||
            Pages::bodySize(compact.last()) + 2 + Pages::bodySize(block) > 1'250) {
            compact << std::move(block);
        } else {
            appendParagraph(compact.last(), block);
        }
    }
    return compact;
}

std::size_t introductionBlocks(const AVector<AString>& blocks) {
    const auto section = std::ranges::find_if_not(blocks, page_sections::isProse);
    // Consecutive prose before the first section is the lead. On unsectioned pages keep the first paragraph.
    const auto end = section == blocks.end() && !blocks.empty() ? blocks.begin() + 1 : section;
    std::size_t size = 0;
    for (auto it = blocks.begin(); it != end; ++it) {
        size += Pages::bodySize(*it) + (it == blocks.begin() ? 0 : 2);
        if (size > page_sections::INTRODUCTION_CODEPOINTS) {
            return static_cast<std::size_t>(it - blocks.begin());
        }
    }
    return static_cast<std::size_t>(end - blocks.begin());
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
        .topicSummary = AString(args["topic_summary"].asStringOpt().valueOr("").trim()),
    };
    if (!linkableTitle(move.title) || (!move.topic.empty() && !linkableTitle(move.topic))) {
        return AString("invalid-topic-title");
    }
    if (move.period.contains('\n') || move.period.contains('#') || Pages::bodySize(move.period) > 40 ||
        move.summary.empty() || move.summary.contains('\n') || Pages::bodySize(move.summary) > 240 ||
        move.topicSummary.contains('\n') || Pages::bodySize(move.topicSummary) > 240) {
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
                                  const AVector<Move>& moves, const AVector<Pages::Page>& pages,
                                  Validation validation, AStringView introduction) {
    if (moves.size() > MAX_MOVES) {
        return AString("too-many-detail-pages");
    }
    const auto introBlocks = introductionBlocks(blocks);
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
    AMap<AString, AString> topicTitles;
    for (const auto& move : moves) {
        const auto leaf = destination(move.title, "detail");
        if (!leaf) {
            return AString("detail-title-collision");
        }
        for (const auto index : move.blocks) {
            if (index < introBlocks) {
                return "introduction-must-stay: keep blocks 1-{} on the overview"_format(introBlocks);
            }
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

        const auto topicKey = Diary::foldedNoteName(move.topic);
        const bool sourceIsIndex = topicKey == sourceKey || topicKey == Diary::foldedNoteName(source.title);
        // An existing index can already have other children outside this batch.
        const bool sharedTopic = !move.topic.empty() && topicKey != Diary::foldedNoteName(move.title) &&
            !sourceIsIndex && (std::ranges::any_of(moves, [&](const Move& other) {
                return Diary::foldedNoteName(other.topic) == topicKey &&
                       Diary::foldedNoteName(other.title) != Diary::foldedNoteName(move.title);
            }) || std::ranges::any_of(pages, [&](const auto& page) {
                return Diary::foldedNoteName(page.fileName) == topicKey && page.property(STRUCTURE) == "index";
            }));
        if (sharedTopic) {
            const auto topic = destination(move.topic, "index");
            if (!topic) {
                return AString("topic-title-collision");
            }
            topicTitles.try_emplace(topicKey, move.topic);
            const auto parentLink = "[[{}]]"_format(move.topic);
            auto& detailBody = details[*leaf].note;
            if (!detailBody.contains(parentLink)) {
                appendParagraph(detailBody, "Общая тема: {}."_format(parentLink));
            }
            const auto leafLink = "[[{}]]"_format(move.title);
            if (!details[*topic].note.contains(leafLink)) {
                appendParagraph(details[*topic].note, "- {} — {}"_format(leafLink, move.summary));
            }
            if (!move.topicSummary.empty() && outlined.insert(topicKey).second) {
                outline[move.period] << "- [[{}]] — {}"_format(move.topic, move.topicSummary);
            }
            continue;
        }

        if (outlined.insert(Diary::foldedNoteName(move.title)).second) {
            outline[move.period] << "- [[{}]] — {}"_format(move.title, move.summary);
        }
    }
    for (auto& page : details) {
        page.note = moveRelatedLinksToEnd(std::move(page.note));
        const auto size = Pages::bodySize(page.note);
        if (size > Pages::MAX_BODY_CODEPOINTS) {
            return "detail-over-budget: {} ({} / {} characters). Use a different destination or fewer blocks."_format(
                page.title, size, Pages::MAX_BODY_CODEPOINTS);
        }
    }

    Plan plan { .details = std::move(details) };
    if (validation == Validation::DRAFT) {
        return plan;
    }
    if (introBlocks == 0) {
        if (!page_sections::isProse(introduction) || introduction.contains('\n') ||
            Pages::bodySize(introduction) > page_sections::INTRODUCTION_CODEPOINTS) {
            return AString("missing-introduction: write a short factual paragraph before the links");
        }
        appendParagraph(plan.overview, introduction.trim());
    }
    for (const auto& [key, title] : topicTitles) {
        if (!outlined.contains(key)) {
            return "missing-topic-summary: {}"_format(title);
        }
    }

    for (std::size_t i = 0; i < blocks.size(); ++i) {
        if (!moved.contains(i)) {
            appendParagraph(plan.overview, blocks[i]);
        }
    }
    for (const auto& [period, topics] : outline) {
        appendParagraph(plan.overview, "## {}\n{}"_format(period, topics.join("\n")));
    }
    plan.overview = moveRelatedLinksToEnd(std::move(plan.overview));
    if (plan.overview.empty() || Pages::bodySize(plan.overview) > Pages::MAX_BODY_CODEPOINTS) {
        return AString("overview-over-budget");
    }
    return plan;
}

}   // namespace page_structure
