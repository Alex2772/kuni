#pragma once

#include "AUI/Common/ADeque.h"
#include "AUI/Logging/ALogger.h"
#include "AUI/Thread/AMutex.h"
#include "Diary.h"
#include "IOpenAIChat.h"

/**
 * @brief Mandatory compact diary injection ("what she suddenly remembers").
 * @details
 * On every build() the tail of the supplied conversation is embedded, the diary is queried and the
 * most related entries are formatted as compact cards. The caller prepends the result to the
 * content of the last message of the conversation - never into the system prompt or earlier
 * messages: the start of the context is never changed.
 *
 * Alex2772 (10 Dec 2026): the injection is mandatory and lives in code, not in a prompt: Kuni
 * recalls without deciding to call a tool. It is compact and budgeted because injecting whole
 * entries bloated the context (see misc.diary_injection_max_chars). Firing it exactly once per
 * incoming message - never between the tool calls of one turn - is the caller's duty.
 *
 * Alex2772 (10 Dec 2026): a card lives exactly one turn. The caller prepends it with
 * prependCards(), keeps the exact text and removes it with stripCards() before the next injection
 * and before every dump. Stale cards would eat the context budget, drift the next query towards
 * what was remembered before (the query embeds the conversation tail) and be copied into the diary
 * as new entries by the dump.
 *
 * Alex2772 (20 Dec 2026): the embedding of the conversation tail is the weakest trigger there is
 * (measured on production logs: only ~10% of its cards clearly help the reply). Pages named in the
 * incoming message are the strongest one (70% of the turns where memory was needed and the message
 * named the page) - with misc.diary_injection_names (off by default) the page whose title or alias the
 * message names is injected as a <diary_page> card first, before the entry cards. The previous turn's
 * own reasoning clearly helps on 46% of the yes-turns where it fires - with
 * misc.diary_injection_reasoning (off by default) the first assistant message with a reasoning between
 * the previous user message and the incoming one is embedded separately and at most one entry card is
 * placed before the message-probe cards. The reasoning is never mixed into
 * the message probe: see the comment in contextEmbedding. The cards block stays one block: every
 * trigger feeds it, and the whole block is still prepended once per incoming message.
 *
 * Knobs (misc.diary_injection_*) are read live from the config; every trigger is off by default:
 * misc.diary_injection_max_entries = 0 turns the message-embedding trigger off, and the name and
 * the reasoning triggers are off by default too (misc.diary_injection_names,
 * misc.diary_injection_reasoning). enabled()
 * is true when any trigger is on and the diary is not empty; when it is false, build() returns an
 * empty string without touching the embedding
 * endpoint. With max_entries = 0 and the name trigger on, only page cards are built and no
 * message-embedding request is made. misc.diary_injection_max_age_days (0, the default, meaning no
 * limit) caps how old an entry card may be - the entry cards of both probes; the page cards are
 * unaffected. Usage counters and the diary cache are left untouched.
 *
 * One instance owns one cooldown ring (misc.diary_injection_cooldown): the same entry - or page,
 * keyed so a page cannot collide with an entry id - is not injected again within this many
 * consecutive injections. Share the instance per conversation (Worker) or per server (proxy_server)
 * to make the cooldown work across consecutive builds.
 */
class DiaryInjection {
public:
    struct Init {
        Diary& diary;

        /**
         * @brief Embedding provider for the query.
         */
        IOpenAIChat& openAI;

        /**
         * @brief Destination of the injection logs.
         */
        ALogger& logger = ALogger::global();
    };

    DiaryInjection(Init init) : mDiary(init.diary), mOpenAI(init.openAI), mLogger(init.logger) {}

    /**
     * @brief Prepends the cards to a message content: the cards go in front of what was said.
     * @return the new content. The caller keeps the exact cards text to strip them back out with
     *         stripCards() once the turn is over.
     */
    [[nodiscard]]
    static AString prependCards(AStringView cards, AStringView content) {
        AString result;
        result += cards;
        result += content;
        return result;
    }

    /**
     * @brief The exact inverse of prependCards().
     * @details
     * Removes the cards from the content only when the content still starts with that exact text:
     * a message typed by a human that merely looks like a card is never touched. Whatever was
     * appended to the message after the injection (system reminders, tool-call rollbacks) is
     * preserved.
     */
    [[nodiscard]]
    static AString stripCards(AStringView cards, AStringView content) {
        if (content.startsWith(cards)) {
            return AString(content.substr(cards.length()));
        }
        return AString(content);
    }

    /**
     * @brief True when the injection would run: enabled by the config and the diary is not empty.
     */
    [[nodiscard]]
    bool enabled() const;

    /**
     * @brief Builds the cards for the given conversation.
     * @param recentMessages the recent conversation as it is sent to the LLM. System messages are
     *        ignored: the query is the embedding of the contents of the last three conversation
     *        messages, and every conversation message is checked for verbatim duplicates.
     * @return the cards text, empty when the feature is off or nothing qualifies.
     */
    AFuture<AString> build(IOpenAIChat::Session recentMessages);

private:
    Diary& mDiary;
    IOpenAIChat& mOpenAI;
    ALogger& mLogger;

    /**
     * @brief Ids of the recently injected diary entries, ordered by injection time.
     * @details
     * Acts as the cooldown window (misc.diary_injection_cooldown): the same entry is not injected
     * again within this many injections. Guarded by mCooldownLock: the proxy serves client requests
     * on several threads.
     */
    ADeque<AString> mRecentlyInjected;
    ASpinlockMutex mCooldownLock;
};
