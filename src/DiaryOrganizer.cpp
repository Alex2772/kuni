#include "DiaryOrganizer.h"

#include "Diary.h"
#include "OpenAITools.h"
#include "PageEvidence.h"
#include "PageLifecycle.h"
#include "config.h"
#include "prompts.h"
#include "tools/diary_grep.h"
#include "tools/diary_read.h"
#include "tools/entry_common.h"
#include "tools/page_common.h"
#include "util/context_dedup.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <tuple>

namespace diary_organizer {
namespace {

using namespace std::chrono_literals;
using context_dedup::NoteKind;

constexpr std::size_t MAX_ENTRIES = 20;
constexpr std::size_t MAX_PAGES = 2;
constexpr std::size_t MAX_CITATIONS_PER_PAGE = 3;
constexpr std::size_t MAX_READ_CODEPOINTS = 1'600;
constexpr int MAX_REQUESTS = 8;
constexpr int MAX_TOOL_CALLS = 24;
constexpr std::int64_t MAX_TOKENS = 24'000;
constexpr auto WALL_LIMIT = 150s;

AString json(AJson::Object value) { return AJson::toString(AJson(std::move(value))); }

struct Target {
    std::reference_wrapper<const Pages::Page> page;
    AString key;
    std::size_t freshPassages = 0;
    AVector<page_evidence::Passage> hints;
    bool read = false;
    AVector<page_evidence::Passage> proposed;
};

const Diary::EntryEx* resolveEntry(Diary& diary, AStringView name) {
    if (const auto* byName = diary.entryByNoteName(name)) {
        return byName;
    }
    if (!Digests::isAllDigits(name)) {
        return nullptr;
    }
    const auto& entries = diary.list();
    const auto byId = std::ranges::find(entries, AString(name), &Diary::EntryEx::id);
    return byId == entries.end() ? nullptr : &*byId;
}

AVector<page_view::Source> freshSources(Diary& diary, const AStringVector& requested) {
    struct DatedEntry {
        std::reference_wrapper<const Diary::EntryEx> entry;
        std::int64_t date;
    };
    AVector<DatedEntry> recent;
    const auto eligible = [&diary](const Diary::EntryEx& entry) {
        return !entry.freeformBody.empty() && !diary.memoryUpdates().entryAnchors.contains(entry.id) &&
               !page_tools::isMemoryUpdate(entry);
    };
    if (!requested.empty()) {
        ASet<AString> seen;
        for (const auto& name : requested) {
            const auto reference = context_dedup::parseNoteReference(name);
            const auto entry = resolveEntry(diary, reference.name);
            if (entry && eligible(*entry) && seen.insert(entry->id).second) {
                recent << DatedEntry { .entry = std::cref(*entry), .date = page_lifecycle::entryDateUnix(*entry).valueOr(0) };
            }
        }
    } else {
        for (const auto& entry : diary.list()) {
            if (eligible(entry)) {
                recent << DatedEntry { .entry = std::cref(entry), .date = page_lifecycle::entryDateUnix(entry).valueOr(0) };
            }
        }
        const auto limit = std::min(recent.size(), MAX_ENTRIES);
        std::ranges::partial_sort(recent, recent.begin() + static_cast<std::ptrdiff_t>(limit), [](const auto& a, const auto& b) {
            return std::tie(a.date, a.entry.get().id) > std::tie(b.date, b.entry.get().id);
        });
    }

    AVector<page_view::Source> sources;
    for (const auto& item : recent) {
        if (sources.size() == MAX_ENTRIES) {
            break;
        }
        const auto& entry = item.entry.get();
        sources << page_view::Source { .note = entry.fileStemOrId(), .text = entry.freeformBody };
    }
    return sources;
}

AVector<Target> selectTargets(const AVector<Pages::Page>& pages,
                              const page_lifecycle::State& state,
                              const AVector<page_view::Source>& fresh,
                              const AStringVector& titles,
                              AStringView inputFingerprint) {
    AVector<Target> selected;
    for (const auto& page : pages) {
        const auto folded = page_lifecycle::foldSpelling(page.title);
        const auto record = state.pages.find(folded);
        if (record == state.pages.end()) {
            continue;
        }
        const auto bodyFp = page_lifecycle::bodyFingerprint(page.note);
        const auto& pending = record->second.pendingWrite;
        const bool recovered = pending && pending->bodyFp == bodyFp;
        if (!recovered && record->second.ownedBodyFp != bodyFp) {
            continue;
        }
        const auto passages = page_evidence::passagesFor(page, pages, fresh);
        AVector<page_evidence::Passage> hints;
        ASet<AString> notes;
        std::size_t count = 0;
        for (const auto& passage : passages) {
            if (page.note.contains(passage.text)) {
                continue;
            }
            ++count;
            if (hints.size() < MAX_CITATIONS_PER_PAGE && notes.insert(passage.note).second) {
                hints << passage;
            }
        }
        if (titles.empty()) {
            const auto& lastInput = recovered ? pending->organizerInputFp : record->second.organizerInputFp;
            if (count == 0 || lastInput == inputFingerprint) {
                continue;
            }
        } else if (!std::ranges::any_of(titles, [&](const auto& title) {
            return page_lifecycle::foldSpelling(title) == folded;
        })) {
            continue;
        }
        selected << Target { .page = std::cref(page), .key = "pages/" + page.fileName,
                             .freshPassages = count, .hints = std::move(hints) };
    }
    std::ranges::stable_sort(selected, std::greater {}, &Target::freshPassages);
    if (selected.size() > MAX_PAGES) {
        selected.erase(selected.begin() + static_cast<std::ptrdiff_t>(MAX_PAGES), selected.end());
    }
    return selected;
}

struct Run {
    Diary& diary;
    const maintenance_log::Session& session;
    const AVector<Pages::Page>& pages;
    AVector<Target>& targets;
    Result& result;
    AMap<AString, AString> shownEntries;

    AString listNew() const {
        AJson::Array candidates;
        for (const auto& target : targets) {
            AJson::Array notes;
            for (const auto& hint : target.hints) {
                notes << AJson::Object { { "note", "./" + hint.note },
                                         { "preview", hint.text } };
            }
            candidates << AJson::Object { { "page", target.key }, { "entries", std::move(notes) } };
        }
        return json({ { "candidates", std::move(candidates) } });
    }

    AString propose(const AJson& args) {
        const auto pageKey = args["page"].asStringOpt().valueOr("");
        const auto revision = args["revision"].asStringOpt().valueOr("");
        const auto name = args["source"].asStringOpt().valueOr("");
        const auto quote = args["quote"].asStringOpt().valueOr("");
        const auto reject = [&](AString reason) {
            ++result.rejected;
            maintenance_log::log(session, "organizer.proposal", { .outcome = "rejected", .reason = reason });
            return json({ { "accepted", false }, { "reason", std::move(reason) } });
        };
        const auto target = std::ranges::find(targets, pageKey, &Target::key);
        if (target == targets.end()) {
            return reject("page_outside_scope");
        }
        if (!target->read || target->page.get().revision != revision) {
            return reject("unread_or_stale_revision");
        }
        const auto reference = context_dedup::parseNoteReference(name);
        const auto* entry = resolveEntry(diary, reference.name);
        if (!entry || (reference.kind && reference.kind != NoteKind::ENTRY) ||
            diary.memoryUpdates().entryAnchors.contains(entry->id) || page_tools::isMemoryUpdate(*entry)) {
            return reject("invalid_source");
        }
        const auto shown = shownEntries.find(entry->id);
        if (shown == shownEntries.end() || quote.empty() || !shown->second.contains(quote) ||
            !entry->freeformBody.contains(quote) || entry->fileStemOrId().contains("]") ||
            entry->fileStemOrId().contains("|")) {
            return reject("quote_not_in_read_source");
        }
        const std::array only { page_view::Source { .note = entry->fileStemOrId(), .text = quote } };
        const auto passages = page_evidence::passagesFor(target->page.get(), pages, only);
        if (!std::ranges::any_of(passages, [&](const auto& hit) { return hit.text == quote; })) {
            return reject("quote_does_not_name_page_subject");
        }
        if (target->page.get().note.contains(quote) || std::ranges::any_of(target->proposed, [&](const auto& p) {
            return p.text == quote;
        })) {
            return reject("already_present");
        }
        if (target->proposed.size() == MAX_CITATIONS_PER_PAGE) {
            return reject("page_citation_limit");
        }
        target->proposed << page_evidence::Passage { .note = entry->fileStemOrId(), .text = quote };
        if (!page_lifecycle::appendOrganizerEvidence(diary.directory(), target->page.get(), target->proposed)) {
            target->proposed.pop_back();
            return reject("page_budget_or_stale_source");
        }
        ++result.accepted;
        maintenance_log::log(session, "organizer.proposal", { .id = entry->fileStemOrId(),
                             .outcome = "staged", .title = target->page.get().title });
        return json({ { "accepted", true }, { "page", pageKey } });
    }
};

OpenAITools registerTools(Run& run) {
    auto read = tools::diaryRead(run.diary, tools::DiaryReadUsage::READ_ONLY);
    read.description += " Long notes are excerpted. Open each assigned page by its listed path to get its revision.";
    read.handler = [&run, handler = std::move(read.handler)](OpenAITools::Ctx ctx) -> AFuture<AString> {
        const auto reference = context_dedup::parseNoteReference(ctx.args["note"].asStringOpt().valueOr(""));
        auto result = entry_tools::excerpt(co_await handler(std::move(ctx)), MAX_READ_CODEPOINTS);
        if (!reference.kind || reference.kind == NoteKind::ENTRY) {
            if (const auto* entry = resolveEntry(run.diary, reference.name)) {
                const auto prefix = "<diary_entry id=\"{}\">\n"_format(entry->id);
                if (result.startsWith(prefix)) {
                    const auto visible = AStringView(result).substr(prefix.size());
                    run.shownEntries.try_emplace(entry->id, AString(visible.substr(0, visible.find("\n</diary_entry>"))));
                }
            }
        }
        const auto key = "pages/" + reference.name;
        const auto target = std::ranges::find(run.targets, key, &Target::key);
        if (reference.kind == NoteKind::PAGE && target != run.targets.end()) {
            const auto current = run.diary.pages().list();
            const auto it = std::ranges::find(current, reference.name, &Pages::Page::fileName);
            if (it != current.end() && it->revision == target->page.get().revision) {
                target->read = true;
                result = "Page: {}\nRevision: {}\n"_format(key, it->revision) + result;
            }
        }
        co_return result;
    };

    auto grep = tools::diaryGrep(run.diary);
    grep.handler = [handler = std::move(grep.handler)](OpenAITools::Ctx ctx) -> AFuture<AString> {
        co_return entry_tools::excerpt(co_await handler(std::move(ctx)), MAX_READ_CODEPOINTS);
    };
    return OpenAITools {
        { .name = "list_new", .description = "List recent source candidates for each assigned page, with a short preview.",
          .dedupWhenRepeated = true, .handler = [&run](OpenAITools::Ctx) -> AFuture<AString> { co_return run.listNew(); } },
        std::move(read), std::move(grep),
        { .name = "propose_updates", .description = "Propose one source citation for an assigned page. Call again for another fact.",
          .parameters = { .properties = { { "page", { .description = "The assigned pages/ path." } },
                                          { "revision", { .description = "The revision from your diary_read result." } },
                                          { "source", { .description = "Copy the ID from the <diary_entry id=...> tag in your read result." } },
                                          { "quote", { .description = "An exact short line or excerpt that explicitly names the page subject or an alias." } } },
                          .required = { "page", "revision", "source", "quote" } },
          .handler = [&run](OpenAITools::Ctx ctx) -> AFuture<AString> { co_return run.propose(ctx.args); } },
    };
}

}   // namespace

AFuture<Result> run(Diary& diary, Options options) {
    if (!options.openAI) {
        throw AException("pages-organize: no LLM client");
    }
    Result result;
    const auto fresh = freshSources(diary, options.entries);
    const auto pages = diary.pages().list();
    const auto prompt = prompts().diaryOrganizer;
    AString signature = page_lifecycle::bodyFingerprint(prompt);
    for (const auto& source : fresh) {
        signature += "\n{} {}"_format(source.note, page_lifecycle::bodyFingerprint(source.text));
    }
    const auto fingerprint = page_lifecycle::bodyFingerprint(signature);
    auto targets = fresh.empty() ? AVector<Target> {} :
        selectTargets(pages, page_lifecycle::readState(diary.directory()), fresh, options.titles, fingerprint);
    if (targets.empty()) {
        result.stoppedBy = "no-work";
        maintenance_log::log(options.session, "organizer.done", { .entries = static_cast<int>(fresh.size()),
                             .stoppedBy = result.stoppedBy });
        co_return result;
    }

    Run turn { .diary = diary, .session = options.session, .pages = pages,
               .targets = targets, .result = result };
    const auto tools = registerTools(turn);
    const IOpenAIChat::Params params { .systemPrompt = prompt,
                                      .maxOutputTokens = 1'800,
                                      .config = config().llmDiary,
                                      .temperature = 0.f,
                                      .tools = tools.asJson() };
    AJson::Array assigned;
    for (const auto& target : targets) {
        assigned << AJson::Object { { "page", target.key }, { "title", target.page.get().title } };
    }
    IOpenAIChat::Session messages { { .role = IOpenAIChat::Message::Role::USER,
                                    .content = json({ { "assigned_pages", std::move(assigned) } }) } };
    const auto start = std::chrono::steady_clock::now();
    result.stoppedBy = "request-budget";
    try {
        for (; result.requests < MAX_REQUESTS;) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                start + WALL_LIMIT - std::chrono::steady_clock::now());
            if (remaining <= 0ms) {
                result.stoppedBy = "time-budget";
                break;
            }
            ++result.requests;
            auto response = co_await options.openAI->chat(params, messages).withTimeout(std::min(remaining, 60'000ms));
            result.tokens += response.usage.total_tokens;
            if (response.choices.empty()) {
                result.stoppedBy = "empty-response";
                break;
            }
            auto& choice = response.choices.front();
            const auto calls = static_cast<int>(choice.message.tool_calls.size());
            if (calls == 0) {
                result.stoppedBy = choice.finish_reason == "length" ? "output-limit" :
                    choice.finish_reason == "stop" && result.toolCalls ? "complete" : "incomplete";
                break;
            }
            if (calls > MAX_TOOL_CALLS - result.toolCalls) {
                result.stoppedBy = "tool-budget";
                break;
            }
            result.toolCalls += calls;
            auto& answer = choice.message;
            for (const auto& call : answer.tool_calls) {
                maintenance_log::log(options.session, "organizer.tool", { .id = call.id, .tool = call.function.name });
            }
            auto replies = co_await tools.handleToolCalls(answer.tool_calls, nullptr, messages);
            messages << std::move(answer);
            messages << std::move(replies);
            if (result.tokens >= MAX_TOKENS) {
                result.stoppedBy = "token-budget";
                break;
            }
        }
    } catch (const AException& e) {
        result.stoppedBy = "model-error";
        maintenance_log::log(options.session, "maintenance.error", { .stage = "organizer", .what = e.getMessage() });
    }

    for (const auto& target : targets) {
        if (!options.apply || (!target.read && target.proposed.empty())) {
            continue;
        }
        const auto& page = target.page.get();
        const auto body = page_lifecycle::appendOrganizerEvidence(diary.directory(), page, target.proposed);
        if (!body) {
            maintenance_log::log(options.session, "organizer.page", { .reason = "source-changed", .title = page.title });
            continue;
        }
        const auto nextInput = result.stoppedBy == "complete" ? AStringView(fingerprint) : AStringView {};
        const auto written = page_lifecycle::publishOrganizerPage(diary, page, *body, nextInput);
        if (written == Pages::WriteBodyResult::WRITTEN) {
            result.updatedTitles << page.title;
            result.citationsWritten += static_cast<int>(target.proposed.size());
            maintenance_log::log(options.session, "page.rebuilt", { .reason = "organizer", .title = page.title,
                                 .bodyBefore = static_cast<int>(page_tools::lengthInCodepoints(page.note)),
                                 .bodyAfter = static_cast<int>(page_tools::lengthInCodepoints(*body)),
                                 .citationsWritten = static_cast<int>(target.proposed.size()) });
        } else if (written == Pages::WriteBodyResult::STALE) {
            maintenance_log::log(options.session, "organizer.page", { .reason = "stale-revision", .title = page.title });
        }
    }
    maintenance_log::log(options.session, "organizer.done", { .attempts = result.requests,
                         .entries = static_cast<int>(fresh.size()), .pagesUpdated = static_cast<int>(result.updatedTitles.size()),
                         .applied = options.apply, .stoppedBy = result.stoppedBy, .toolCalls = result.toolCalls,
                         .tokens = result.tokens, .accepted = result.accepted, .rejected = result.rejected,
                         .citationsWritten = result.citationsWritten });
    co_return result;
}

}   // namespace diary_organizer
