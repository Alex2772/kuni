#pragma once

#include "Pages.h"

#include <variant>

class AJson;

namespace page_structure {

constexpr std::size_t REORGANIZE_AT = 4'500;

/** The editor chooses destinations for numbered blocks. The kernel copies the original Markdown. */
struct Move {
    AString title;
    AString topic;
    AString period;
    AString summary;
    AVector<std::size_t> blocks;
};

struct Plan {
    AString overview;
    AVector<Pages::Page> details;
};

[[nodiscard]] AVector<AString> blocks(AStringView body);
[[nodiscard]] AString canonicalTitle(AStringView title);
[[nodiscard]] std::variant<Move, AString> parseMove(const AJson& args, std::size_t blockCount);
[[nodiscard]] std::variant<Plan, AString> prepare(const Pages::Page& source,
                                                  const AVector<AString>& blocks,
                                                  const AVector<Move>& moves,
                                                  const AVector<Pages::Page>& pages);

}   // namespace page_structure
