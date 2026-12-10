//
// entry_grep: case-insensitive substring search over diary entry bodies (ASCII and Cyrillic).
// Substring rather than regex: the pattern comes from an LLM, and exact matching is easier to get
// right for both sides.
//
// `any_of` widens the search to "any of these words", ranked by how many distinct terms an entry
// contains.
//
// Alex2772 (10 Dec 2026):
// any_of (multi-word probe, ranked by distinct terms matched, then newest first) was added after
// measuring the recall eval: it is the strongest single path into the diary, while a single exact
// phrase is much weaker.
//

#include "entry_grep.h"

#include <algorithm>
#include <range/v3/view/take.hpp>

#include "entry_common.h"

namespace {
constexpr int DEFAULT_MAX_RESULTS = 20;
constexpr int MAX_RESULTS = 50;
constexpr std::size_t LINE_CODEPOINTS = 160;
constexpr std::size_t MIN_PATTERN_CODEPOINTS = 2;

/**
 * @brief The line of `body` that contains the byte at matchPos, trimmed.
 * @details
 * matchPos comes from a search over the case-folded copy; foldCase preserves UTF-8 byte offsets, so
 * the position is valid in the original body as well.
 */
AString firstMatchingLine(AStringView body, std::size_t matchPos) {
    const auto bytes = body.bytes();
    auto lineStart = bytes.rfind('\n', matchPos);
    lineStart = lineStart == std::string_view::npos ? 0 : lineStart + 1;
    auto lineEnd = bytes.find('\n', matchPos);
    if (lineEnd == std::string_view::npos) {
        lineEnd = bytes.size();
    }
    return AStringView(bytes.substr(lineStart, lineEnd - lineStart)).trim(" \t");
}

int countMatches(AStringView foldedBody, AStringView foldedPattern) {
    int count = 0;
    for (auto pos = foldedBody.find(foldedPattern); pos != AString::NPOS; pos = foldedBody.find(foldedPattern, pos + foldedPattern.length())) {
        ++count;
    }
    return count;
}

struct Hit {
    AString id;

    /**
     * Single-pattern mode: number of substring occurrences; any_of mode: number of distinct terms
     * matched. Entries are ranked by it, descending.
     */
    int rank = 0;

    AString firstLine;
};
}   // namespace

OpenAITools::Tool tools::entryGrep(Diary& diary) {
    return {
        .name = "entry_grep",
        .description = "Finds diary entries (long-term memory) containing an exact word, name or phrase, "
                       "case-insensitive (Latin and Cyrillic). Returns the number of matching entries and, "
                       "for each hit, the entry id, the match count and the first matching line. Use it when "
                       "you need an exact match (a nickname, a place, a quote); for recalling by meaning use "
                       "#entry_search. any_of searches for several words at once (\"any of these words\") and "
                       "ranks entries by how many of them they contain - a good first probe when you only "
                       "vaguely remember the topic. Follow up with #entry_read to open an entry in full.",
        .parameters =
            {
                .properties =
                    {
                        {"pattern", {
                                        .type = "string",
                                        .description = "Exact text to look for (one substring), e.g. a name. At least 2 characters. Pass null if you use any_of.",
                                        .nullable = true,
                                    }},
                        {"any_of", {
                                       .type = "array",
                                       .description = "Search for several words at once: an entry matches if it contains at least one of them, and hits are ranked by the number of distinct terms matched. Each term must be at least 2 characters. Pass null to search for a single pattern.",
                                       .nullable = true,
                                       .items = OpenAITools::Tool::Parameters::Property::make({.type = "string"}),
                                   }},
                        {"max_results", {.type = "integer", .description = "Max hits to list, default {}, capped at {}. Pass null for default."_format(DEFAULT_MAX_RESULTS, MAX_RESULTS), .nullable = true}},
                    },
                .required = {"pattern", "any_of", "max_results"},
            },
        .handler = [&diary](OpenAITools::Ctx ctx) -> AFuture<AString> {
            AString pattern;
            if (!entry_tools::isUnset(ctx.args["pattern"])) {
                pattern = ctx.args["pattern"].asStringOpt().valueOrException("pattern must be a string");
            }
            AVector<AString> anyOf;
            if (auto terms = ctx.args["any_of"].asArrayOpt()) {
                for (const auto& term : *terms) {
                    anyOf << term.asStringOpt().valueOrException("any_of must be an array of strings");
                }
            }
            const int maxResults = entry_tools::parseLimit(ctx.args["max_results"], DEFAULT_MAX_RESULTS, MAX_RESULTS);

            if (pattern.empty() && anyOf.empty()) {
                co_return "Pass either a single pattern or a list of any_of terms.";
            }
            if (!pattern.empty() && entry_tools::codepointLength(pattern) < MIN_PATTERN_CODEPOINTS) {
                co_return "Pattern is too short: pass at least {} characters so the search stays meaningful."_format(MIN_PATTERN_CODEPOINTS);
            }
            for (const auto& term : anyOf) {
                if (entry_tools::codepointLength(term) < MIN_PATTERN_CODEPOINTS) {
                    co_return "any_of term \"{}\" is too short: pass at least {} characters so the search stays meaningful."_format(term, MIN_PATTERN_CODEPOINTS);
                }
            }

            const bool multiTerm = !anyOf.empty();
            AVector<AString> foldedTerms;
            for (const auto& term : anyOf) {
                foldedTerms << entry_tools::foldCase(term);
            }
            const auto foldedPattern = pattern.empty() ? AString {} : entry_tools::foldCase(pattern);

            AVector<Hit> hits;
            for (const auto& entry : diary.list()) {
                const auto foldedBody = entry_tools::foldCase(entry.freeformBody);

                // earliest position of the pattern or of any matched term - the first matching line.
                std::size_t firstPos = AString::NPOS;
                if (!foldedPattern.empty()) {
                    firstPos = foldedBody.bytes().find(foldedPattern.bytes());
                    if (firstPos == std::string_view::npos && multiTerm) {
                        // pattern does not match; under any_of it is a required additional filter.
                        continue;
                    }
                }

                int rank = 0;
                if (multiTerm) {
                    for (const auto& foldedTerm : foldedTerms) {
                        auto pos = foldedBody.bytes().find(foldedTerm.bytes());
                        if (pos == std::string_view::npos) {
                            continue;
                        }
                        ++rank;
                        if (firstPos == std::string_view::npos || pos < firstPos) {
                            firstPos = pos;
                        }
                    }
                    if (rank == 0) {
                        continue;
                    }
                } else {
                    rank = countMatches(foldedBody, foldedPattern);
                    if (rank == 0) {
                        continue;
                    }
                }

                hits.push_back({
                    .id = entry.id,
                    .rank = rank,
                    .firstLine = entry_tools::excerpt(firstMatchingLine(entry.freeformBody, firstPos), LINE_CODEPOINTS),
                });
            }

            if (hits.empty()) {
                const AString needleList = multiTerm ? AStringVector(anyOf).join(", ") : pattern;
                co_return "No diary entries contain \"{}\". If you recall by meaning rather than by exact text, try #entry_search."_format(needleList);
            }

            std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
                if (a.rank != b.rank) {
                    return a.rank > b.rank;
                }
                // tie: newest first. Ids grow with time (unix seconds today), so the larger id is the
                // newer entry.
                return a.id > b.id;
            });

            AString out = "<diary_grep";
            if (!pattern.empty()) {
                out += " pattern=\"{}\""_format(pattern);
            }
            if (multiTerm) {
                out += " any_of=\"{}\" terms_total=\"{}\""_format(AStringVector(anyOf).join(", "), anyOf.size());
            }
            out += " entries_matched=\"{}\" shown=\"{}\">\n"_format(hits.size(), std::min<std::size_t>(hits.size(), static_cast<std::size_t>(maxResults)));
            int index = 1;
            for (const auto& hit : hits | ranges::view::take(maxResults)) {
                out += "[{}] id={} {} | {}\n"_format(
                    index++,
                    hit.id,
                    multiTerm ? "terms={}/{}"_format(hit.rank, anyOf.size()) : "matches={}"_format(hit.rank),
                    hit.firstLine);
            }
            out += "</diary_grep>";
            co_return out;
        },
    };
}
