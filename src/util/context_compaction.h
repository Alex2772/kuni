#pragma once

#include "IOpenAIChat.h"

#include <algorithm>

namespace util {

/**
 * Returns the oldest prefix that can be summarized while retaining six recent
 * messages and never splitting a contiguous group of tool replies from the
 * assistant message that introduced them.
 */
inline size_t compactableContextPrefixSize(const IOpenAIChat::Session& context, size_t maxPrefix) {
    constexpr size_t recentMessages = 6;
    size_t firstRetained = context.size() > recentMessages ? context.size() - recentMessages : 0;
    firstRetained = std::min(firstRetained, maxPrefix);
    while (firstRetained > 0 && context[firstRetained].role == IOpenAIChat::Message::Role::TOOL) {
        --firstRetained;
    }
    return firstRetained;
}

inline size_t compactableContextPrefixSize(const IOpenAIChat::Session& context) {
    return compactableContextPrefixSize(context, context.size());
}

}   // namespace util
