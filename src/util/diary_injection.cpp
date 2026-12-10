//
// The mandatory compact diary injection ("what she suddenly remembers") shared by Worker (Telegram
// mode) and proxy_server (proxy mode). See DiaryInjection.
//

#include "diary_injection.h"

#include <AUI/Util/Assert.h>
#include <algorithm>

#include <range/v3/all.hpp>

#include "config.h"

static constexpr auto LOG_TAG = "DiaryInjection";

namespace {

/**
 * @brief Fixed per-card overhead on top of the body excerpt: the opening tag (entry id and
 * relatedness), the entry_read/entry_search pointer line, the closing tag and newlines.
 * @details
 * Together with the excerpt budget it bounds the whole injection by
 * maxEntries * (maxChars + INJECTION_CARD_FIXED_OVERHEAD) characters. Includes headroom for entry
 * ids longer than the usual unix-seconds ones.
 */
constexpr size_t INJECTION_CARD_FIXED_OVERHEAD = 160;

/**
 * @brief Clips UTF-8 text to maxBytes without leaving a partial multibyte sequence at the end.
 */
AStringView clipUtf8(AStringView s, size_t maxBytes) {
    if (s.length() <= maxBytes) {
        return s;
    }
    auto clipped = s.substr(0, maxBytes);
    while (!clipped.empty() && (static_cast<unsigned char>(clipped.back()) & 0xC0) == 0x80) {
        // drop continuation bytes of a split multibyte sequence
        clipped.remove_suffix(1);
    }
    if (!clipped.empty() && (static_cast<unsigned char>(clipped.back()) & 0xC0) == 0xC0) {
        // drop the dangling lead byte as well
        clipped.remove_suffix(1);
    }
    return clipped;
}

/**
 * @brief Formats one compact "sudden memory" card.
 * @details
 * The first line acts as a title and shares the maxChars budget with the body excerpt, so a card
 * never exceeds maxChars + INJECTION_CARD_FIXED_OVERHEAD characters.
 */
AString diaryInjectionCard(const Diary::EntryEx& entry, double relatedness, size_t maxChars) {
    const auto body = AStringView(entry.freeformBody.bytes());
    const auto newlinePos = body.find('\n');
    const auto firstLine = clipUtf8(body.substr(0, newlinePos), maxChars);
    // the excerpt of the rest of the body gets whatever is left of the maxChars budget
    const auto excerpt =
        clipUtf8(newlinePos == AStringView::NPOS ? AStringView {} : body.substr(newlinePos + 1),
                 maxChars - std::min(firstLine.length(), maxChars));

    AString result;
    result += "<diary_entry id={} rel={:.2f}>\n"_format(entry.id, relatedness);
    if (!firstLine.empty()) {
        result += AString(firstLine) + "\n";
    }
    if (!excerpt.empty()) {
        result += AString(excerpt) + "\n";
    }
    result += "entry_read({}) opens the full entry; entry_search searches more\n"_format(entry.id);
    result += "</diary_entry>\n";
    return result;
}

/**
 * @brief Embeds the contents of the given messages into a diary query vector.
 */
AFuture<std::valarray<double>> contextEmbedding(ALogger& logger, IOpenAIChat& openAI, ranges::range auto&& rng) {
    logger.trace(LOG_TAG) << "contextEmbedding";
    AString basePrompt;
    AUI_ASSERT(!ranges::empty(rng));
    for (const IOpenAIChat::Message& message : rng) {
        // content only: the model's reasoning fields describe its own train of thought, and mixing
        // them in makes the query drift away from what was actually said.
        if (!basePrompt.empty()) {
            basePrompt += "\n\n---\n\n";
        }
        basePrompt += message.content;
    }
    co_return co_await openAI.embedding({ .config = config().embedding }, basePrompt);
}

}   // namespace

bool DiaryInjection::enabled() const {
    return config().diaryInjectionMaxEntries != 0 && !mDiary.list().empty();
}

AFuture<AString> DiaryInjection::build(IOpenAIChat::Session recentMessages) {
    if (!enabled()) {
        // the knob is 0 (or the diary is empty): no embedding request, context untouched
        co_return "";
    }

    // system messages are not part of the conversation: the Worker's context never contains them,
    // and in proxy mode the hijacked system prompt would drift the query away from what was said.
    // The tail keeps the last three conversation messages, in chronological order.
    ADeque<IOpenAIChat::Message> tail;
    for (const auto& message : recentMessages) {
        if (message.role == IOpenAIChat::Message::Role::SYSTEM_PROMPT) {
            continue;
        }
        tail << message;
        if (tail.size() > 3) {
            tail.pop_front();
        }
    }
    if (tail.empty()) {
        co_return "";
    }

    // query is the embedding of the last three messages' contents
    auto queryVector = co_await contextEmbedding(mLogger, mOpenAI, tail);

    // overfetch so that the cooldown window cannot starve the selection
    const auto cooldown = config().diaryInjectionCooldown;
    auto candidates = co_await mDiary.query(queryVector, { .maxEntryCount = config().diaryInjectionMaxEntries + cooldown });

    // snapshot of the cooldown ring: the proxy serves client requests on several threads, so the
    // ring can be mutated by a concurrent build while we select. The ring itself is only mutated
    // under the lock below; concurrent requests at best get a slightly stale snapshot.
    const auto onCooldown = [&] {
        std::unique_lock lock(mCooldownLock);
        return mRecentlyInjected;
    }();

    const auto maxChars = config().diaryInjectionMaxChars;
    const auto budget = config().diaryInjectionMaxEntries * (maxChars + INJECTION_CARD_FIXED_OVERHEAD);
    AString cards;
    ADeque<AString> injectedNow;
    for (const auto& [entry, relatedness] : candidates) {
        if (injectedNow.size() >= config().diaryInjectionMaxEntries) {
            break;   // at most maxEntries cards
        }
        if (relatedness < double(config().diaryInjectionMinRelatedness)) {
            // candidates are sorted by relatedness descending
            break;
        }
        if (cooldown > 0 && onCooldown.indexOf(entry->id).hasValue()) {
            continue;
        }
        if (entry->freeformBody.contains("｜")) {
            // U+FF5C fullwidth vertical bar is leaked tool-call markup: never inject it
            continue;
        }
        if (ranges::any_of(recentMessages, [&](const IOpenAIChat::Message& m) {
                return m.role != IOpenAIChat::Message::Role::SYSTEM_PROMPT && m.content.contains(entry->freeformBody);
            })) {
            // already in the context verbatim - including it again makes no sense
            continue;
        }
        auto card = diaryInjectionCard(*entry, relatedness, maxChars);
        if (cards.length() + card.length() > budget) {
            break;
        }
        cards += card;
        injectedNow << entry->id;
    }
    {
        std::unique_lock lock(mCooldownLock);
        for (auto& id : injectedNow) {
            mRecentlyInjected << std::move(id);
        }
        while (mRecentlyInjected.size() > cooldown) {
            mRecentlyInjected.pop_front();
        }
    }
    if (cards.empty()) {
        co_return "";
    }
    mLogger.info(LOG_TAG) << "Diary injection: {} card(s); {} chars"_format(injectedNow.size(), cards.length());
    co_return cards;
}
