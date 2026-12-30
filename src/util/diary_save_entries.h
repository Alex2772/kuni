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
#include "util/format_past_hours.h"
#include "util/page_drafts.h"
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
    return static_cast<int>(page_drafts::entryLinks(diary, note).size());
}

// Alex2772 (14 Dec 2026): the tail is owned by the frame, not borrowed. A coroutine's reference parameter is not
// owned by the coroutine, and the 2-argument wrapper below (a plain function) used to pass a temporary DumpTail{}:
// its lifetime ended with the wrapper's return statement, while this coroutine reads tail.listedTitles after its
// first co_await (the pages.list_acted journal line). With ready mocks the coroutine never suspends before the
// read, and GCC's frame layout happened to keep the dead temporary intact, so the garbage read stayed invisible
// until AddressSanitizer on a Clang 22 build reported it.
struct SavedDiaryDump {
    AVector<Diary::EntryEx> entries;
    AVector<page_drafts::Draft> rejectedPages;
    ASet<AString> updatedPageFiles;
    ASet<std::int64_t> updatedPageIds;
};

inline AFuture<SavedDiaryDump>
saveDiaryDump(Diary& diary, AString llmSummartization, ASet<std::int64_t> contextIds,
                 page_lifecycle::DumpTail tail = {}, memory_update::SourceChannel updateSource = {},
                 ASet<AString> pageRevisionsRead = {}) {
    auto id = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();

    // the dump events sit outside every maintenance run: an empty session, trigger "dump"
    const maintenance_log::Session session { .trigger = "dump" };
    const auto startedAt = std::chrono::steady_clock::now();
    int pagesCreated = 0;
    int pagesUpdated = 0;
    int piecesRejected = 0;
    AStringVector writtenPageTitles;

    // Only separator lines split the dump; a verbatim quote can contain dashes.
    const auto dump = AStringView(llmSummartization);
    AVector<AStringView> split;
    std::size_t begin = 0;
    for (std::size_t line = 0; line < dump.size();) {
        const auto end = dump.find('\n', line);
        const auto separator = dump.substr(line, end == AStringView::NPOS ? end : end - line).trim();
        if (separator == "---" || separator == "- --" || separator == "-- -") {
            split << dump.substr(begin, line - begin);
            begin = end == AStringView::NPOS ? dump.size() : end + 1;
        }
        line = end == AStringView::NPOS ? dump.size() : end + 1;
    }
    if (begin < dump.size()) {
        split << dump.substr(begin);
    }
    AVector<Diary::EntryEx> result;
    AVector<page_drafts::Draft> rejectedPages;
    AVector<memory_update::Update> savedCorrections;
    ASet<AString> correctedPageFiles;
    ASet<std::int64_t> correctedPageIds;
    AVector<SanitizedDiaryPiece> remainingPieces;

    for (const auto& take : split) {
        auto sanitized = sanitizeDiaryPiece(take);
        if (sanitized.tokensRemoved > 0) {
            ALogger::info("diarySaveEntries")
                << "{}.md"_format(id) << ": stripped " << sanitized.tokensRemoved
                << " tool-call markup token(s) from the piece";
        }

        if (!memory_update::isPiece(sanitized.text)) {
            remainingPieces << std::move(sanitized);
            continue;
        }

        // The channel checks the author and quote. The vault checks the target before appending the update.
        auto correction = memory_update::fromPiece(sanitized.text);
        const auto page = correction ? diary.pages().byId(correction->pageId) : std::nullopt;
        if (!correction || !page || !updateSource.verify) {
            ++piecesRejected;
            continue;
        }
        // Some models copy the page heading as the target. Its id has already selected the only eligible page.
        if (correction->target.startsWith("Page:") &&
            AStringView(correction->target).substr(5).trim() == page->title) {
            correction->target.clear();
        }
        const auto preservePage = [&] {
            correctedPageIds << correction->pageId;
            correctedPageFiles << page->fileName;
        };
        if (!correction->target.empty() && !Digests::isAllDigits(correction->target)) {
            if (auto digest = Digests::findIn(diary.digests().list(), correction->target)) {
                correction->target = digest->id;
            }
        }
        if (diary.updatesForSubject(correction->pageId).contains(*correction)) {
            preservePage();
            continue;
        }
        if (savedCorrections.contains(*correction)) {
            continue;
        }
        const auto target = memory_updates::resolveTarget(diary, *correction);
        if (!target) {
            ++piecesRejected;
            continue;
        }
        correction->target = target->id;
        correction->sourceEntries = target->sourceEntries;
        bool verified = false;
        try {
            verified = co_await updateSource.verify(*correction);
        } catch (const AException& e) {
            ALogger::warn("diarySaveEntries") << "Memory update source verification failed: " << e.getMessage();
        }
        if (!verified) {
            ++piecesRejected;
            continue;
        }
        // A retry or a second dump in the same second must append even when the page title is the same.
        const auto& existingEntries = diary.list();
        while (std::any_of(existingEntries.begin(), existingEntries.end(), [id](const Diary::EntryEx& existing) {
            return existing.id.toLong() == id;
        })) {
            ++id;
        }
        Diary::EntryEx entry {
          .id = "{}"_format(id++),
          .extraFrontmatter = { memory_update::property(*correction) },
          .users = { correction->pageId },
          .freeformBody = "# Memory update for [[{}]]\n\n> {}"_format(
              page->title, memory_update::quotedText(*correction)),
        };
        entry.fileName = Diary::fileNameFor(entry.id, entry.freeformBody);
        diary.save(entry);
        ALogger::info("diarySaveEntries") << "Saved memory update " << entry.id << " for page id " << correction->pageId;
        preservePage();
        savedCorrections << std::move(*correction);
        result << std::move(entry);
    }

    for (auto& sanitized : remainingPieces) {
        // Alex2772 (10 Dec 2026): the model writes any name it remembers for the same person ([[Лиса]], [[лисичка]],
        // [[Лиса Смирнова]]); the [[links]] of a saved piece are normalized against the existing pages in code,
        // not in the prompt — the same rules for entries and pages (see page_tools::normalizeLinks)
        // Page drafts are handled here. Even a rejected draft must stay out of the raw diary.
        if (Pages::isPagePiece(sanitized.text)) {
            auto page = Pages::fromPiece(sanitized.text);
            // A correction and a page draft may be emitted together in either order. The verified entry
            // owns this change; an unverified rewrite from the same dump would bypass the source check.
            if (page && ((page->id() && correctedPageIds.contains(*page->id())) ||
                         correctedPageFiles.contains(Diary::sanitizeFileName(page->title)))) {
                ++piecesRejected;
                rejectedPages << page_drafts::stage(diary, std::move(sanitized.text), pageRevisionsRead,
                                                    "verified-update-in-same-dump");
                continue;
            }
            const auto title = page ? page->title : AString();
            auto draft = page_drafts::stage(diary, std::move(sanitized.text), pageRevisionsRead);
            auto attempted = page_drafts::attempt(diary, std::move(draft));
            auto& edit = attempted.result;
            if (!edit.reason.empty()) {
                ++piecesRejected;
                rejectedPages << std::move(attempted.draft);
                maintenance_log::log(session, "page.write_rejected",
                    { .id = page ? page->property("id") : AOptional<AString>(),
                      .reason = std::move(edit.reason), .title = title, .mode = std::move(edit.mode) });
                continue;
            }
            if (!edit.changed) {
                continue;
            }
            if (edit.created) {
                ++pagesCreated;
            } else {
                ++pagesUpdated;
            }
            writtenPageTitles << edit.page->title;
            maintenance_log::log(session, "page.written", { .title = edit.page->title,
                                                            .created = edit.created,
                                                            .entriesLinked = countEntryLinks(diary, edit.page->note),
                                                            .droppedAliases = std::move(edit.droppedAliases),
                                                            .mode = std::move(edit.mode) });
            continue;
        }

        auto usersLine = extractUsersLine(page_tools::normalizeLinks(diary, sanitized.text), contextIds);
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
    co_return SavedDiaryDump { .entries = std::move(result), .rejectedPages = std::move(rejectedPages),
                              .updatedPageFiles = std::move(correctedPageFiles),
                              .updatedPageIds = std::move(correctedPageIds) };
}

inline AFuture<AVector<Diary::EntryEx>>
diarySaveEntries(Diary& diary, AString summary, ASet<std::int64_t> contextIds,
                 page_lifecycle::DumpTail tail = {}, memory_update::SourceChannel updateSource = {},
                 ASet<AString> revisions = {}) {
    page_drafts::retryWrites(diary);
    auto dump = co_await saveDiaryDump(diary, std::move(summary), std::move(contextIds), std::move(tail),
                                      std::move(updateSource), std::move(revisions));
    co_return std::move(dump.entries);
}

namespace diary_dump_detail {

struct Section {
    AStringView open;
    AStringView close;
};

inline constexpr Section DIARY { .open = "<diary_dump>", .close = "</diary_dump>" };
inline constexpr Section WORKING_MEMORY { .open = "<working_memory>", .close = "</working_memory>" };

inline bool hasSectionMarker(AStringView response) {
    return response.contains(DIARY.open) || response.contains(DIARY.close) ||
           response.contains(WORKING_MEMORY.open) || response.contains(WORKING_MEMORY.close);
}

inline AOptional<AStringView> readSection(AStringView response, Section section, Section other) {
    const auto start = response.find(section.open);
    const auto end = response.find(section.close);
    if (start == AStringView::NPOS || end == AStringView::NPOS || end < start + section.open.size() ||
        response.find(section.open, start + section.open.size()) != AStringView::NPOS ||
        response.find(section.close, end + section.close.size()) != AStringView::NPOS) {
        return std::nullopt;
    }
    const auto begin = start + section.open.size();
    const auto body = response.substr(begin, end - begin).trim();
    if (hasSectionMarker(body)) {
        return std::nullopt;
    }
    if (response.find(other.open) < start && response.find(other.close) > start) {
        return std::nullopt;
    }
    return body;
}

inline AString workingMemoryPrompt(AStringView previousWorkingMemory) {
    using namespace std::chrono_literals;
    auto prompt = prompts().workingMemory;
    prompt.replaceAll("{{TIMESPAN}}", formatPastHours(24h * 3));
    prompt.replaceAll("{{PREVIOUS_WORKING_MEMORY}}", previousWorkingMemory);
    return prompt;
}

inline AOptional<AString> workingMemoryFromReply(AStringView reply) {
    if (reply.contains("tool_calls") || reply.contains("#diary_search") || reply.contains("#diary_read") ||
        hasSectionMarker(reply)) {
        return std::nullopt;
    }
    auto memory = AString(reply);
    memory.removeAll("<things_to_remember>");
    memory.removeAll("</things_to_remember>");
    if (memory.trim().empty()) {
        return std::nullopt;
    }
    return AString(memory.trim());
}

inline AFuture<IOpenAIChat::Message> requestDiarySection(
    IOpenAIChat& openAI, const IOpenAIChat::Params& params, IOpenAIChat::Session& context) {
    for (auto attempt = 0; attempt < 2; ++attempt) {
        auto reply = co_await openAI.chat(params, context);
        if (!reply.choices.empty()) {
            auto& choice = reply.choices.front();
            if (!choice.message.content.trim().empty() && !hasSectionMarker(choice.message.content) &&
                choice.message.tool_calls.empty() && choice.finish_reason != "length") {
                co_return std::move(choice.message);
            }
        }
        context.last().content += "\nTools are unavailable. Return only the diary pieces.";
    }
    throw AException("The diary dump did not contain usable diary pieces");
}

inline AFuture<AOptional<AString>> recoverWorkingMemory(
    IOpenAIChat& openAI, const IOpenAIChat::Params& params, IOpenAIChat::Session context, AString prompt) {
    context.last().content = std::move(prompt);
    try {
        const auto reply = co_await openAI.chat(params, std::move(context));
        if (!reply.choices.empty()) {
            const auto& choice = reply.choices.front();
            if (choice.message.tool_calls.empty() && choice.finish_reason != "length") {
                if (auto memory = workingMemoryFromReply(choice.message.content)) {
                    co_return memory;
                }
            }
        }
        ALogger::warn("diarySaveEntries") << "Working memory recovery returned no usable text";
    } catch (const AException& e) {
        ALogger::warn("diarySaveEntries") << "Working memory recovery failed: " << e.getMessage();
    }
    co_return std::nullopt;
}

}   // namespace diary_dump_detail

struct DiaryDumpResult {
    AVector<Diary::EntryEx> entries;
    AOptional<AString> workingMemory;
};

/**
 * @brief Writes the diary and optionally refreshes working memory using the same snapshot of the conversation.
 * @details A missing or malformed response section is requested by itself before it can affect stored memory.
 *          Page edits, updates and diary entries all go through the ordinary dump validation.
 */
inline AFuture<DiaryDumpResult> diaryDump(
    Diary& diary,
    IOpenAIChat::Session context,
    IOpenAIChat::Params chatParams,
    ASet<std::int64_t> contextIds,
    page_lifecycle::DumpTail tail,
    memory_update::SourceChannel updateSource,
    AOptional<AString> previousWorkingMemory) {
    using namespace diary_dump_detail;
    page_drafts::retryWrites(diary);
    AString diaryPrompt = prompts().diarySave;
    {
        const auto pages = diary.pages().list();
        const PageResolver resolver(pages);
        if (!resolver.ambiguousNames().empty()) {
            AString mentions;
            for (const auto& message : context) {
                mentions += message.content + "\n";
                for (const auto& call : message.tool_calls) {
                    mentions += call.function.arguments + "\n";
                }
            }
            diaryPrompt += page_tools::ambiguityHints(diary.pages(), pages, resolver, mentions);
        }
    }
    if (!tail.prompt.empty()) {
        diaryPrompt += "\n\n" + tail.prompt;
    }
    if (updateSource.verify) {
        diaryPrompt += "\n\n" + prompts().memoryUpdates + "\n\n" + updateSource.instructions;
    }
    diaryPrompt += "\n\n" + prompts().pageWrites;
    auto pageRevisionsRead = page_edits::readRevisions(context);
    context << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::USER,
        .content = diaryPrompt,
    };

    AString memoryPrompt;
    IOpenAIChat::Message answer;
    AOptional<AString> diaryPieces;
    AOptional<AString> workingMemory;
    if (previousWorkingMemory) {
        memoryPrompt = workingMemoryPrompt(*previousWorkingMemory);
        context.last().content += "\n\n" + memoryPrompt;
        context.last().content +=
            "\n\nReturn both sections, with nothing outside them. Put all diary pieces (including Page: and "
            "Update: pieces) inside {} and {}, using the diary formatting rules within that section. Leave "
            "it empty only if there are no diary pieces to write. Put only the working memory Markdown "
            "inside {} and {}."_format(DIARY.open, DIARY.close, WORKING_MEMORY.open, WORKING_MEMORY.close);
        auto reply = co_await diary.openAI()->chat(chatParams, context);
        if (!reply.choices.empty() && reply.choices.front().message.tool_calls.empty()) {
            answer = std::move(reply.choices.front().message);
            if (const auto section = readSection(answer.content, DIARY, WORKING_MEMORY)) {
                diaryPieces = AString(*section);
            }
            if (const auto section = readSection(answer.content, WORKING_MEMORY, DIARY)) {
                workingMemory = workingMemoryFromReply(*section);
            }
        }
        if (!diaryPieces || !workingMemory) {
            ALogger::info("diarySaveEntries") << "Combined dump recovery diary=" << !diaryPieces
                                              << " working_memory=" << !workingMemory;
        }
    }
    if (!diaryPieces) {
        context.last().content = std::move(diaryPrompt);
        answer = co_await requestDiarySection(*diary.openAI(), chatParams, context);
        diaryPieces = answer.content;
    }
    auto dump = co_await saveDiaryDump(diary, std::move(*diaryPieces), std::move(contextIds), std::move(tail),
                                      std::move(updateSource), pageRevisionsRead);
    if (previousWorkingMemory && !workingMemory) {
        workingMemory = co_await recoverWorkingMemory(*diary.openAI(), chatParams, context, std::move(memoryPrompt));
    }
    auto repairs = page_drafts::repairs(diary, dump.rejectedPages, pageRevisionsRead);
    for (auto& repair : repairs) {
        if (repair.target && (dump.updatedPageIds.contains(*repair.target->id()) ||
                              dump.updatedPageFiles.contains(repair.target->fileName))) {
            repair.target.reset();
        }
    }
    if (!repairs.empty()) {
        context << std::move(answer);
        context << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER,
                                         .content = page_drafts::feedbackPrompt(repairs) };
        try {
            const auto reply = co_await diary.openAI()->chat(chatParams, context);
            if (!reply.choices.empty()) {
                page_drafts::applyDecisions(diary, repairs, reply.choices.front().message.content);
            }
        } catch (const AException& e) {
            ALogger::warn("PageDrafts") << "Could not complete page feedback: " << e.getMessage();
        }
    }
    co_return DiaryDumpResult { .entries = std::move(dump.entries), .workingMemory = std::move(workingMemory) };
}

inline AFuture<AVector<Diary::EntryEx>> diarySaveEntries(
    Diary& diary,
    IOpenAIChat::Session context,
    IOpenAIChat::Params chatParams,
    ASet<std::int64_t> contextIds,
    page_lifecycle::DumpTail tail = {},
    memory_update::SourceChannel updateSource = {}) {
    auto dump = co_await diaryDump(diary, std::move(context), std::move(chatParams), std::move(contextIds),
                                  std::move(tail), std::move(updateSource), std::nullopt);
    co_return std::move(dump.entries);
}

/**
 * @brief Overload without a context: the `Users:` ids cannot be validated (there is no set of ids to check them
 * against), so they are all dropped and the entries stay attachable by mentioning a page title or alias.
 */
inline AFuture<AVector<Diary::EntryEx>> diarySaveEntries(Diary& diary, AString llmSummartization) {
    return diarySaveEntries(diary, std::move(llmSummartization), {});
}

}   // namespace util
