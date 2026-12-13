#pragma once

#include <IOpenAIChat.h>
#include <Diary.h>
#include <MaintenanceLog.h>
#include <PageLifecycle.h>
#include <config.h>
#include "AUI/Logging/ALogger.h"
#include <prompts.h>
#include "tools/page_common.h"
#include "util/diary_piece.h"
#include "util/visible_text.h"

namespace util {

/**
 * @brief A dump piece after processing of its `Users:` line.
 */
struct UsersLine {
    /**
     * @brief The piece without the `Users:` line.
     */
    AString body;

    /**
     * @brief The ids that occur in the dumped context (the survivors).
     */
    AVector<std::int64_t> users;

    /**
     * @brief How many ids were dropped because they do not occur in the dumped context.
     */
    std::size_t dropped = 0;
};

/**
 * @brief Extracts the `Users:` line of a dump piece, validating the ids against the dumped context.
 * @details
 * A `Users:` line near the top of a piece lists the numeric keys of the pages the entry belongs to — an entry
 * that lists a page's key is attached to it. Every id is validated against `contextIds`, the plain set of
 * numbers the application collected from the dumped context; the others are dropped with a log, and the line
 * is removed from the body. The survivors are stored as the entry's `users` frontmatter list. A piece without
 * a `Users:` line is returned unchanged. The save path never learns where the numbers come from.
 */
inline UsersLine extractUsersLine(AStringView piece, const ASet<std::int64_t>& contextIds) {
    auto lines = piece.split('\n');
    std::size_t usersLineIndex = AString::NPOS;
    for (std::size_t i = 0; i < lines.size() && i < 5; ++i) {
        auto colon = lines[i].find(':');
        if (colon == AString::NPOS) {
            continue;
        }
        if (lines[i].substr(0, colon).trim().lowercase() == "users") {
            usersLineIndex = i;
            break;
        }
    }
    if (usersLineIndex == AString::NPOS) {
        return { .body = AString(piece) };
    }

    UsersLine result;
    AString idsForLog;
    for (const auto& item : AString(lines[usersLineIndex].substr(lines[usersLineIndex].find(':') + 1)).split(',')) {
        auto trimmed = item.trim();
        if (trimmed.empty()) {
            continue;
        }
        if (auto id = AString(trimmed).toLong()) {
            if (contextIds.contains(*id)) {
                result.users << *id;
                continue;
            }
            ++result.dropped;
            if (!idsForLog.empty()) {
                idsForLog += ", ";
            }
            idsForLog += trimmed;
        }
    }
    if (result.dropped > 0) {
        ALogger::info("diarySaveEntries")
            << "Users line: dropped id(s) [" << idsForLog << "]: they don't occur in the dumped context";
    }
    AString body;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i == usersLineIndex) {
            continue;
        }
        if (!body.empty()) {
            body += '\n';
        }
        body += lines[i];
    }
    result.body = std::move(body);
    return result;
}

/**
 * @brief How many of the note's `[[wikilinks]]` name an existing entry — the `entries_linked` field of
 *       `page.written` (the entry links of a page note are what the diary tools follow from a page).
 */
inline int countEntryLinks(Diary& diary, AStringView note) {
    int count = 0;
    const auto bytes = note.bytes();
    for (auto pos = bytes.find("[["); pos != std::string_view::npos; pos = bytes.find("[[", pos + 2)) {
        const auto end = bytes.find("]]", pos + 2);
        if (end == std::string_view::npos) {
            break;
        }
        auto target = bytes.substr(pos + 2, end - pos - 2);
        if (const auto bar = target.find('|'); bar != std::string_view::npos) {
            target = target.substr(0, bar);
        }
        if (diary.entryByNoteName(util::trimAscii(target))) {
            ++count;
        }
        pos = end;
    }
    return count;
}

/**
 * @brief True when a page with that title or id already exists (the save would replace it, not create).
 */
inline bool pageExists(Diary& diary, const Pages::Page& page) {
    for (const auto& existing : diary.pages().list()) {
        const bool sameTitle = existing.title == page.title;
        const bool sameId = page.id() && existing.id() == *page.id();
        if (sameTitle || sameId) {
            return true;
        }
    }
    return false;
}

// Alex2772 (14 Dec 2026): the tail is owned by the frame, not borrowed. A coroutine's reference parameter is not
// owned by the coroutine, and the 2-argument wrapper below (a plain function) used to pass a temporary DumpTail{}:
// its lifetime ended with the wrapper's return statement, while this coroutine reads tail.listedTitles after its
// first co_await (the pages.list_acted journal line). With ready mocks the coroutine never suspends before the
// read, and GCC's frame layout happened to keep the dead temporary intact, so the garbage read stayed invisible
// until AddressSanitizer on a Clang 22 build reported it.
inline AFuture<AVector<Diary::EntryEx>>
diarySaveEntries(Diary& diary, AString llmSummartization, ASet<std::int64_t> contextIds,
                 page_lifecycle::DumpTail tail = {}) {
    auto id = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();

    // the dump events sit outside every maintenance run: an empty session, trigger "dump"
    const maintenance_log::Session session { .trigger = "dump" };
    const auto startedAt = std::chrono::steady_clock::now();
    int pagesCreated = 0;
    int pagesUpdated = 0;
    int piecesRejected = 0;
    AStringVector writtenPageTitles;

    // stupid AI sometimes messes up with separators
    llmSummartization.replaceAll("- --", "---");
    llmSummartization.replaceAll("-- -", "---");
    auto split = llmSummartization.split("---");
    AVector<Diary::EntryEx> result;

    for (const auto& take : split) {
        auto sanitized = sanitizeDiaryPiece(take);
        if (sanitized.tokensRemoved > 0) {
            ALogger::info("diarySaveEntries")
                << "{}.md"_format(id) << ": stripped " << sanitized.tokensRemoved
                << " tool-call markup token(s) from the piece";
        }

        // Alex2772 (10 Dec 2026): the model writes any name it remembers for the same person ([[Лиса]], [[лисичка]],
        // [[Лиса Смирнова]]); the [[links]] of a saved piece are normalized against the existing pages in code,
        // not in the prompt — the same rules for entries and pages (see page_tools::normalizeLinks)
        sanitized.text = page_tools::normalizeLinks(diary, sanitized.text);

        // Alex2772 (10 Dec 2026): pages are written only here, in the mandatory dump response — never by a tool.
        // A page is her working note, not a diary entry: it is neither embedded nor plagiarism-checked, and a page
        // with the same title or id replaces the old one.
        if (Pages::isPagePiece(sanitized.text)) {
            auto page = Pages::fromPiece(sanitized.text);
            if (!page) {
                ALogger::info("diarySaveEntries") << "a page piece was rejected and is not stored";
                ++piecesRejected;
                continue;
            }
            // Alex2772 (12 Dec 2026): a name belongs to one page - the first page to claim it keeps it. The
            // model's aliases that fold onto another page's title or alias are dropped: two pages answering to
            // the same name is how one page ends up swallowing another's person.
            AOptional<AStringVector> droppedAliases;
            auto dropped = page_tools::dropCollidingAliases(*page, diary.pages().list());
            if (!dropped.empty()) {
                ALogger::info("diarySaveEntries")
                    << "page \"" << page->title << "\": dropped alias(es) [" << dropped.join(", ")
                    << "]: the name is claimed by another page";
                droppedAliases = std::move(dropped);
            }
            const bool created = !pageExists(diary, *page);
            // the note links every occurrence of an existing page's title too (aliases behind
            // misc.linkify_page_aliases); the page does not link itself, and the header lines (Page:, ID:, Aliases:)
            // are parsed away by fromPiece and stay as they are
            page->note = page_tools::linkifyPageOwnNote(page->note, diary.pages().list(), *page,
                                                        config().linkifyPageAliases);
            diary.pages().save(*page);
            if (created) {
                ++pagesCreated;
            } else {
                ++pagesUpdated;
            }
            writtenPageTitles << page->title;
            maintenance_log::log(session, "page.written", { .title = page->title,
                                                            .created = created,
                                                            .entriesLinked = countEntryLinks(diary, page->note),
                                                            .droppedAliases = std::move(droppedAliases) });
            continue;
        }

        auto usersLine = extractUsersLine(sanitized.text, contextIds);
        if (usersLine.body.length() < 20) {
            ++piecesRejected;
            continue;   // random shit
        }
        // Alex2772 (11 Dec 2026): every occurrence of an existing page's title in the body becomes a link, in code —
        // the same rule the digest builder applies to its texts (aliases behind misc.linkify_page_aliases). The
        // Users: line is already off the body (it is not prose and never links), and the embedding is computed from
        // the visible text, so the links never shift it.
        auto body = page_tools::linkifyPageTitles(usersLine.body, diary.pages().list(), config().linkifyPageAliases);
        auto embedding = co_await diary.openAI()->embedding({ .config = config().embedding }, util::visibleText(body));
        Diary::EntryEx entry{
            .id = "{}"_format(id++),
            .metadata = {
                .embedding = std::move(embedding),
            },
            .users = std::move(usersLine.users),
            .freeformBody = std::move(body),
        };
        entry.fileName = Diary::fileNameFor(entry.id, entry.freeformBody);
        if (auto query = co_await diary.query(entry.metadata.embedding, { .confidenceFactor = 0 }); !query.empty()) {
            ALogger::info("diarySaveEntries")
                << Diary::displayName(entry) << ": plagiarism factor other_id=\"" << query.first().entry->id
                << "\" relatedness =" << float(query.first().relatedness);
            if (query.first().relatedness > config().diaryPlagiarismThreshold) {
                ALogger::info("diarySaveEntries")
                    << Diary::displayName(entry) << ": won't store because it's plagiarism other_id=\"" << query.first().entry->id << "\"";
                ++piecesRejected;
                continue;
            }
        }

        diary.save(entry);
        result << std::move(entry);
    }
    maintenance_log::log(session, "dump.saved",
                         { .entries = static_cast<int>(result.size()),
                           .pagesCreated = pagesCreated,
                           .pagesUpdated = pagesUpdated,
                           .piecesRejected = piecesRejected,
                           .seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - startedAt)
                                        .count() });
    // what she made of the list the dump carried: the listed pages she wrote or updated in it, and those she
    // did not (matched up to case and spacing — she may spell a title her own way)
    if (!tail.listedTitles.empty()) {
        AStringVector written;
        AStringVector notWritten;
        for (const auto& listed : tail.listedTitles) {
            const auto folded = page_lifecycle::foldSpelling(listed);
            bool isWritten = false;
            for (const auto& title : writtenPageTitles) {
                if (page_lifecycle::foldSpelling(title) == folded) {
                    isWritten = true;
                    break;
                }
            }
            (isWritten ? written : notWritten) << listed;
        }
        maintenance_log::log(session, "pages.list_acted",
                             { .writtenTitles = std::move(written), .notWrittenTitles = std::move(notWritten) });
    }
    co_return result;
}

/**
 * @brief Asks the LLM to write diary entries from the given context, then persists them to the diary.
 *
 * Sends `config::DIARY_PROMPT` to the LLM, splits the response by `---`, runs a plagiarism
 * check against the existing diary, and saves non-duplicate entries. `Page:` pieces are stored
 * as pages, `Users:` lines are validated against the ids of the dumped context.
 *
 * @param openAI      The OpenAI chat instance to use for inference.
 * @param diary       The diary to save entries to.
 * @param context     The conversation context. The DIARY_PROMPT USER message is appended to it in-place.
 * @param chatParams  Chat parameters (system prompt, etc.). Tools should NOT be included.
 * @param contextIds  The numeric ids that occur in the dumped context, collected by the application
 *                    (`llmui::collectContextIds`). The save path validates the `Users:` line against them
 *                    and knows nothing about where the numbers come from.
 * @param tail        The page list the nightly pass left for her (`page_lifecycle::takeDumpTail`): rendered
 *                    through `prompts/page_lists.md` and appended to the tail of the dump prompt — the only
 *                    place new information may go mid-session. Empty when there is no list, and the prompt is
 *                    then exactly what it is without the lifecycle. After the dump is saved,
 *                    `pages.list_acted` is journaled with the listed pages she wrote and those she did not.
 *
 * @return Saved diary entries.
 */
// the tail is owned by the frame as well: this overload forwards it to the coroutine above, which reads it after
// a suspension — see the comment there (Alex2772, 14 Dec 2026)
inline AFuture<AVector<Diary::EntryEx>>
diarySaveEntries(Diary& diary, IOpenAIChat::Session context, IOpenAIChat::Params chatParams,
                 ASet<std::int64_t> contextIds, page_lifecycle::DumpTail tail = {}) {
    AString prompt = prompts().diarySave;
    if (!tail.prompt.empty()) {
        prompt += "\n\n" + tail.prompt;
    }
    context << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::USER,
        .content = std::move(prompt),
    };

naxyi:
    IOpenAIChat::Response botAnswer = co_await diary.openAI()->chat(chatParams, context);
    if (botAnswer.choices.at(0).message.content.empty()) {
        context << std::move(botAnswer.choices.at(0).message);
        context << IOpenAIChat::Message {
            .role = IOpenAIChat::Message::Role::USER,
            .content = "Tools are not available; write the summary without tools.",
        };
        goto naxyi;
    }
    context << botAnswer.choices.at(0).message;
    co_return co_await diarySaveEntries(diary, botAnswer.choices.at(0).message.content, std::move(contextIds),
                                        std::move(tail));
}

/**
 * @brief Overload without a context: the `Users:` ids cannot be validated (there is no set of ids to check them
 * against), so they are all dropped and the entries stay attachable by mentioning a page title or alias.
 */
inline AFuture<AVector<Diary::EntryEx>> diarySaveEntries(Diary& diary, AString llmSummartization) {
    return diarySaveEntries(diary, std::move(llmSummartization), {});
}

}   // namespace util
