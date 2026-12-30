//
// The mandatory compact diary injection ("what she suddenly remembers") shared by Worker (Telegram
// mode) and proxy_server (proxy mode). See DiaryInjection.
//

#include "diary_injection.h"

#include <AUI/Util/Assert.h>
#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>

#include <range/v3/all.hpp>

#include "config.h"
#include "PageEvidence.h"
#include "PageLifecycle.h"
#include "tools/page_common.h"
#include "tools/search_passage.h"
#include "util/context_dedup.h"
#include "util/cosine_similarity.h"
#include "util/frontmatter.h"
#include "util/stop_words.h"
#include "util/tokenize.h"

static constexpr auto LOG_TAG = "DiaryInjection";

namespace {

/**
 * @brief Fixed per-card overhead on top of the body excerpt: the opening tag (entry id and
 * relatedness), the diary_read/diary_search pointer line, the closing tag and newlines.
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
 * @brief Fixed per-card overhead of a page card on top of the note excerpt: the opening tag (title),
 *       the diary_read pointer line, the closing tag and newlines. Includes headroom for long titles.
 * @details
 * Together with the excerpt budget it bounds the whole page-cards block by
 * MAX_PAGE_CARDS * (nameChars + PAGE_CARD_FIXED_OVERHEAD) characters; the block is additive to the
 * entry-card budget.
 */
constexpr size_t PAGE_CARD_FIXED_OVERHEAD = 256;

/**
 * @brief At most this many page cards one build produces, however many pages the message names.
 */
constexpr size_t MAX_PAGE_CARDS = 2;

/**
 * @brief A page name shorter than this many codepoints never triggers a page card: a short name would
 *       match half of the dictionary (the same guard linkifyCandidates applies).
 */
constexpr std::size_t MIN_TRIGGER_NAME_CODEPOINTS = 5;

/**
 * @brief A page name of this many codepoints and up to {@link MIN_TRIGGER_NAME_CODEPOINTS} - 1 (so 3-4) can
 *       still fire a page card - through the page-rank confirmation of the short-alias trigger, never
 *       outright: a 3-4 codepoint ordinary word matched alone reads as the person's name only about 60% of
 *       the time. Below this many codepoints the whole-word scan drowns in ordinary words of the language.
 */
constexpr std::size_t MIN_SHORT_ALIAS_CODEPOINTS = 3;

/**
 * @brief The cooldown-ring key of a page: the `page/` prefix a file stem (and so an entry id) can never
 *       carry, so a page cannot collide with an entry in the shared ring.
 */
AString pageCooldownKey(const Pages::Page& page) { return "page/{}"_format(page.fileName); }

/**
 * @brief The text the page-name scan runs over: every `<…>` tag removed - the attributes of a sender
 *       name or of an injected block included - and every <system_reminder>…</system_reminder> block
 *       with its text, so nothing but what was actually said can trigger a page card.
 * @details
 * Tags are well-formed in this codebase (`<message sender="…">`, `<chat … />`); a `<` with no `>` after
 * it drops the rest of the text, which only narrows the scan. A <page> block rides inside the incoming
 * message when the chat-open injection puts the chat's page there (see page_injection::injectPages): a
 * page its text mentions was never measured to trigger, and the tag removal alone would leave its text
 * standing - the block goes whole.
 */
AString stripTags(AStringView message, bool stripInlineTags = true) {
    constexpr std::string_view PAGE_OPEN = "<page ";
    constexpr std::string_view PAGE_CLOSE = "</page>";
    constexpr std::string_view REMINDER_OPEN = "<system_reminder>";
    constexpr std::string_view REMINDER_CLOSE = "</system_reminder>";
    constexpr std::string_view INSTRUCTIONS_OPEN = "<instructions>";
    constexpr std::string_view INSTRUCTIONS_CLOSE = "</instructions>";
    const auto bytes = message.bytes();
    AString result;
    result.reserve(bytes.size());
    std::size_t copied = 0;
    for (std::size_t i = 0; i < bytes.size();) {
        const auto start = i;
        if (bytes.substr(i).starts_with(PAGE_OPEN)) {
            // a whole page block is injected context, not something that was said: the text goes with it
            const auto close = bytes.find(PAGE_CLOSE, i);
            i = close == std::string_view::npos ? bytes.size() : close + PAGE_CLOSE.length();
        } else if (bytes.substr(i).starts_with(REMINDER_OPEN)) {
            // the whole block is scaffolding, not something that was said: the text goes with the tags
            const auto close = bytes.find(REMINDER_CLOSE, i);
            i = close == std::string_view::npos ? bytes.size() : close + REMINDER_CLOSE.length();
        } else if (bytes.substr(i).starts_with(INSTRUCTIONS_OPEN)) {
            const auto close = bytes.find(INSTRUCTIONS_CLOSE, i);
            i = close == std::string_view::npos ? bytes.size() : close + INSTRUCTIONS_CLOSE.length();
        } else if (stripInlineTags && bytes[i] == '<') {
            const auto close = bytes.find('>', i);
            i = close == std::string_view::npos ? bytes.size() : close + 1;
        } else {
            ++i;
            continue;
        }
        // the span up to the dropped markup, then the markup itself is skipped: byte spans, never single
        // bytes - a raw byte is not a codepoint
        result += AString(bytes.substr(copied, start - copied));
        copied = i;
    }
    return result + AString(bytes.substr(copied));
}

/** Strip generated visual descriptions, keeping actual text and voice transcriptions. */
AString withoutMediaDescriptions(AStringView message) {
    const auto bytes = message.bytes();
    AString result;
    std::size_t copied = 0;
    for (auto begin = bytes.find('<'); begin != std::string_view::npos;) {
        const auto end = bytes.find('>', begin + 1);
        if (end == std::string_view::npos) {
            break;
        }
        auto tag = bytes.substr(begin + 1, end - begin - 1);
        if (tag.ends_with(" description") && !tag.starts_with('/')) {
            tag.remove_suffix(std::string_view(" description").size());
            const auto closing = "</{}>"_format(AStringView(tag));
            const auto close = bytes.find(closing.bytes(), end + 1);
            if (close != std::string_view::npos) {
                result += AString(bytes.substr(copied, begin - copied));
                copied = close + closing.length();
                begin = bytes.find('<', copied);
                continue;
            }
        }
        begin = bytes.find('<', end + 1);
    }
    result += AString(bytes.substr(copied));
    return result;
}

/** A flag in a message tag, outside quoted attributes. */
bool unreadMessage(std::string_view tag) {
    for (std::size_t i = 0; i < tag.size(); ++i) {
        if (tag[i] == '"') {
            const auto close = tag.find('"', i + 1);
            if (close == std::string_view::npos) {
                return false;
            }
            i = close;
        } else if (tag.substr(i).starts_with(" unread") &&
                   (i + 7 == tag.size() || tag[i + 7] == ' ')) {
            return true;
        }
    }
    return false;
}

/** The latest incoming speaker's unread text. Older conversation remains available to the model. */
AString spokenText(AStringView notification) {
    auto bytes = notification.bytes();
    if (notification.trim().startsWith("<your_diary_page")) {
        return {};
    }
    const auto history = bytes.find("You see last messages:");
    const bool telegramHistory = history != std::string_view::npos &&
                                 bytes.substr(0, history).find("Your own user_id = ") != std::string_view::npos;
    if (history != std::string_view::npos) {
        bytes.remove_prefix(history);
    }
    if (const auto instructions = bytes.find("<instructions>"); instructions != std::string_view::npos) {
        bytes = bytes.substr(0, instructions);
    }
    struct SpokenMessage {
        AString text;
        AString sender;
    };
    AVector<SpokenMessage> messages;
    for (auto begin = bytes.find("<message "); begin != std::string_view::npos;) {
        const auto start = bytes.find('>', begin);
        const auto end = start == std::string_view::npos ? start : bytes.find("</message", start + 1);
        if (end == std::string_view::npos) {
            break;
        }
        const auto tag = bytes.substr(begin, start - begin);
        if (!telegramHistory || unreadMessage(tag)) {
            AString sender;
            constexpr std::string_view SENDER = " sender_id=\"";
            if (const auto pos = tag.find(SENDER); pos != std::string_view::npos) {
                const auto value = tag.substr(pos + SENDER.size());
                sender = AString(value.substr(0, value.find('"')));
            }
            const auto text = withoutMediaDescriptions(AStringView(bytes.substr(start + 1, end - start - 1)));
            messages << SpokenMessage { .text = AString(stripTags(text).trim()), .sender = std::move(sender) };
        }
        begin = bytes.find("<message ", end + 1);
    }
    if (messages.empty()) {
        return telegramHistory ? AString {} : AString(stripTags(withoutMediaDescriptions(notification)).trim());
    }
    auto start = messages.size() - 1;
    // Two unread messages from the same sender cover a short follow-up to a question.
    if (start > 0 && messages[start - 1].sender == messages.back().sender) {
        --start;
    }
    AString result;
    for (auto i = start; i < messages.size(); ++i) {
        if (messages[i].text.empty()) {
            continue;
        }
        if (!result.empty()) {
            result += "\n";
        }
        result += messages[i].text;
    }
    return result;
}

/** Require lexical evidence beyond the page's name for weaker semantic matches. */
bool sharesTopicWord(const Pages::Page& page, AStringView message) {
    const auto pageWords = util::tokenize(page.note);
    auto nameWords = util::tokenize(page.title);
    for (const auto& alias : page.aliases) {
        const auto words = util::tokenize(alias);
        nameWords.insert(words.begin(), words.end());
    }
    std::size_t topics = 0;
    std::size_t matches = 0;
    for (const auto& word : util::tokenize(message)) {
        if (entry_tools::codepointLength(word) < 4 || util::STOP_WORDS.contains(word)) {
            continue;
        }
        ++topics;
        if (nameWords.contains(word)) {
            continue;
        }
        if (pageWords.contains(word) ||
            (config().searchInflection && std::any_of(pageWords.begin(), pageWords.end(), [&](const AString& term) {
                return util::wordStartsWithAStem(term, word);
            }))) {
            ++matches;
        }
    }
    return matches > 0 && matches * 5 >= topics;
}

ASet<AString> recallTopicWords(AStringView text) {
    auto words = util::tokenize(util::foldCase(text));
    std::erase_if(words, [](const AString& word) {
        return entry_tools::codepointLength(word) < 4 || util::STOP_WORDS.contains(word);
    });
    return words;
}

struct AuthorTopic {
    std::int64_t author;
    AStringView text;
    bool fromEarlierMessage = false;
};

AOptional<AuthorTopic> authorTopic(const AVector<page_injection::RecallMessage>& history) {
    const auto latest = std::find_if(history.rbegin(), history.rend(), [](const auto& message) {
        return message.unread && !message.fromCharacter;
    });
    if (latest == history.rend() || latest->senderId == 0 || latest->text.empty()) {
        return {};
    }
    if (recallTopicWords(latest->text).size() >= 2) {
        return AuthorTopic { .author = latest->senderId, .text = latest->text };
    }

    // A short answer addressed to the character can borrow the topic from her preceding question.
    const auto question = std::next(latest);
    const auto words = util::tokenize(util::foldCase(latest->text));
    if (question == history.rend() || !question->fromCharacter || !question->text.contains('?') ||
        !(words.contains("тебя") || words.contains("тебе") || words.contains("you"))) {
        return {};
    }
    const auto questionWords = recallTopicWords(question->text);
    if (questionWords.size() < 2) {
        return {};
    }
    const auto earlier = std::find_if(std::next(question), history.rend(), [&](const auto& message) {
        if (message.senderId != latest->senderId || message.fromCharacter) {
            return false;
        }
        const auto candidateWords = recallTopicWords(message.text);
        return ranges::count_if(questionWords, [&](const auto& word) { return candidateWords.contains(word); }) >= 2;
    });
    if (earlier == history.rend()) {
        return {};
    }
    return AuthorTopic { .author = latest->senderId, .text = earlier->text, .fromEarlierMessage = true };
}

AStringView workingMemory(AStringView prompt) {
    constexpr std::string_view OPEN = "<things_to_remember>";
    constexpr std::string_view CLOSE = "</things_to_remember>";
    auto bytes = prompt.bytes();
    auto start = bytes.rfind(OPEN);
    if (start == std::string_view::npos) {
        return {};
    }
    start += OPEN.size();
    const auto end = bytes.find(CLOSE, start);
    if (end == std::string_view::npos) {
        return {};
    }
    return AStringView(bytes.substr(start, end - start));
}

/**
 * @brief Byte offset of the first whole-word occurrence of the folded name in the folded text; npos when
 *       the name does not occur as whole words.
 * @details
 * A letter or a digit adjacent on either side breaks the match (util::isWordCodepoint, any script).
 * util::foldCase folds ASCII and Cyrillic preserving byte offsets, so a position found here is valid in
 * the source text.
 */
std::size_t findWholeWord(std::string_view foldedText, std::string_view foldedName) {
    for (auto pos = foldedText.find(foldedName); pos != std::string_view::npos; pos = foldedText.find(foldedName, pos + 1)) {
        const auto end = pos + foldedName.length();
        const bool leftIsWord = pos > 0 && util::isWordCodepoint(page_tools::codepointBefore(foldedText, pos));
        const bool rightIsWord = end < foldedText.size() && util::isWordCodepoint(page_tools::decodeCodepoint(foldedText, end));
        if (!leftIsWord && !rightIsWord) {
            return pos;
        }
    }
    return std::string_view::npos;
}

/**
 * @brief A page the incoming message names: the page and the byte offset of its first whole-word name.
 */
struct NamedPage {
    const Pages::Page* page = nullptr;
    std::size_t position = 0;

    /**
     * @brief The matching name is 3-4 codepoints long: a candidate of the page-rank confirmation, never an
     *       outright fire of the names trigger.
     */
    bool shortAlias = false;
    bool singleWord = false;
};

/**
 * @brief The pages of the listing the message names, split by the length window of the matching name.
 */
struct NamedPages {
    ASet<AString> mentions;

    /**
     * @brief Pages named by a title or alias of at least {@link MIN_TRIGGER_NAME_CODEPOINTS} codepoints: the
     *       names trigger fires for these outright.
     */
    AVector<NamedPage> regular;

    /**
     * @brief Pages named only by a title or alias of {@link MIN_SHORT_ALIAS_CODEPOINTS}..
     *       {@link MIN_TRIGGER_NAME_CODEPOINTS} - 1 codepoints: the candidates of the short-alias
     *       confirmation. A page the message also names by a long name stays out - the names trigger has
     *       already got it.
     */
    AVector<NamedPage> shortAliases;
};

/**
 * @brief The pages of the listing the message names, in order of first occurrence, one entry per page.
 * @details
 * Titles and aliases of at least {@link MIN_SHORT_ALIAS_CODEPOINTS} codepoints are matched whole-word
 * and case-insensitively over the message with the tags stripped; matches of at least {@link
 * MIN_TRIGGER_NAME_CODEPOINTS} codepoints land in {@link NamedPages::regular}, the shorter ones (3-4
 * codepoints) in {@link NamedPages::shortAliases}. When several pages claim one spelling, the page that
 * the most notes link to wins - the diary_find_pages ordering; a tie keeps the pages-folder order. The returned
 * pointers point into `pages`: the caller holds the listing alive while it reads them.
 */
NamedPages namedPages(Diary& diary, const AVector<Pages::Page>& pages, AStringView message) {
    struct Occurrence {
        const Pages::Page* page;
        std::size_t position;
        AString foldedName;
        bool shortAlias;
    };

    const auto foldedText = util::foldCase(stripTags(message));
    AVector<Occurrence> occurrences;
    for (const auto& page : pages) {
        ASet<AString> seen;   // one occurrence per spelling of this page's names
        auto consider = [&](AStringView name) {
            const auto length = entry_tools::codepointLength(name);
            if (length < MIN_SHORT_ALIAS_CODEPOINTS) {
                return;
            }
            const auto foldedName = util::foldCase(name);
            if (!seen.insert(foldedName).second) {
                return;
            }
            if (auto pos = findWholeWord(foldedText.bytes(), foldedName.bytes()); pos != std::string_view::npos) {
                occurrences << Occurrence { .page = &page,
                                            .position = pos,
                                            .foldedName = std::move(foldedName),
                                            .shortAlias = length < MIN_TRIGGER_NAME_CODEPOINTS };
            }
        };
        consider(page.title);
        for (const auto& alias : page.aliases) {
            consider(alias);
        }
    }
    if (occurrences.empty()) {
        return {};
    }

    // one spelling claimed by several pages (an alias two pages carry, or a title of one page that is an
    // alias of another): resolve it the way diary_find_pages ranks its matches - the most linked page first, the
    // pages-folder order on a tie. The counts cost one pass over the listings; a build with no contested
    // name pays nothing.
    AMap<AString, AVector<const Pages::Page*>> claimants;
    for (const auto& occurrence : occurrences) {
        claimants[occurrence.foldedName] << occurrence.page;
    }
    const auto contestedWinner = [&]() -> AMap<AString, const Pages::Page*> {
        if (std::any_of(claimants.begin(), claimants.end(), [](const auto& pair) { return pair.second.size() > 1; })) {
            AMap<AString, const Pages::Page*> winners;
            const auto counts = page_tools::inboundLinkCounts(diary);
            for (const auto& [name, claimantPages] : claimants) {
                if (claimantPages.size() < 2) {
                    continue;
                }
                const Pages::Page* winner = nullptr;
                int bestCount = -1;
                for (const auto* claimant : claimantPages) {
                    const auto it = counts.find(claimant->title);
                    const auto count = it == counts.end() ? 0 : it->second;
                    if (count > bestCount) {
                        winner = claimant;
                        bestCount = count;
                    }
                }
                winners[name] = winner;
            }
            return winners;
        }
        return {};
    }();
    if (!contestedWinner.empty()) {
        occurrences.erase(
            std::remove_if(
                occurrences.begin(),
                occurrences.end(),
                [&](const Occurrence& occurrence) {
                    const auto it = contestedWinner.find(occurrence.foldedName);
                    return it != contestedWinner.end() && it->second != occurrence.page;
                }),
            occurrences.end());
    }

    std::stable_sort(occurrences.begin(), occurrences.end(), [](const Occurrence& a, const Occurrence& b) {
        return a.position < b.position;
    });
    NamedPages result;
    ASet<const Pages::Page*> taken;
    for (const auto& occurrence : occurrences) {
        result.mentions << occurrence.foldedName;
        if (occurrence.shortAlias) {
            continue;   // the long names go first: a page named by both never short-fires
        }
        if (!taken.insert(occurrence.page).second) {
            continue;   // the page is named through several spellings: the first occurrence counts
        }
        result.regular << NamedPage { .page = occurrence.page, .position = occurrence.position,
                                      .singleWord = util::tokenize(occurrence.foldedName).size() == 1 };
    }
    for (const auto& occurrence : occurrences) {
        if (!occurrence.shortAlias || !taken.insert(occurrence.page).second) {
            continue;
        }
        result.shortAliases << NamedPage { .page = occurrence.page, .position = occurrence.position };
    }
    return result;
}

/**
 * @brief One page card: the beginning of the note and a diary_read pointer.
 * @details
 * Alex2772 (20 Dec 2026): the card must not be a <page>…</page> block - the repeat rules behind
 * misc.tools_dedup (util/context_dedup.h) treat a complete <page> block in the context as a fully opened
 * page and would answer a real diary_read with "already in the context above". <diary_page> is the
 * injection's own tag, unknown to the readers.
 *
 * Alex2772 (20 Dec 2026): the excerpt is entry_tools::excerpt - the same codepoint-budgeted formatter
 * the chat-open page injection uses - not a byte clip: diary_injection_name_chars is measured and
 * documented in characters.
 */
AString pageCard(const Pages& pages, const Pages::Page& page, std::size_t maxChars) {
    const auto excerpt = entry_tools::excerpt(pages.noteForModel(page), maxChars);
    AString result;
    result += "<diary_page title=\"{}\">\n"_format(page.title);
    if (!excerpt.empty()) {
        result += excerpt + "\n";
    }
    result += "diary_read(\"{}\") opens the full page\n"_format(page.title);
    result += "</diary_page>\n";
    return result;
}

struct RecentEvidence {
    AString entryId;
    AString card;
};

bool entryTooOld(const Diary::EntryEx& entry, std::int64_t now, std::int64_t maxAgeDays) {
    if (maxAgeDays == 0) {
        return false;
    }
    const auto date = page_lifecycle::entryDateUnix(entry);
    return !date || (now - *date) / 86'400 > maxAgeDays;
}

AString evidenceLine(const Diary& diary, const Diary::EntryEx& entry) {
    return "[[{}]] — {}\n"_format(entry.fileStemOrId(),
        entry_tools::excerpt(entry_tools::singleLine(diary.entryTextForModel(entry)), 180));
}

bool entryEvidenceShown(const Diary& diary, const Diary::EntryEx& entry, const IOpenAIChat::Session& context) {
    const auto line = evidenceLine(diary, entry);
    const auto entryTag = "<diary_entry id={} "_format(entry.id);
    const auto bareEntryTag = "<diary_entry id={}>"_format(entry.id);
    return ranges::any_of(context, [&](const IOpenAIChat::Message& message) {
        return message.role != IOpenAIChat::Message::Role::SYSTEM_PROMPT &&
               (message.content.contains(line) || (!entry.freeformBody.empty() && message.content.contains(entry.freeformBody)) ||
                ((message.content.contains(entryTag) || message.content.contains(bareEntryTag)) &&
                 message.content.contains("</diary_entry>")));
    });
}

/** Recent evidence from entries explicitly linking to a semantically recalled page. */
AFuture<AOptional<RecentEvidence>> recentPageEvidence(
    Diary& diary, const Pages::Page& page, const std::valarray<double>& query, const IOpenAIChat::Session& context, const ADeque<AString>& onCooldown) {
    const auto related = co_await page_tools::recentLinkedEntries(diary, page, query);
    if (related.empty()) {
        co_return std::nullopt;
    }
    // Keep the freshest match even when deduplicating: an older version of the same fact may be stale.
    const auto& entry = *related.back().entry;
    if (onCooldown.indexOf(entry.id).hasValue() || entryEvidenceShown(diary, entry, context)) {
        co_return std::nullopt;
    }
    co_return RecentEvidence {
        .entryId = entry.id,
        .card = "<recent_diary_entries page=\"{}\">\n{}</recent_diary_entries>\n"_format(page.title, evidenceLine(diary, entry)),
    };
}

/**
 * @brief The reasoning text of the previous turn: the FIRST assistant message with a non-empty
 *       reasoning standing strictly between the previous user message and the incoming one; empty when
 *       there is none.
 * @details
 * The last message of the conversation is the incoming one. A turn ends with a wait/pause tool call, so
 * the last assistant message before the incoming one is usually the short "I'll wait" thought - the
 * reasoning that measured useful (46% of the turns where memory was needed) is the model's first
 * reasoning about the previous message. No previous user message, or no reasoning in the window, means
 * no reasoning probe at all.
 */
AString previousTurnReasoning(const IOpenAIChat::Session& session) {
    static constexpr auto NPOS = AStringView::NPOS;
    std::size_t prevUser = NPOS;
    if (session.size() >= 2) {
        // the last user message before the incoming (last) one
        for (std::size_t i = session.size() - 1; i > 0; --i) {
            if (session[i - 1].role == IOpenAIChat::Message::Role::USER) {
                prevUser = i - 1;
                break;
            }
        }
    }
    if (prevUser == NPOS) {
        return {};
    }
    for (std::size_t i = prevUser + 1; i + 1 < session.size(); ++i) {
        const auto& message = session[i];
        if (message.role != IOpenAIChat::Message::Role::ASSISTANT) {
            continue;
        }
        if (auto reasoning = ReasoningRecall::textOf(message); !reasoning.empty()) {
            return AString(reasoning);
        }
    }
    return {};
}

/**
 * @brief Formats one compact "sudden memory" card.
 * @details
 * The first line acts as a title and shares the maxChars budget with the body excerpt, so a card
 * never exceeds maxChars + INJECTION_CARD_FIXED_OVERHEAD characters.
 */
AString diaryInjectionCard(const Diary& diary, const Diary::EntryEx& entry, double relatedness, size_t maxChars) {
    const auto projected = diary.entryTextForModel(entry);
    const auto body = AStringView(projected);
    const auto newlinePos = body.find('\n');
    const auto firstLine = clipUtf8(body.substr(0, newlinePos), maxChars);
    // the excerpt of the rest of the body gets whatever is left of the maxChars budget
    const auto excerpt = clipUtf8(
        newlinePos == AStringView::NPOS ? AStringView {} : body.substr(newlinePos + 1),
        maxChars - std::min(firstLine.length(), maxChars));

    AString result;
    result += "<diary_entry id={} rel={:.2f}>\n"_format(entry.id, relatedness);
    if (!firstLine.empty()) {
        result += AString(firstLine) + "\n";
    }
    if (!excerpt.empty()) {
        result += AString(excerpt) + "\n";
    }
    result += "diary_read({}) opens the full entry; diary_search searches more\n"_format(entry.id);
    result += "</diary_entry>\n";
    return result;
}

bool matchesQuestionTerm(const ASet<AString>& words, const search_passage::TermVariants& term) {
    if (words.contains(term.term)) {
        return true;
    }
    // The stems are already computed for the passage. The ordered word set lets us check only
    // words with that prefix, instead of constructing a stem list for every word in the diary.
    for (const auto& stem : term.stems) {
        for (auto word = words.lower_bound(stem); word != words.end() && word->startsWith(stem); ++word) {
            if (util::stemContinuesWithALetter(*word, 0, stem.size())) {
                return true;
            }
        }
    }
    return false;
}

AStringView questionCore(AStringView foldedQuestion) {
    constexpr AStringView PREFACES[] = {
        "а если не секрет", "если не секрет", "можно спросить", "if you don't mind me asking",
    };
    for (const auto prefix : PREFACES) {
        if (foldedQuestion.starts_with(prefix)) {
            const auto tail = foldedQuestion.substr(prefix.size()).trim();
            if (tail.starts_with(',') || tail.starts_with(':')) {
                return tail.substr(1).trim();
            }
        }
    }
    return foldedQuestion;
}

bool matchesQuestionSubject(AStringView folded, const search_passage::TermVariants& subject) {
    return ranges::any_of(subject.spellings, [&](const AString& spelling) {
        return !spelling.empty() && findWholeWord(folded.bytes(), spelling.bytes()) != std::string_view::npos;
    });
}

struct NamedQuestionPassage {
    AStringView text;
    std::size_t subject;
    AVector<AString> topics;
};

/** A name and a topic must occur in the same sentence or line of the entry. */
AOptional<NamedQuestionPassage> namedQuestionPassage(
    AStringView body, const AVector<search_passage::TermVariants>& subjects,
    const AVector<search_passage::TermVariants>& topics) {
    const auto folded = util::foldCase(body);
    const auto findSubject = [&](AStringView text) {
        return ranges::find_if(subjects, [&](const auto& subject) { return matchesQuestionSubject(text, subject); });
    };
    if (findSubject(folded) == subjects.end()) {
        return {};
    }
    const auto bytes = AStringView(folded).bytes();
    for (std::size_t start = 0; start < bytes.size();) {
        auto end = bytes.find_first_of("\n.!?", start);
        while (end != std::string_view::npos && bytes[end] != '\n' && end + 1 < bytes.size() &&
               !util::isSpaceAscii(bytes[end + 1])) {
            end = bytes.find_first_of("\n.!?", end + 1);
        }
        const auto next = end == std::string_view::npos ? bytes.size() : end + 1;
        const auto fragment = AStringView(bytes.substr(start, next - start));
        if (const auto subject = findSubject(fragment); subject != subjects.end()) {
            const auto words = util::tokenize(fragment);
            AVector<AString> matches;
            for (const auto& topic : topics) {
                if (matchesQuestionTerm(words, topic)) {
                    matches << topic.term;
                }
            }
            if (!matches.empty()) {
                return NamedQuestionPassage { .text = body.substr(start, next - start).trim(),
                                              .subject = static_cast<std::size_t>(subject - subjects.begin()),
                                              .topics = std::move(matches) };
            }
        }
        start = next;
    }
    return {};
}

constexpr std::size_t MAX_DETAIL_DIGESTS = 64;
constexpr std::size_t MAX_DETAIL_ENTRIES = 128;

AVector<page_view::Source> linkedDetailSources(Diary& diary,
                                               const Pages::Page& page,
                                               const IOpenAIChat::Session& context,
                                               const ADeque<AString>& onCooldown) {
    AVector<page_view::Source> result;
    const auto& stale = diary.memoryUpdates().entryAnchors;
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    ASet<AString> seenEntries;
    const auto addEntry = [&](AStringView name) {
        const auto entry = diary.entryByNoteName(name);
        if (!entry || result.size() >= MAX_DETAIL_ENTRIES || !seenEntries.insert(entry->id).second ||
            stale.contains(entry->id) || !diary.entryClarification(*entry).empty() || page_tools::isMemoryUpdate(*entry) ||
            entryTooOld(*entry, now, static_cast<std::int64_t>(config().diaryInjectionMaxAgeDays)) ||
            entry->freeformBody.contains("｜") || onCooldown.indexOf(entry->id).hasValue() ||
            entryEvidenceShown(diary, *entry, context)) {
            return;
        }
        result << page_view::Source { .note = entry->fileStemOrId(), .text = entry->freeformBody };
    };

    const auto links = Diary::foldedLinkTargets(page.note);
    if (links.empty()) {
        return result;
    }
    const auto digests = diary.digests().list();
    AMap<AString, std::size_t> digestByName;
    for (std::size_t i = 0; i < digests.size(); ++i) {
        digestByName.try_emplace(context_dedup::noteNameKey(digests[i].id), i);
        digestByName.try_emplace(context_dedup::noteNameKey(digests[i].fileName), i);
    }
    AVector<std::size_t> queue;
    ASet<std::size_t> seenDigests;
    const auto addDigest = [&](AStringView name, int belowLevel) {
        const auto it = digestByName.find(context_dedup::noteNameKey(name));
        if (it != digestByName.end() && digests[it->second].level < belowLevel &&
            queue.size() < MAX_DETAIL_DIGESTS && seenDigests.insert(it->second).second) {
            queue << it->second;
        }
    };
    for (const auto& link : links) {
        const auto reference = context_dedup::parseNoteReference(link);
        if (reference.kind == context_dedup::NoteKind::PAGE) {
            continue;
        }
        if (reference.kind != context_dedup::NoteKind::DIGEST) {
            addEntry(reference.name);
        }
        if (reference.kind != context_dedup::NoteKind::ENTRY) {
            addDigest(reference.name, std::numeric_limits<int>::max());
        }
    }
    for (std::size_t cursor = 0; cursor < queue.size() && result.size() < MAX_DETAIL_ENTRIES; ++cursor) {
        const auto& digest = digests[queue[cursor]];
        for (const auto& source : Digests::classifySources(diary, digests, digest)) {
            if (source.kind == Digests::Source::Kind::ENTRY) {
                addEntry(source.noteName);
            } else if (source.kind == Digests::Source::Kind::DIGEST) {
                addDigest(source.id, digest.level);
            }
        }
    }
    return result;
}

/** Search where a positively named page cites its evidence, even when the overview mentions the topic. */
AOptional<RecentEvidence> linkedQuestionEvidence(Diary& diary,
                                                 const AVector<Pages::Page>& pages,
                                                 AStringView message,
                                                 AStringView cards,
                                                 const ADeque<AString>& thisTurn,
                                                 const IOpenAIChat::Session& context,
                                                 const ADeque<AString>& onCooldown) {
    const auto questionEnd = message.rfind('?');
    const auto budget = config().diaryInjectionMaxChars;
    if (questionEnd == AStringView::NPOS || budget == 0) {
        return {};
    }
    const auto query = util::foldCase(message.substr(0, questionEnd));
    const auto isNamed = [&](const Pages::Page& page) {
        const auto name = util::foldCase(page.title);
        return !name.empty() && findWholeWord(query.bytes(), name.bytes()) != std::string_view::npos;
    };
    const auto page = std::ranges::find_if(pages, isNamed);
    if (page == pages.end() || std::ranges::count_if(pages, isNamed) != 1) {
        return {};
    }
    const auto title = util::foldCase(page->title);
    const bool bareSingleWord = !title.contains(' ') && !thisTurn.indexOf(pageCooldownKey(*page)).hasValue() &&
        !query.contains("\"{}\""_format(title)) && !query.contains("«{}»"_format(title));

    auto subjectWords = util::tokenize(title);
    for (const auto& alias : page->aliases) {
        const auto words = util::tokenize(alias);
        subjectWords.insert(words.begin(), words.end());
    }
    auto topics = search_passage::queryTerms(questionCore(query), config().searchInflection);
    std::erase_if(topics, [&](const auto& term) {
        return util::STOP_WORDS.contains(term.term) || subjectWords.contains(term.term) ||
               (entry_tools::codepointLength(term.term) < 3 && !Digests::isAllDigits(term.term));
    });
    if (topics.empty()) {
        return {};
    }

    const auto sources = linkedDetailSources(diary, *page, context, onCooldown);
    const auto passages = page_evidence::passagesFor(*page, pages, sources);
    const auto shown = Diary::foldedNoteName(stripTags(cards));
    struct Candidate {
        std::reference_wrapper<const page_evidence::Passage> passage;
        AVector<std::size_t> terms;
        std::size_t exactTerms = 0;
    };
    AVector<Candidate> candidates;
    AVector<std::size_t> frequency(topics.size(), 0);
    for (const auto& passage : passages) {
        const auto folded = Diary::foldedNoteName(passage.text);
        if (shown.contains(folded) || entry_tools::codepointLength(passage.text) > budget) {
            continue;
        }
        AVector<std::size_t> matched;
        for (std::size_t i = 0; i < topics.size(); ++i) {
            if (search_passage::containsVariant(folded, topics[i])) {
                matched << i;
                ++frequency[i];
            }
        }
        if (!matched.empty()) {
            const auto words = util::tokenize(folded);
            const auto exact = std::ranges::count_if(matched, [&](std::size_t i) { return words.contains(topics[i].term); });
            candidates << Candidate { .passage = std::cref(passage), .terms = std::move(matched),
                                      .exactTerms = static_cast<std::size_t>(exact) };
        }
    }
    AOptional<std::size_t> best;
    double bestScore = 0;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const auto& hit = candidates[i];
        double score = 0.5 * double(hit.exactTerms);
        for (const auto term : hit.terms) {
            score += std::log1p(double(passages.size()) / double(frequency[term]));
        }
        const bool rare = std::ranges::any_of(hit.terms, [&](std::size_t term) {
            return entry_tools::codepointLength(topics[term].term) >= 5 &&
                   frequency[term] <= std::max<std::size_t>(1, passages.size() / 8);
        });
        const bool enoughEvidence = bareSingleWord ? hit.exactTerms >= 2 : hit.terms.size() >= 2 || rare;
        if (enoughEvidence && score > bestScore) {
            best = i;
            bestScore = score;
        }
    }
    if (!best) {
        return {};
    }
    const auto& picked = candidates[*best].passage.get();
    const auto source = diary.entryByNoteName(picked.note);
    if (!source) {
        return {};
    }
    return RecentEvidence {
        .entryId = source->id,
        .card = "<diary_entry id={}>\n{}\ndiary_read({}) opens the full entry\n</diary_entry>\n"_format(
            source->id, picked.text, source->id),
    };
}

/** Raw evidence for a factual question. Named questions require evidence that links the mention and the topic.
 * Unnamed questions use a rare literal term as an anchor. Neither route establishes numeric page identity. */
AFuture<AOptional<RecentEvidence>> questionEvidence(
    Diary& diary,
    IOpenAIChat& openAI,
    AOptional<std::valarray<double>> query,
    AStringView message,
    const ASet<AString>& mentionedNames,
    AStringView cards,
    const IOpenAIChat::Session& context,
    const ADeque<AString>& onCooldown) {
    const auto questionEnd = message.bytes().rfind('?');
    if (questionEnd == std::string_view::npos || config().diaryInjectionMaxChars == 0) {
        co_return std::nullopt;
    }
    const auto foldedQuestion = util::foldCase(message.substr(0, questionEnd).trim());
    const auto core = questionCore(foldedQuestion);
    AVector<search_passage::TermVariants> subjects;
    ASet<AString> subjectWords;
    for (const auto& name : mentionedNames) {
        if (findWholeWord(core.bytes(), name.bytes()) != std::string_view::npos) {
            subjects << search_passage::makeTermVariants(name);
            const auto words = util::tokenize(name);
            subjectWords.insert(words.begin(), words.end());
        }
    }
    auto terms = search_passage::queryTerms(core, config().searchInflection);
    const auto usableTerm = [&](const search_passage::TermVariants& term) {
        const auto minLength = subjects.empty() ? 4u : 3u;
        return entry_tools::codepointLength(term.term) >= minLength && !util::STOP_WORDS.contains(term.term) &&
               !subjectWords.contains(term.term);
    };
    if (!subjects.empty() && ranges::none_of(terms, usableTerm)) {
        subjects.clear();
        subjectWords.clear();
    }
    const auto cardText = stripTags(cards);
    const auto cardWords = subjects.empty() ? util::tokenize(cardText) : ASet<AString>();
    std::erase_if(terms, [&](const search_passage::TermVariants& term) {
        return !usableTerm(term) || matchesQuestionTerm(cardWords, term);
    });
    if (terms.empty() || (!subjects.empty() && namedQuestionPassage(cardText, subjects, terms))) {
        co_return std::nullopt;
    }

    // Count document frequency before applying the semantic filter: a generic conversational word
    // should not turn a question into a diary lookup just because it occurs in the closest entry.
    AMap<AString, int> termDf;
    AMap<AString, AVector<AString>> matches;
    for (const auto& entry : diary.list()) {
        if (!subjects.empty()) {
            if (auto passage = namedQuestionPassage(entry.freeformBody, subjects, terms)) {
                for (const auto& topic : passage->topics) {
                    ++termDf[topic];
                }
                matches[entry.id] = std::move(passage->topics);
            }
            continue;
        }
        const auto words = util::tokenize(entry.freeformBody);
        for (const auto& term : terms) {
            if (matchesQuestionTerm(words, term)) {
                ++termDf[term.term];
                matches[entry.id] << term.term;
            }
        }
    }
    const auto maxFrequency = std::max<std::size_t>(3, diary.list().size() / 20);
    const auto rareEnough = [&](const auto& pair) { return std::size_t(pair.second) <= maxFrequency; };
    if (matches.empty() || (subjects.empty() && ranges::none_of(termDf, rareEnough))) {
        co_return std::nullopt;
    }
    if (!query) {
        query = co_await openAI.embedding({ .config = config().embedding }, AString(message));
    }
    if (query->size() == 0) {
        co_return std::nullopt;
    }
    const auto now =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const auto maxAgeDays = std::int64_t(config().diaryInjectionMaxAgeDays);
    const auto related = co_await diary.query(
        *query,
        {
          .maxEntryCount = 10,
          .filter =
              [&](const Diary::EntryEx& entry) {
                  const auto it = matches.find(entry.id);
                  return it != matches.end() && !entryTooOld(entry, now, maxAgeDays) &&
                         !entry.freeformBody.contains("｜") &&
                         (!subjects.empty() || ranges::any_of(it->second, [&](const AString& term) {
                              return std::size_t(termDf.at(term)) <= maxFrequency;
                          }));
              },
        });
    if (related.empty() || related.front().relatedness < config().diaryInjectionMinRelatedness) {
        co_return std::nullopt;
    }
    // Among nearly equally relevant results, prefer the latest recorded fact.
    const auto closeEnd = std::find_if(related.begin(), related.end(), [&](const auto& hit) {
        return hit.relatedness < std::max<double>(config().diaryInjectionMinRelatedness, related.front().relatedness - 0.04);
    });
    const auto best = std::max_element(related.begin(), closeEnd, [](const auto& a, const auto& b) {
        return page_lifecycle::entryDateUnix(*a.entry).valueOr(0) < page_lifecycle::entryDateUnix(*b.entry).valueOr(0);
    });
    const auto& entry = *best->entry;
    if (onCooldown.indexOf(entry.id).hasValue() || entryEvidenceShown(diary, entry, context)) {
        co_return std::nullopt;
    }
    const auto projected = diary.entryTextForSearch(entry);
    AStringView source = projected;
    auto matchedTerms = matches.at(entry.id);
    AVector<search_passage::TermVariants> matchedVariants;
    AOptional<NamedQuestionPassage> namedPassage;
    if (!subjects.empty()) {
        namedPassage = namedQuestionPassage(projected, subjects, terms);
        if (!namedPassage) {
            co_return std::nullopt;
        }
        source = namedPassage->text;
        matchedTerms = std::move(namedPassage->topics);
        for (const auto& topic : matchedTerms) {
            termDf.try_emplace(topic, 1);
        }
    }
    for (const auto& term : terms) {
        if (matchedTerms.contains(term.term)) {
            matchedVariants << term;
        }
    }
    if (namedPassage) {
        const auto& subject = subjects[namedPassage->subject];
        matchedTerms << subject.term;
        matchedVariants << subject;
        termDf.try_emplace(subject.term, 1);
    }
    auto lines = search_passage::termLines(source, matchedVariants);
    if (lines.empty()) {
        co_return std::nullopt;
    }
    if (!entry_tools::titlePartOfName(entry.fileStemOrId()).empty()) {
        for (auto& line : lines) {
            line.titleLine = line.start == 0;
        }
    }
    const auto clarification = diary.entryClarification(entry);
    const auto reserved = entry_tools::codepointLength(clarification);
    const auto budget = static_cast<std::size_t>(config().diaryInjectionMaxChars);
    if (!clarification.empty() && reserved >= budget) {
        co_return std::nullopt;
    }
    const auto passage = search_passage::hitPassage(lines, matchedTerms, matchedVariants, termDf, 3, budget - reserved);
    if (passage.empty()) {
        co_return std::nullopt;
    }
    if (namedPassage && !namedQuestionPassage(passage.replacedAll("**", ""), subjects, terms)) {
        co_return std::nullopt;
    }
    co_return RecentEvidence {
        .entryId = entry.id,
        .card =
            "<diary_entry id={} rel={:.2f}>\n{}\ndiary_read({}) opens the full entry; diary_search searches more\n</diary_entry>\n"_format(
                entry.id, best->relatedness, clarification + passage, entry.id),
    };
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

/**
 * @brief The page cards of one build and what they registered in the cooldown ring.
 */
struct PageCards {
    AString cards;

    /**
     * @brief Cooldown-ring keys of the injected pages (see pageCooldownKey).
     */
    AVector<AString> cooldownKeys;

    std::size_t count = 0;
};

/**
 * @brief Whether a page may be carded now: the guards the page triggers share - the incoming message does not
 *       already carry the page as a <page> block, not already opened in the context (a complete diary_read
 *       result is there), no leaked tool-call markup in the note, the note not in the context verbatim, not on
 *       cooldown.
 */
bool pageCardAllowed(
    const Pages::Page& page,
    AStringView incoming,
    const AMap<AString, AString>& opened,
    const IOpenAIChat::Session& recentMessages,
    const ADeque<AString>& onCooldown) {
    if (incoming.contains("<page title=\"{}\""_format(page.title)) ||
        incoming.contains("<diary_page title=\"{}\""_format(page.title)) ||
        context_dedup::pageShown(recentMessages, page.title)) {
        // Alex2772 (22 Dec 2026): the chat-open injection has already put this page into the message as a
        // <page> block (the block is written unescaped, see page_injection::injectPages): a card of the same
        // page would repeat it, and the verbatim-note guard below does not catch a block truncated by
        // misc.page_injection_max_chars or sharing its budget with another page - in production that is
        // every turn of such a chat.
        return false;
    }
    if (context_dedup::anyNameOpened(opened, [&] {
            AVector<AString> names;
            names << context_dedup::noteNameKey(page.title);
            names << context_dedup::noteNameKey(page.fileName);
            for (const auto& alias : page.aliases) {
                names << context_dedup::noteNameKey(alias);
            }
            return names;
        }())) {
        // a diary_read result is already in the context: the card would repeat it
        return false;
    }
    if (page.note.contains("｜")) {
        // U+FF5C fullwidth vertical bar is leaked tool-call markup: never inject it
        return false;
    }
    if (!page.note.empty() && ranges::any_of(recentMessages, [&](const IOpenAIChat::Message& m) {
            return m.role != IOpenAIChat::Message::Role::SYSTEM_PROMPT && m.content.contains(page.note);
        })) {
        // the page's text is already in the context verbatim - including it again makes no sense
        return false;
    }
    if (onCooldown.indexOf(pageCooldownKey(page)).hasValue()) {
        return false;
    }
    return true;
}

/**
 * @brief The page cards of the names trigger: the pages the incoming message names by a long name, with the
 *       guards applied ({@link pageCardAllowed}), at most MAX_PAGE_CARDS.
 */
PageCards buildPageCards(
    const Pages& pages, const NamedPages& named, AStringView incoming, const IOpenAIChat::Session& recentMessages,
    const ADeque<AString>& onCooldown) {
    if (!config().diaryInjectionNames) {
        return {};
    }
    const auto opened = context_dedup::openedNotes(recentMessages);
    const auto maxChars = config().diaryInjectionNameChars;
    PageCards result;
    for (const auto& longNamed : named.regular) {
        if (result.count >= MAX_PAGE_CARDS) {
            break;
        }
        const auto& page = *longNamed.page;
        if (!pageCardAllowed(page, incoming, opened, recentMessages, onCooldown)) {
            continue;
        }
        result.cards += pageCard(pages, page, maxChars);
        result.cooldownKeys << pageCooldownKey(page);
        ++result.count;
    }
    return result;
}

using page_tools::RankedPage;
using page_tools::rankAllPages;

struct AuthorPageRecall {
    RankedPage result;
    std::valarray<double> query;
};

AFuture<AOptional<AuthorPageRecall>> authorPageRecall(
    Diary& diary, IOpenAIChat& openAI, const AVector<Pages::Page>& pages,
    const AVector<RankedPage>& ranking, AuthorTopic topic) {
    constexpr double MIN_UNSCOPED_COSINE = 0.40;
    constexpr double MIN_AUTHOR_COSINE = 0.55;
    constexpr double MIN_LEAD = 0.015;
    const auto sameId = [&](const Pages::Page& page) { return page.id() == topic.author; };
    const auto author = ranges::find_if(pages, sameId);
    if (author == pages.end() || std::find_if(std::next(author), pages.end(), sameId) != pages.end()) {
        co_return std::nullopt;
    }
    // The numeric identity selects the author page. Only its explicit backlinks can supply a candidate.
    const auto authorName = Diary::foldedNoteName(author->title);
    const auto authorFile = Diary::foldedNoteName(author->fileName);
    AVector<RankedPage> eligible;
    for (const auto& ranked : ranking) {
        if (!topic.fromEarlierMessage && ranked.cosine < MIN_UNSCOPED_COSINE) {
            break;
        }
        if (ranked.page == &*author || !sharesTopicWord(*ranked.page, topic.text)) {
            continue;
        }
        const auto links = Diary::foldedLinkTargets(ranked.page->note);
        if (links.contains(authorName) || links.contains(authorFile)) {
            eligible << ranked;
        }
    }
    if (eligible.empty()) {
        co_return std::nullopt;
    }

    auto query = co_await openAI.embedding({ .config = config().embedding },
        "Instruct: Retrieve the existing diary page describing this work by the named author.\n"
        "Query: {}: {}"_format(author->title, AString(topic.text)));
    if (query.size() == 0) {
        co_return std::nullopt;
    }
    AOptional<RankedPage> best;
    double runnerUp = 0;
    for (auto candidate : eligible) {
        const auto vector = diary.pageVector(*candidate.page, query.size());
        if (!vector) {
            continue;
        }
        candidate.cosine = util::cosine_similarity(query, *vector);
        if (!best || candidate.cosine > best->cosine) {
            runnerUp = best ? std::max(runnerUp, best->cosine) : runnerUp;
            best = candidate;
        } else {
            runnerUp = std::max(runnerUp, candidate.cosine);
        }
    }
    if (!best || best->cosine < MIN_AUTHOR_COSINE || best->cosine - runnerUp < MIN_LEAD) {
        co_return std::nullopt;
    }
    co_return AuthorPageRecall { .result = *best, .query = std::move(query) };
}

/** A topical page supported by multiple recent matching entries, for questions whose conversational wording
 * weakens the message-vs-page embedding. */
AFuture<AOptional<RankedPage>> recentTopicPage(Diary& diary, const AVector<RankedPage>& rawRanking,
                                              const std::valarray<double>& keywordQuery, AStringView message) {
    if (keywordQuery.size() == 0) {
        co_return std::nullopt;
    }
    const auto cutoff = page_tools::recentEntryCutoff();
    const auto recent = co_await diary.query(keywordQuery, {
        .maxEntryCount = 10,
        .filter = [&](const Diary::EntryEx& entry) {
            return page_lifecycle::entryDateUnix(entry).valueOr(0) >= cutoff && !entry.freeformBody.contains("｜");
        },
    });
    if (recent.empty()) {
        co_return std::nullopt;
    }
    const auto minEvidence = std::max(0.62, recent.front().relatedness - 0.05);
    AMap<AString, int> support;
    AMap<std::int64_t, int> idSupport;
    page_tools::RecentPageActivity activity;
    for (const auto& hit : recent) {
        if (hit.relatedness < minEvidence) {
            continue;
        }
        activity.observe(*hit.entry);
        for (const auto& link : Diary::foldedLinkTargets(hit.entry->freeformBody)) {
            ++support[link];
        }
        for (const auto id : hit.entry->users) {
            ++idSupport[id];
        }
    }
    AOptional<RankedPage> best;
    double bestScore = 0;
    for (const auto& ranked : rawRanking) {
        const auto votes = [&] {
            if (const auto id = ranked.page->id()) {
                const auto it = idSupport.find(*id);
                return it == idSupport.end() ? 0 : it->second;
            }
            const auto it = support.find(util::foldCase(ranked.page->title));
            return it == support.end() ? 0 : it->second;
        }();
        if (ranked.cosine < 0.24 || votes < 2) {
            continue;
        }
        const auto pageVector = diary.pageVector(*ranked.page, keywordQuery.size());
        if (!pageVector) {
            continue;
        }
        const auto cosine = util::cosine_similarity(keywordQuery, *pageVector);
        if (cosine < 0.36 || !sharesTopicWord(*ranked.page, message)) {
            continue;
        }
        const auto score = (cosine + ranked.cosine) / 2 + std::min(votes, 5) * 0.02 + activity.bonus(*ranked.page);
        if (!best || score > bestScore) {
            bestScore = score;
            best = ranked;
        }
    }
    co_return best;
}

/**
 * @brief Rank pages mentioned in the character's working memory. Missing vectors defer the selection until the
 *        shortlist is warm, just like short-alias confirmation.
 */
struct CurrentPageRanking {
    AVector<const Pages::Page*> topical;
    AVector<const Pages::Page*> openEnded;
};

AOptional<CurrentPageRanking> rankCurrentPages(
    Diary& diary,
    const NamedPages& current,
    const std::valarray<double>& raw,
    const std::valarray<double>& instructed,
    const AOptional<AVector<RankedPage>>& allPages) {
    if (raw.size() == 0 || raw.size() != instructed.size()) {
        return std::nullopt;
    }
    struct Ranked {
        const Pages::Page* page;
        double score;
        double instructed;
    };
    AVector<Ranked> ranking;
    for (const auto& named : current.regular) {
        const auto vector = diary.pageVector(*named.page, raw.size());
        if (!vector) {
            return std::nullopt;
        }
        const auto rawCosine = util::cosine_similarity(raw, *vector);
        const auto instructedCosine = util::cosine_similarity(instructed, *vector);
        ranking << Ranked { .page = named.page, .score = 0.75 * rawCosine + 0.25 * instructedCosine, .instructed = instructedCosine };
    }
    std::stable_sort(ranking.begin(), ranking.end(), [](const Ranked& a, const Ranked& b) {
        return a.score > b.score;
    });
    // Alex2772 (23 Dec 2026): a current topic must have some standing among all pages, and the
    // life-activity query must agree. On 60 replayed turns the earlier unrestricted shortlist
    // selected too many cards. The first 40 pages and the instruction floor retain the four
    // indirect project queries while rejecting most of those incidental matches.
    CurrentPageRanking result;
    for (const auto& ranked : ranking) {
        if (allPages && ranked.score >= 0.36 && result.topical.size() < MAX_PAGE_CARDS) {
            const auto rank = ranges::find_if(*allPages, [&](const RankedPage& candidate) {
                return candidate.page == ranked.page;
            });
            const auto position = std::distance(allPages->begin(), rank);
            const auto strongRawRank = position < 15 && ranked.instructed >= 0.32;
            const auto agreedTopic = position < 40 && ranked.score >= 0.39 && ranked.instructed >= 0.38;
            if (rank != allPages->end() && (strongRawRank || agreedTopic)) {
                result.topical << ranked.page;
            }
        }
        if (ranked.score >= 0.25 && result.openEnded.size() < MAX_PAGE_CARDS) {
            result.openEnded << ranked.page;
        }
    }
    return result;
}

}   // namespace

bool DiaryInjection::enabled() const {
    const auto& cfg = config();
    return (cfg.diaryInjectionMaxEntries != 0 || cfg.diaryInjectionNames || cfg.diaryInjectionReasoning ||
            cfg.diaryInjectionShortAliases || cfg.diaryInjectionSemanticPages) &&
           !mDiary.list().empty();
}

void DiaryInjection::startPageVectorWarmup(std::size_t dimension) {
    {
        std::unique_lock lock(mWarmupLock);
        if (mPageVectorWarmupRunning) {
            return;   // a warm-up is already filling the gaps: at most one set of requests in flight
        }
        mPageVectorWarmupRunning = true;
    }
    mAsync << mDiary.warmPageVectors(dimension).onFinally([this] {
        std::unique_lock lock(mWarmupLock);
        mPageVectorWarmupRunning = false;
    });
}

void DiaryInjection::logGateRequestFailure(const AException& e) {
    std::unique_lock lock(mWarmupLock);
    if (!mGateFailedLogged) {
        mGateFailedLogged = true;
        mLogger.warn(LOG_TAG) << "Name confirmation: can't embed the incoming message, the confirmation is skipped "
                                 "for this turn: " << e;
    }
}

AFuture<bool> DiaryInjection::isCurrentLifeQuestion(const std::valarray<double>& query) {
    const auto embedding = config().embedding;
    const auto matches = [&](const AVector<std::valarray<double>>& references) {
        const auto ownLife = std::max(
            { util::cosine_similarity(query, references[0]),
              util::cosine_similarity(query, references[1]),
              util::cosine_similarity(query, references[2]),
              util::cosine_similarity(query, references[3]) });
        const auto otherPerson =
            std::max(util::cosine_similarity(query, references[4]), util::cosine_similarity(query, references[5]));
        return ownLife >= 0.60 && ownLife - otherPerson >= 0.03;
    };
    {
        std::unique_lock lock(mWarmupLock);
        if (mLifeQuestionReferences.size() == 6 && mLifeQuestionReferences.front().size() == query.size() &&
            mLifeQuestionModel == embedding.model && mLifeQuestionEndpoint == embedding.endpoint.baseUrl) {
            co_return matches(mLifeQuestionReferences);
        }
    }
    // Ask about the character's own present life or activity, rather than a similar question about
    // someone else. The same embedding model ranks these examples and the incoming message.
    AVector<std::valarray<double>> references;
    for (
        const auto& text : AVector<AString> {
          "как дела?",
          "чем занимаешься сейчас?",
          "что нового?",
          "как ты?",
          "чем занимается твой друг?",
          "как дела у него?" }) {
        auto reference = co_await mOpenAI.embedding({ .config = embedding }, text);
        if (reference.size() != query.size()) {
            co_return false;
        }
        references << std::move(reference);
    }
    const auto matched = matches(references);
    {
        std::unique_lock lock(mWarmupLock);
        mLifeQuestionModel = embedding.model;
        mLifeQuestionEndpoint = embedding.endpoint.baseUrl;
        mLifeQuestionReferences = std::move(references);
    }
    co_return matched;
}

AFuture<AString> DiaryInjection::build(IOpenAIChat::Session recentMessages, AString systemPrompt,
                                      AVector<page_injection::RecallMessage> recallHistory) {
    if (!enabled()) {
        // every trigger is off (or the diary is empty): no embedding request, context untouched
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

    const auto cooldown = config().diaryInjectionCooldown;
    const auto maxEntries = config().diaryInjectionMaxEntries;

    // both probes start before either is awaited: the coroutines are eager, so the two embedding
    // requests overlap and the reasoning probe adds no wall time. Nothing but frame-owned values
    // crosses a co_await.
    //
    // the message probe: the query is the embedding of the last three messages' contents. The probe is
    // off when maxEntries = 0 (even when another trigger is on): no embedding request is made then.
    AOptional<AFuture<std::valarray<double>>> messageVector;
    if (maxEntries > 0) {
        messageVector = contextEmbedding(mLogger, mOpenAI, tail);
    }

    // the reasoning probe: the previous turn's own train of thought, embedded separately - its knob keeps
    // it out of the message probe's query (see the comment in contextEmbedding). No previous user
    // message, or no reasoning in the window, means no reasoning probe at all.
    AString reasoningText;
    AOptional<AFuture<std::valarray<double>>> reasoningVector;
    if (config().diaryInjectionReasoning) {
        reasoningText = previousTurnReasoning(recentMessages);
        if (!reasoningText.empty()) {
            reasoningVector = mOpenAI.embedding({ .config = config().embedding }, reasoningText);
        }
    }

    // One whole-word scan over the message for both page triggers: the long-name pages of the names trigger
    // and the short-alias candidates of the page-rank confirmation. The listing is held alive here: the named
    // pages point into it. A turn that carries a short-alias candidate needs the message embedding for the
    // rank gate: the gate owns its request over the incoming text - and only that text, the measured rule
    // ranks with the message alone, never with the message probe's three-message vector - started here,
    // before anything is awaited, the way the reasoning probe starts its own. A provider that fails the
    // request outright is tolerated the same way a mid-flight failure is (logGateRequestFailure): the gate
    // is optional by nature, the turn loses its confirmation and nothing else.
    NamedPages named;
    AVector<NamedPage> namesToConfirm;
    AVector<Pages::Page> pages;
    AOptional<AFuture<std::valarray<double>>> nameConfirmationVector;
    // A proxy client may continue an existing turn with a tool result. It is not a new conversation-partner message.
    auto messageText = tail.last().role == IOpenAIChat::Message::Role::USER ? spokenText(tail.last().content) : AString {};
    if (!messageText.empty() &&
        (config().diaryInjectionNames || config().diaryInjectionShortAliases || config().diaryInjectionSemanticPages)) {
        pages = mDiary.pages().list();
        named = namedPages(mDiary, pages, messageText);
        if (config().diaryInjectionShortAliases) {
            namesToConfirm = named.shortAliases;
        }
        if (config().diaryInjectionSemanticPages && config().diaryInjectionNames) {
            // A single word can also appear in ordinary speech. Confirm its page by the same rank gate as short aliases.
            std::erase_if(named.regular, [&](const NamedPage& candidate) {
                if (!candidate.singleWord) {
                    return false;
                }
                namesToConfirm << candidate;
                return true;
            });
        }
        if (!namesToConfirm.empty()) {
            try {
                nameConfirmationVector = mOpenAI.embedding({ .config = config().embedding }, messageText);
            } catch (const AException& e) {
                logGateRequestFailure(e);
            }
        }
    }

    AVector<Diary::EntryExAndRelatedness> candidates;
    if (maxEntries > 0) {
        auto queryVector = co_await *messageVector;

        // overfetch so that the cooldown window cannot starve the selection
        candidates = co_await mDiary.query(queryVector, { .maxEntryCount = maxEntries + cooldown });
    }

    // snapshot of the cooldown ring: the proxy serves client requests on several threads, so the
    // ring can be mutated by a concurrent build while we select. The ring itself is only mutated
    // under the lock below; concurrent requests at best get a slightly stale snapshot.
    const auto onCooldown = [&] {
        std::unique_lock lock(mCooldownLock);
        return mRecentlyInjected;
    }();

    const auto maxChars = config().diaryInjectionMaxChars;
    AString cards;
    ADeque<AString> injectedNow;

    // the pages the incoming message names go first: a page named by the message is the surest trigger
    // there is (measured on production logs: the page card clearly helped on 70% of the turns where
    // memory was needed and the message named a page; the message-embedding cards clearly help on about
    // 10% of all turns whatever their relatedness). Their budget is additive to the entry-card budget.
    std::size_t pageCardCount = 0;
    auto pageCards = buildPageCards(mDiary.pages(), named, tail.last().content, recentMessages, onCooldown);
    cards += pageCards.cards;
    pageCardCount = pageCards.count;
    for (auto& key : pageCards.cooldownKeys) {
        injectedNow << std::move(key);
    }

    // Confirm potentially ambiguous names using the message-vs-page rank. The short-alias trigger
    // uses the same ranking as single-word names when semantic page recall is enabled.
    //
    // Alex2772 (22 Dec 2026): the gate is measured, on 300 real turns: a bare 3-4 codepoint name matched
    // whole-word reads in its ordinary meaning on 12 of the 31 alias turns (~39% wrong loads); with the gate
    // - the aliased page inside the top-k of the message-vs-page cosine ranking (k = 10, every page ranked by
    // the cosine between the embedding of the incoming message and the page's own title+note vector) - the
    // precision was 1.00 (17 of 17 pairs) and the recall 36% of the genuine nickname mentions, and the base
    // signal alone equalled or beat every fusion with lexical or route signals, so v1 needs no lexical index,
    // no route vectors and no model call beyond embeddings.
    std::size_t confirmedNameCardCount = 0;
    AOptional<std::valarray<double>> rawPageQuery;
    AOptional<AVector<RankedPage>> allPageRanking;
    if (nameConfirmationVector) {
        // the query of the gate is the embedding of the incoming message alone - the trigger's own request,
        // started above, before anything was awaited. Never the message probe's three-message vector: that
        // one is a different, unmeasured query, and the rule ranks with the message.
        try {
            rawPageQuery = co_await *nameConfirmationVector;
        } catch (const AException& e) {
            // the gate is optional by nature: the failed request costs this turn its confirmation and
            // nothing else - the message probe above and the entry cards are unaffected (a request refused
            // outright never reaches here: the catch at the creation site answered it)
            logGateRequestFailure(e);
        }

        // the gate ranks every page of the listing, so it needs the full set of page vectors: one missing,
        // stale (a note edited in Obsidian) or of another dimension (the embedding model was switched) and
        // the ranking would be a lottery. Skip the confirmation for this turn - a turn never waits for the
        // whole set - and fill the gaps in the background (at most one warm-up in flight).
        if (rawPageQuery && rawPageQuery->size() != 0) {
            allPageRanking = rankAllPages(mDiary, pages, *rawPageQuery);
            if (!allPageRanking) {
                startPageVectorWarmup(rawPageQuery->size());
                std::unique_lock lock(mWarmupLock);
                if (!mNotWarmLogged) {
                    mNotWarmLogged = true;
                    mLogger.info(LOG_TAG) << "Name confirmation skipped: the page vectors are not warm yet, "
                                             "warming up in the background";
                }
            } else {
                // the candidate pages ranked inside the top-k fire (subject to the names trigger's guards); the
                // rest are left out - the gate is what separates a nickname reading from an ordinary-word one
                const auto opened = context_dedup::openedNotes(recentMessages);
                const auto maxChars = config().diaryInjectionNameChars;
                const auto topK = config().diaryInjectionShortAliasTopK;
                for (const auto& candidate : namesToConfirm) {
                    if (pageCardCount + confirmedNameCardCount >= MAX_PAGE_CARDS) {
                        break;   // the budget is shared with the names trigger
                    }
                    const auto rankIt = ranges::find_if(*allPageRanking, [&](const RankedPage& ranked) {
                        return ranked.page == candidate.page;
                    });
                    AUI_ASSERT(rankIt != allPageRanking->end());   // every listing page is ranked
                    if (std::distance(allPageRanking->begin(), rankIt) >= std::ptrdiff_t(topK) ||
                        (candidate.singleWord && rankIt->cosine < 0.36)) {
                        continue;   // outside the top-k: nothing fires
                    }
                    const auto& page = *candidate.page;
                    if (candidate.singleWord && rankIt->cosine < 0.55 &&
                        util::tokenize(messageText).size() > 1 && !sharesTopicWord(page, messageText)) {
                        continue;
                    }
                    if (!pageCardAllowed(page, tail.last().content, opened, recentMessages, onCooldown)) {
                        continue;
                    }
                    cards += pageCard(mDiary.pages(), page, maxChars);
                    injectedNow << pageCooldownKey(page);
                    ++confirmedNameCardCount;
                }
            }
        }
    }

    std::size_t globalPageRecallCount = 0;
    std::size_t currentPageRecallCount = 0;
    if (config().diaryInjectionSemanticPages && pageCardCount + confirmedNameCardCount == 0 && !messageText.empty() &&
        !pages.empty() && (!nameConfirmationVector || rawPageQuery)) {
        try {
            if (!rawPageQuery) {
                rawPageQuery = co_await mOpenAI.embedding({ .config = config().embedding }, messageText);
            }
            const auto& raw = *rawPageQuery;
            if (!allPageRanking) {
                allPageRanking = rankAllPages(mDiary, pages, raw);
            }
            const auto opened = context_dedup::openedNotes(recentMessages);
            // A shown page can still have relevant entries that have not been shown. Apply the page's
            // repeat guards only to its summary, and keep the evidence's own entry id in the cooldown ring.
            auto injectSemanticPage = [&](const Pages::Page& page, const std::valarray<double>& query) -> AFuture<bool> {
                if (page.note.contains("｜")) {
                    co_return false;
                }
                bool recalled = false;
                if (!injectedNow.indexOf(pageCooldownKey(page)).hasValue() &&
                    pageCardAllowed(page, tail.last().content, opened, recentMessages, onCooldown)) {
                    cards += pageCard(mDiary.pages(), page, config().diaryInjectionNameChars);
                    injectedNow << pageCooldownKey(page);
                    recalled = true;
                }
                if (auto evidence = co_await recentPageEvidence(mDiary, page, query, recentMessages, onCooldown)) {
                    cards += evidence->card;
                    injectedNow << std::move(evidence->entryId);
                    recalled = true;
                }
                co_return recalled;
            };
            // Alex2772 (23 Dec 2026): on 300 real turns, a raw page cosine of at least 0.55 fired 15
            // times; 11 of the 12 judged picks were relevant. Give a clear topical match precedence
            // over the working-memory shortlist, including pages that have not been active recently.
            if (!allPageRanking) {
                if (raw.size() != 0) {
                    startPageVectorWarmup(raw.size());
                }
            } else if (const auto topical = page_tools::freshestRelatedPage(mDiary, *allPageRanking)) {
                if (co_await injectSemanticPage(*topical, raw)) {
                    ++globalPageRecallCount;
                }
            }

            if (globalPageRecallCount == 0 && allPageRanking) {
                if (const auto topic = authorTopic(recallHistory)) {
                    if (const auto associated = co_await authorPageRecall(mDiary, mOpenAI, pages, *allPageRanking, *topic)) {
                        if (co_await injectSemanticPage(*associated->result.page, associated->query)) {
                            ++globalPageRecallCount;
                            mLogger.info(LOG_TAG) << "Contextual page recall: " << associated->result.page->title
                                                  << " cosine=" << associated->result.cosine;
                        }
                    }
                }
            }

            // The Worker supplies its cached system prompt; the proxy carries the system message in its session.
            // The shortlist contains pages already named in the character's working memory, whatever their subject.
            if (systemPrompt.empty()) {
                for (const auto& message : recentMessages) {
                    if (message.role == IOpenAIChat::Message::Role::SYSTEM_PROMPT) {
                        systemPrompt = message.content;
                        break;
                    }
                }
            }
            const auto current = namedPages(mDiary, pages, workingMemory(systemPrompt));
            if (globalPageRecallCount == 0 && !current.regular.empty() && raw.size() != 0) {
                const auto instructed = co_await mOpenAI.embedding(
                    { .config = config().embedding },
                    "Instruct: Retrieve a note about the character’s own life that shares the specific activity "
                    "described by the conversation partner or answers their question about the character.\nQuery: " +
                        messageText);
                const auto ranked = rankCurrentPages(mDiary, current, raw, instructed, allPageRanking);
                if (!ranked) {
                    if (raw.size() == instructed.size()) {
                        startPageVectorWarmup(raw.size());
                    }
                } else {
                    const auto openEnded =
                        ranked->topical.empty() && !ranked->openEnded.empty() && co_await isCurrentLifeQuestion(raw);
                    const auto& selectedPages = openEnded ? ranked->openEnded : ranked->topical;
                    for (const auto* selected : selectedPages) {
                        const auto& page = *selected;
                        if (currentPageRecallCount > 0) {
                            break;
                        }
                        if (!openEnded && !sharesTopicWord(page, messageText)) {
                            continue;
                        }
                        if (co_await injectSemanticPage(page, raw)) {
                            ++currentPageRecallCount;
                        }
                    }
                }
            }
            const auto recentCutoff = page_tools::recentEntryCutoff();
            if (globalPageRecallCount + currentPageRecallCount == 0 && allPageRanking &&
                ranges::any_of(mDiary.list(), [&](const auto& entry) {
                    return page_lifecycle::entryDateUnix(entry).valueOr(0) >= recentCutoff;
                })) {
                AStringVector keywords;
                for (const auto& word : util::tokenize(messageText)) {
                    if (entry_tools::codepointLength(word) >= 3 && !util::STOP_WORDS.contains(word)) {
                        keywords << word;
                    }
                }
                if (!keywords.empty() && !co_await isCurrentLifeQuestion(raw)) {
                    const auto keywordQuery = co_await mOpenAI.embedding({ .config = config().embedding }, keywords.join(" "));
                    if (const auto topic = co_await recentTopicPage(mDiary, *allPageRanking, keywordQuery, messageText)) {
                        if (co_await injectSemanticPage(*topic->page, keywordQuery)) {
                            ++globalPageRecallCount;
                        }
                    }
                }
            }
        } catch (const AException& e) {
            mLogger.warn(LOG_TAG) << "Semantic page injection skipped: " << e;
        }
    }

    // The usual semantic page route is deliberately conservative. A question with strong evidence
    // in the diary itself should still recall that evidence when the cards have not covered its subject.
    std::size_t questionEvidenceCount = 0;
    if (config().diaryInjectionSemanticPages && maxEntries == 0 && messageText.contains("?")) {
        try {
            auto evidence = linkedQuestionEvidence(mDiary, pages, messageText, cards, injectedNow, recentMessages, onCooldown);
            if (!evidence) {
                evidence = co_await questionEvidence(
                    mDiary, mOpenAI, rawPageQuery, messageText, named.mentions, cards, recentMessages, onCooldown);
            }
            if (evidence) {
                cards += evidence->card;
                // A page preview of this entry may have missed the question's subject. The focused
                // passage supplies the missing text, while the cooldown still tracks the entry once.
                if (!injectedNow.indexOf(evidence->entryId).hasValue()) {
                    injectedNow << std::move(evidence->entryId);
                }
                ++questionEvidenceCount;
            }
        } catch (const AException& e) {
            mLogger.warn(LOG_TAG) << "Question evidence skipped: " << e;
        }
    }

    const auto budget = maxEntries * (maxChars + INJECTION_CARD_FIXED_OVERHEAD);

    // the age limit (misc.diary_injection_max_age_days, 0 = no limit) works like the cooldown rule: a
    // filtered candidate is skipped, not a stop, so a younger lower-ranked entry can take its place (the
    // overfetch already exists). An entry dated in the future passes; one whose date cannot be
    // determined is left out. Page cards are unaffected.
    const auto maxAgeDays = std::int64_t(config().diaryInjectionMaxAgeDays);
    const auto now =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();

    AString entryCards;
    std::size_t messageCardCount = 0;
    for (const auto& [entry, relatedness] : candidates) {
        if (messageCardCount >= maxEntries) {
            break;   // at most maxEntries cards
        }
        if (relatedness < double(config().diaryInjectionMinRelatedness)) {
            // candidates are sorted by relatedness descending
            break;
        }
        if (cooldown > 0 && onCooldown.indexOf(entry->id).hasValue()) {
            continue;
        }
        if (injectedNow.indexOf(entry->id).hasValue()) {
            continue;
        }
        if (entryTooOld(*entry, now, maxAgeDays)) {
            continue;
        }
        if (entry->freeformBody.contains("｜")) {
            // U+FF5C fullwidth vertical bar is leaked tool-call markup: never inject it
            continue;
        }
        if (entryEvidenceShown(mDiary, *entry, recentMessages)) {
            continue;
        }
        auto card = diaryInjectionCard(mDiary, *entry, relatedness, maxChars);
        if (entryCards.length() + card.length() > budget) {
            break;
        }
        entryCards += card;
        injectedNow << entry->id;
        ++messageCardCount;
    }

    // the reasoning probe: at most one card, placed before the message-probe cards; an entry the message
    // probe already selected is not repeated, the rest of the guards are the message cards'. The diary
    // query stays sequential (the embedding itself was started above, next to the message probe's).
    AString reasoningCards;
    std::size_t reasoningCardCount = 0;
    if (!reasoningText.empty()) {
        auto reasoningQueryVector = co_await *reasoningVector;

        // overfetch the same way the message probe does, for one card
        auto reasoningCandidates = co_await mDiary.query(reasoningQueryVector, { .maxEntryCount = 1 + cooldown });
        for (const auto& [entry, relatedness] : reasoningCandidates) {
            if (relatedness < double(config().diaryInjectionReasoningMinRelatedness)) {
                // candidates are sorted by relatedness descending
                break;
            }
            if (cooldown > 0 && onCooldown.indexOf(entry->id).hasValue()) {
                continue;
            }
            if (injectedNow.indexOf(entry->id).hasValue()) {
                continue;   // another probe already selected this entry
            }
            if (entryTooOld(*entry, now, maxAgeDays)) {
                continue;
            }
            if (entry->freeformBody.contains("｜")) {
                // U+FF5C fullwidth vertical bar is leaked tool-call markup: never inject it
                continue;
            }
            if (entryEvidenceShown(mDiary, *entry, recentMessages)) {
                continue;
            }
            reasoningCards = diaryInjectionCard(mDiary, *entry, relatedness, maxChars);
            injectedNow << entry->id;
            ++reasoningCardCount;
            break;   // at most one card
        }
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
    cards += reasoningCards;
    cards += entryCards;
    if (cards.empty()) {
        co_return "";
    }
    const auto logLine =
        "Diary injection: {} page card(s) (names), {} page card(s) (confirmed names), {} reasoning "
        "card(s), {} entry card(s) (embedding); {} chars; {} semantic page recall(s), "
        "{} current page recall(s), {} question evidence card(s)"_format(
            pageCardCount, confirmedNameCardCount, reasoningCardCount, messageCardCount, cards.length(), globalPageRecallCount, currentPageRecallCount, questionEvidenceCount);
    mLogger.info(LOG_TAG) << logLine;
    co_return cards;
}

_<ReasoningRecall> DiaryInjection::startReasoningRecall(_<IOpenAIChat> openAI,
                                                      const IOpenAIChat::Session& recentMessages,
                                                      const ASet<AString>& recalledPages) {
    if (!config().diaryInjectionSemanticPages || !config().diaryInjectionStreamingReasoning ||
        config().diaryInjectionNameChars == 0 || recentMessages.empty()) {
        return {};
    }

    const auto opened = context_dedup::openedNotes(recentMessages);
    ADeque<AString> cooldown;
    {
        std::unique_lock lock(mCooldownLock);
        cooldown = mRecentlyInjected;
    }
    AVector<ReasoningRecall::Page> pages;
    const auto& vault = mDiary.pages();
    for (const auto& page : vault.list()) {
        if (recalledPages.contains(page.fileName) ||
            !pageCardAllowed(page, recentMessages.last().content, opened, recentMessages, cooldown)) {
            continue;
        }
        if (auto vector = mDiary.pageVector(page, 0)) {
            pages << ReasoningRecall::Page {
                .fileName = page.fileName,
                .title = page.title,
                .aliases = page.aliases,
                .text = page.note,
                .excerpt = entry_tools::excerpt(vault.noteForModel(page), config().diaryInjectionNameChars),
                .vector = std::move(*vector),
            };
        }
    }
    if (pages.empty()) {
        return {};
    }
    return _new<ReasoningRecall>(std::move(openAI), std::move(pages));
}

AString DiaryInjection::reasoningCard(const ReasoningRecall::Match& match,
                                     const IOpenAIChat::Session& recentMessages) {
    const auto& vault = mDiary.pages();
    const auto pages = vault.list();
    const auto page = std::ranges::find(pages, match.fileName, &Pages::Page::fileName);
    if (page == pages.end() || recentMessages.empty() ||
        entry_tools::excerpt(vault.noteForModel(*page), config().diaryInjectionNameChars) != match.excerpt) {
        return {};
    }
    std::unique_lock lock(mCooldownLock);
    if (!pageCardAllowed(*page, recentMessages.last().content, context_dedup::openedNotes(recentMessages),
                         recentMessages, mRecentlyInjected)) {
        return {};
    }
    return pageCard(vault, *page, config().diaryInjectionNameChars);
}

void DiaryInjection::rememberReasoningPage(AStringView fileName) {
    std::unique_lock lock(mCooldownLock);
    mRecentlyInjected << "page/{}"_format(fileName);
    while (mRecentlyInjected.size() > config().diaryInjectionCooldown) {
        mRecentlyInjected.pop_front();
    }
}
