#pragma once

#include <AUI/Common/ASet.h>
#include <IOpenAIChat.h>

#include <cstdint>
#include <string_view>

namespace llmui {

/**
 * @brief Numeric ids that occur in the context being dumped.
 * @details
 * // Alex2772 (12 Dec 2026): this is the application side's knowledge, and the only place for it. Only this
 * header knows that the dumped context carries Telegram messages with `sender_id="N"`, `chat_id="N"` and
 * `user_id="N"` attributes; the diary and its save path do not know that Telegram exists. The save path
 * (util::diarySaveEntries) receives the resulting numbers as a plain set and validates the `Users:` line of
 * a piece against it — "an id the entry claims must occur in the context that was dumped" — without knowing
 * where the numbers come from. Kuni herself is the part that knows both sides; the ids stay as data, and
 * what they denote is not the diary's business. The set is collected before the model's own answer is
 * appended to the context: the answer may echo the attributes, and an id the model writes itself must not
 * validate itself.
 */
inline ASet<std::int64_t> collectContextIds(const IOpenAIChat::Session& context) {
    constexpr std::string_view ATTRIBUTES[] = { R"(sender_id=")", R"(chat_id=")", R"(user_id=")" };
    ASet<std::int64_t> ids;
    for (const auto& msg : context) {
        const auto text = std::string_view(msg.content.bytes());
        for (const auto& attribute : ATTRIBUTES) {
            for (auto pos = text.find(attribute); pos != std::string_view::npos;
                 pos = text.find(attribute, pos + attribute.size())) {
                auto number = text.substr(pos + attribute.size());
                const bool negative = number.starts_with('-');
                if (negative) {
                    number.remove_prefix(1);
                }
                std::size_t digits = 0;
                while (digits < number.size() && number[digits] >= '0' && number[digits] <= '9') {
                    ++digits;
                }
                if (digits == 0) {
                    continue;
                }
                if (auto id = AString(number.substr(0, digits)).toLong()) {
                    ids << (negative ? -*id : *id);
                }
            }
        }
    }
    return ids;
}

}   // namespace llmui
