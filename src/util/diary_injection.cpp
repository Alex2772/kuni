//
// The mandatory compact diary injection ("what she suddenly remembers") shared by Worker (Telegram
// mode) and proxy_server (proxy mode). See DiaryInjection.
//

#include "diary_injection.h"

#include <AUI/Util/Assert.h>
#include <algorithm>

#include <range/v3/all.hpp>

#include "config.h"
#include "PageLifecycle.h"
#include "tools/page_common.h"
#include "util/context_dedup.h"
#include "util/cosine_similarity.h"

static constexpr auto LOG_TAG = "DiaryInjection";

namespace {

/**
 * @brief Fixed per-card overhead on top of the body excerpt: the opening tag (entry id and
 * relatedness), the diary_read/entry_search pointer line, the closing tag and newlines.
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

/**
 * @brief What the conversation partner said, without the notification's chat header, page blocks and epilogue.
 * @details Telegram's closing message tag can repeat the opening tag's attributes. The proxy also accepts plain
 *          user text, so notifications without message blocks use the visible text of the user message.
 */
AString spokenText(AStringView notification) {
    auto bytes = notification.bytes();
    if (const auto history = bytes.find("You see last messages:"); history != std::string_view::npos) {
        bytes.remove_prefix(history);
    }
    if (const auto instructions = bytes.find("<instructions>"); instructions != std::string_view::npos) {
        bytes = bytes.substr(0, instructions);
    }
    AString result;
    bool foundMessage = false;
    for (auto begin = bytes.find("<message "); begin != std::string_view::npos;) {
        const auto start = bytes.find('>', begin);
        const auto end = start == std::string_view::npos ? start : bytes.find("</message", start + 1);
        if (end == std::string_view::npos) {
            break;
        }
        // Media descriptions are part of what the character saw. Keep their inline tags for the embedding;
        // the name matcher still strips the attributes when it checks an explicit name.
        const auto text = stripTags(AStringView(bytes.substr(start + 1, end - start - 1)), false);
        if (!result.empty()) {
            result += "\n";
        }
        result += AString(util::trimAscii(text.bytes()));
        foundMessage = true;
        begin = bytes.find("<message ", end + 1);
    }
    if (foundMessage) {
        return result;
    }
    const auto text = stripTags(notification, false);
    return AString(util::trimAscii(text.bytes()));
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
};

/**
 * @brief The pages of the listing the message names, split by the length window of the matching name.
 */
struct NamedPages {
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
 * the most notes link to wins - the page_find ordering; a tie keeps the pages-folder order. The returned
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
    // alias of another): resolve it the way page_find ranks its matches - the most linked page first, the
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
        if (occurrence.shortAlias) {
            continue;   // the long names go first: a page named by both never short-fires
        }
        if (!taken.insert(occurrence.page).second) {
            continue;   // the page is named through several spellings: the first occurrence counts
        }
        result.regular << NamedPage { .page = occurrence.page, .position = occurrence.position };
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
AString pageCard(const Pages::Page& page, std::size_t maxChars) {
    const auto excerpt = entry_tools::excerpt(page.note, maxChars);
    AString result;
    result += "<diary_page title=\"{}\">\n"_format(page.title);
    if (!excerpt.empty()) {
        result += excerpt + "\n";
    }
    result += "diary_read(\"{}\") opens the full page\n"_format(page.title);
    result += "</diary_page>\n";
    return result;
}

/**
 * @brief The reasoning text of an assistant message.
 * @details
 * The response parser fills either spelling depending on the provider: deepseek sends
 * reasoning_content (see the comment in IOpenAIChat.h), OpenRouter-style providers send reasoning.
 */
AString reasoningTextOf(const IOpenAIChat::Message& message) {
    if (!message.reasoning_content.empty()) {
        return AString(message.reasoning_content);
    }
    return AString(message.reasoning);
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
        if (auto reasoning = reasoningTextOf(message); !reasoning.empty()) {
            return reasoning;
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
AString diaryInjectionCard(const Diary::EntryEx& entry, double relatedness, size_t maxChars) {
    const auto body = AStringView(entry.freeformBody.bytes());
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
    result += "diary_read({}) opens the full entry; entry_search searches more\n"_format(entry.id);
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
    if (incoming.contains("<page title=\"{}\""_format(page.title))) {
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
    const NamedPages& named, AStringView incoming, const IOpenAIChat::Session& recentMessages,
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
        result.cards += pageCard(page, maxChars);
        result.cooldownKeys << pageCooldownKey(page);
        ++result.count;
    }
    return result;
}

struct RankedPage {
    const Pages::Page* page;
    double cosine;
};

AOptional<AVector<RankedPage>>
rankAllPages(Diary& diary, const AVector<Pages::Page>& pages, const std::valarray<double>& query) {
    if (query.size() == 0) {
        return std::nullopt;
    }
    AVector<RankedPage> ranking;
    for (const auto& page : pages) {
        const auto vector = diary.pageVector(page, query.size());
        if (!vector) {
            return std::nullopt;
        }
        ranking << RankedPage { .page = &page, .cosine = util::cosine_similarity(query, *vector) };
    }
    std::stable_sort(ranking.begin(), ranking.end(), [](const RankedPage& a, const RankedPage& b) {
        return a.cosine > b.cosine;
    });
    return ranking;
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
        mLogger.warn(LOG_TAG) << "Short-alias gate: can't embed the incoming message, the confirmation is skipped "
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

AFuture<AString> DiaryInjection::build(IOpenAIChat::Session recentMessages, AString systemPrompt) {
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
    AVector<Pages::Page> pages;
    AOptional<AFuture<std::valarray<double>>> shortAliasVector;
    // A proxy client may continue an existing turn with a tool result. It is not a new conversation-partner message.
    const auto messageText = tail.last().role == IOpenAIChat::Message::Role::USER ? spokenText(tail.last().content) : AString {};
    if (!messageText.empty() &&
        (config().diaryInjectionNames || config().diaryInjectionShortAliases || config().diaryInjectionSemanticPages)) {
        pages = mDiary.pages().list();
        named = namedPages(mDiary, pages, messageText);
        if (!named.shortAliases.empty() && config().diaryInjectionShortAliases) {
            try {
                shortAliasVector = mOpenAI.embedding({ .config = config().embedding }, messageText);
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
    auto pageCards = buildPageCards(named, tail.last().content, recentMessages, onCooldown);
    cards += pageCards.cards;
    pageCardCount = pageCards.count;
    for (auto& key : pageCards.cooldownKeys) {
        injectedNow << std::move(key);
    }

    // The short-alias confirmation (misc.diary_injection_short_aliases): a page the message names by a 3-4
    // codepoint name is carded only when the page-rank gate confirms it.
    //
    // Alex2772 (22 Dec 2026): the gate is measured, on 300 real turns: a bare 3-4 codepoint name matched
    // whole-word reads in its ordinary meaning on 12 of the 31 alias turns (~39% wrong loads); with the gate
    // - the aliased page inside the top-k of the message-vs-page cosine ranking (k = 10, every page ranked by
    // the cosine between the embedding of the incoming message and the page's own title+note vector) - the
    // precision was 1.00 (17 of 17 pairs) and the recall 36% of the genuine nickname mentions, and the base
    // signal alone equalled or beat every fusion with lexical or route signals, so v1 needs no lexical index,
    // no route vectors and no model call beyond embeddings.
    std::size_t shortAliasCardCount = 0;
    AOptional<std::valarray<double>> rawPageQuery;
    AOptional<AVector<RankedPage>> allPageRanking;
    if (shortAliasVector) {
        // the query of the gate is the embedding of the incoming message alone - the trigger's own request,
        // started above, before anything was awaited. Never the message probe's three-message vector: that
        // one is a different, unmeasured query, and the rule ranks with the message.
        try {
            rawPageQuery = co_await *shortAliasVector;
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
                    mLogger.info(LOG_TAG) << "Short-alias confirmation skipped: the page vectors are not warm yet, "
                                             "warming up in the background";
                }
            } else {
                // the candidate pages ranked inside the top-k fire (subject to the names trigger's guards); the
                // rest are left out - the gate is what separates a nickname reading from an ordinary-word one
                const auto opened = context_dedup::openedNotes(recentMessages);
                const auto maxChars = config().diaryInjectionNameChars;
                const auto topK = config().diaryInjectionShortAliasTopK;
                for (const auto& shortNamed : named.shortAliases) {
                    if (pageCardCount + shortAliasCardCount >= MAX_PAGE_CARDS) {
                        break;   // the budget is shared with the names trigger
                    }
                    const auto rankIt = ranges::find_if(*allPageRanking, [&](const RankedPage& ranked) {
                        return ranked.page == shortNamed.page;
                    });
                    AUI_ASSERT(rankIt != allPageRanking->end());   // every listing page is ranked
                    if (std::distance(allPageRanking->begin(), rankIt) >= std::ptrdiff_t(topK)) {
                        continue;   // outside the top-k: nothing fires
                    }
                    const auto& page = *shortNamed.page;
                    if (!pageCardAllowed(page, tail.last().content, opened, recentMessages, onCooldown)) {
                        continue;
                    }
                    cards += pageCard(page, maxChars);
                    injectedNow << pageCooldownKey(page);
                    ++shortAliasCardCount;
                }
            }
        }
    }

    std::size_t globalPageCardCount = 0;
    std::size_t currentPageCardCount = 0;
    if (config().diaryInjectionSemanticPages && pageCardCount + shortAliasCardCount == 0 && !messageText.empty() &&
        !pages.empty() && (!shortAliasVector || rawPageQuery)) {
        try {
            if (!rawPageQuery) {
                rawPageQuery = co_await mOpenAI.embedding({ .config = config().embedding }, messageText);
            }
            const auto& raw = *rawPageQuery;
            if (!allPageRanking) {
                allPageRanking = rankAllPages(mDiary, pages, raw);
            }
            const auto opened = context_dedup::openedNotes(recentMessages);
            // Alex2772 (23 Dec 2026): on 300 real turns, a raw page cosine of at least 0.55 fired 15
            // times; 11 of the 12 judged picks were relevant. Give a clear topical match precedence
            // over the working-memory shortlist, including pages that have not been active recently.
            if (!allPageRanking) {
                if (raw.size() != 0) {
                    startPageVectorWarmup(raw.size());
                }
            } else if (!allPageRanking->empty() && allPageRanking->front().cosine >= 0.55) {
                const auto& page = *allPageRanking->front().page;
                if (pageCardAllowed(page, tail.last().content, opened, recentMessages, onCooldown)) {
                    cards += pageCard(page, config().diaryInjectionNameChars);
                    injectedNow << pageCooldownKey(page);
                    ++globalPageCardCount;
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
            if (globalPageCardCount == 0 && !current.regular.empty() && raw.size() != 0) {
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
                        if (!pageCardAllowed(page, tail.last().content, opened, recentMessages, onCooldown)) {
                            continue;
                        }
                        cards += pageCard(page, config().diaryInjectionNameChars);
                        injectedNow << pageCooldownKey(page);
                        ++currentPageCardCount;
                    }
                }
            }
        } catch (const AException& e) {
            mLogger.warn(LOG_TAG) << "Semantic page injection skipped: " << e;
        }
    }

    const auto budget = maxEntries * (maxChars + INJECTION_CARD_FIXED_OVERHEAD);

    // the age limit (misc.diary_injection_max_age_days, 0 = no limit) works like the cooldown rule: a
    // filtered candidate is skipped, not a stop, so a younger lower-ranked entry can take its place (the
    // overfetch already exists). An entry dated in the future passes; one whose date cannot be
    // determined is left out. Page cards are unaffected.
    constexpr std::int64_t SECONDS_PER_DAY = 86'400;
    const auto maxAgeDays = std::int64_t(config().diaryInjectionMaxAgeDays);
    const auto now =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const auto entryTooOld = [&](const Diary::EntryEx& entry) {
        if (maxAgeDays == 0) {
            return false;
        }
        const auto date = page_lifecycle::entryDateUnix(entry);
        if (!date) {
            return true;
        }
        return (now - *date) / SECONDS_PER_DAY > maxAgeDays;
    };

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
        if (entryTooOld(*entry)) {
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
                continue;   // the message probe already selected this entry
            }
            if (entryTooOld(*entry)) {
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
            reasoningCards = diaryInjectionCard(*entry, relatedness, maxChars);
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
        "Diary injection: {} page card(s) (names), {} page card(s) (short aliases), {} reasoning "
        "card(s), {} entry card(s) (embedding); {} chars; {} page card(s) (semantic), "
        "{} page card(s) (current)"_format(
            pageCardCount, shortAliasCardCount, reasoningCardCount, messageCardCount, cards.length(), globalPageCardCount, currentPageCardCount);
    mLogger.info(LOG_TAG) << logLine;
    co_return cards;
}
