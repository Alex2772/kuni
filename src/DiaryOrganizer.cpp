#include "DiaryOrganizer.h"

#include "Diary.h"
#include "OpenAITools.h"
#include "PageEvidence.h"
#include "PageLifecycle.h"
#include "PageStructure.h"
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
constexpr std::int64_t STRUCTURE_TOKEN_LIMIT = 50'000;
constexpr auto WALL_LIMIT = 150s;
constexpr std::size_t STRUCTURE_BLOCK_WINDOW = 10;

AString json(AJson::Object value) { return AJson::toString(AJson(std::move(value))); }

struct Target {
    std::reference_wrapper<const Pages::Page> page;
    AString key;
    std::size_t freshPassages = 0;
    AVector<page_evidence::Passage> hints;
    bool read = false;
    AVector<page_evidence::Passage> proposed;
    AVector<AString> blocks;
    AVector<page_structure::Move> moves;
    std::size_t visibleBlocks = 0;
    bool structureReady = false;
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

AVector<Target> selectStructureTargets(const AVector<Pages::Page>& pages, const AStringVector& titles) {
    const Pages::Page* selected = nullptr;
    for (const auto& page : pages) {
        if (!titles.empty() && !std::ranges::any_of(titles, [&](const auto& title) {
                return page_lifecycle::foldSpelling(title) == page_lifecycle::foldSpelling(page.title);
            })) {
            continue;
        }
        const auto size = Pages::bodySize(page.note);
        if (size < page_structure::REORGANIZE_AT && Pages::stripWriteHeaders(page.note) == page.note) {
            continue;
        }
        if (!selected || size > Pages::bodySize(selected->note)) {
            selected = &page;
        }
    }
    if (!selected) {
        return {};
    }
    return { Target { .page = std::cref(*selected), .key = "pages/" + selected->fileName,
                      .blocks = page_structure::blocks(selected->note) } };
}

struct Run {
    Diary& diary;
    const maintenance_log::Session& session;
    const AVector<Pages::Page>& pages;
    AVector<Target>& targets;
    Result& result;
    AMap<AString, AString> shownEntries;

    AString readStructureBlocks(Target& target, bool first) {
        const auto start = first ? 0 : target.visibleBlocks;
        const auto end = std::min(start + STRUCTURE_BLOCK_WINDOW, target.blocks.size());
        target.visibleBlocks = std::max(target.visibleBlocks, end);
        if (start == end) {
            return "The entire catalog is already in the conversation.";
        }
        auto text = "Page: {}\nRevision: {}\nBlocks {}-{} of {}. Sizes are in characters.\n"_format(
          target.key, target.page.get().revision, start + 1, end, target.blocks.size());
        for (auto i = start; i < end; ++i) {
            const auto& block = target.blocks[i];
            text += "{} [{}]: {}\n"_format(i + 1, Pages::bodySize(block),
                     entry_tools::excerpt(block, 140).replaceAll("\n", " "));
        }
        text += "Use move_blocks for a coherent group you can already see. Use next_blocks to continue the catalog.";
        return text;
    }

    AString structure(const AJson& args, bool finish) {
        const auto page = args["page"].asStringOpt().valueOr("");
        const auto target = std::ranges::find(targets, page, &Target::key);
        const auto reject = [&](AString reason) {
            ++result.rejected;
            maintenance_log::log(session, "organizer.structure", { .outcome = "rejected", .reason = reason });
            return json({ { "accepted", false }, { "reason", std::move(reason) } });
        };
        if (target == targets.end() || target->blocks.empty()) {
            return reject("page-outside-structure-scope");
        }
        if (!target->read || target->page.get().revision != args["revision"].asStringOpt().valueOr("")) {
            return reject("unread-or-stale-revision");
        }
        if (finish) {
            if (target->visibleBlocks != target->blocks.size()) {
                return reject("read-the-remaining-blocks-first");
            }
            if (target->moves.empty() && Pages::stripWriteHeaders(target->page.get().note) == target->page.get().note) {
                return reject("no-blocks-moved");
            }
            const auto planned = page_structure::prepare(target->page.get(), target->blocks, target->moves, pages);
            if (const auto* reason = std::get_if<AString>(&planned)) {
                return reject(*reason);
            }
            target->structureReady = true;
            ++result.accepted;
            maintenance_log::log(session, "organizer.structure", { .outcome = "staged", .title = target->page.get().title });
            return json({ { "accepted", true }, { "state", "ready" } });
        }
        const auto title = page_structure::canonicalTitle(args["title"].asStringOpt().valueOr(""));
        const auto existing = std::ranges::find(target->moves, title, &page_structure::Move::title);
        if (const auto blocks = args["blocks"].asStringOpt(); blocks && blocks->trim().empty() && existing != target->moves.end()) {
            target->moves.erase(existing);
            target->structureReady = false;
            return json({ { "accepted", true }, { "state", "unassigned" } });
        }
        auto move = page_structure::parseMove(args, target->blocks.size());
        if (const auto* reason = std::get_if<AString>(&move)) {
            return reject(*reason);
        }
        auto& next = std::get<page_structure::Move>(move);
        const auto topic = next.topic;
        if (next.blocks.last() >= target->visibleBlocks) {
            return reject("unread-blocks");
        }
        std::size_t nextSize = 0;
        for (const auto block : next.blocks) {
            nextSize += Pages::bodySize(target->blocks.at(block)) + 2;
        }
        if (nextSize > Pages::MAX_BODY_CODEPOINTS) {
            return reject("selected-blocks-exceed-detail-budget");
        }
        const auto overlaps = std::ranges::any_of(target->moves, [&](const auto& assigned) {
            return &assigned != (existing == target->moves.end() ? nullptr : &*existing) &&
                std::ranges::any_of(next.blocks, [&](auto index) { return std::ranges::binary_search(assigned.blocks, index); });
        });
        if (overlaps) {
            return reject("block-already-assigned-to-another-page");
        }
        if (existing == target->moves.end()) {
            target->moves << std::move(next);
        } else {
            *existing = std::move(next);
        }
        target->structureReady = false;
        ASet<std::size_t> moved;
        for (const auto& assigned : target->moves) {
            for (const auto block : assigned.blocks) {
                moved << block;
            }
        }
        std::size_t remaining = 0;
        for (std::size_t i = 0; i < target->blocks.size(); ++i) {
            if (!moved.contains(i)) {
                remaining += Pages::bodySize(target->blocks[i]) + 2;
            }
        }
        return json({ { "accepted", true }, { "state", "assigned" },
                      { "title", title }, { "topic", topic },
                      { "unassigned_characters", static_cast<std::int64_t>(remaining) } });
    }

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
                const auto header = "Page: {}\nRevision: {}\n"_format(key, it->revision);
                if (!target->blocks.empty()) {
                    result = run.readStructureBlocks(*target, true);
                } else {
                    result = header + result;
                }
            }
        }
        co_return result;
    };

    auto grep = tools::diaryGrep(run.diary);
    grep.handler = [handler = std::move(grep.handler)](OpenAITools::Ctx ctx) -> AFuture<AString> {
        co_return entry_tools::excerpt(co_await handler(std::move(ctx)), MAX_READ_CODEPOINTS);
    };
    if (std::ranges::any_of(run.targets, [](const auto& target) { return !target.blocks.empty(); })) {
        return OpenAITools {
          std::move(read), std::move(grep),
          { .name = "next_blocks", .description = "Continue the assigned page catalog from the last visible block.",
            .parameters = { .properties = { { "page", { .description = "Assigned pages/ path opened with diary_read." } },
                                            { "revision", { .description = "Revision from diary_read." } } },
                            .required = { "page", "revision" } },
            .handler = [&run](OpenAITools::Ctx ctx) -> AFuture<AString> {
                const auto page = ctx.args["page"].asStringOpt().valueOr("");
                const auto target = std::ranges::find(run.targets, page, &Target::key);
                if (target == run.targets.end() || !target->read ||
                    target->page.get().revision != ctx.args["revision"].asStringOpt().valueOr("")) {
                    co_return "Open the assigned page and use its current revision.";
                }
                co_return run.readStructureBlocks(*target, false);
            } },
          { .name = "move_blocks", .description = "Assign source blocks to one thematic detail page. Repeating its title replaces the assignment. An empty block string removes it.",
            .parameters = { .properties = { { "page", { .description = "Assigned pages/ path." } },
                                            { "revision", { .description = "Revision from diary_read." } },
                                            { "title", { .description = "Canonical title of the detail page." } },
                                            { "topic", { .description = "Shared index title for several phases, or null.", .nullable = true } },
                                            { "period", { .description = "Short heading for the overview, e.g. 2026 or December 2026." } },
                                            { "summary", { .description = "One sentence guiding the reader to these details, up to 240 characters." } },
                                            { "blocks", { .description = "Comma-separated block numbers and compact ranges, e.g. 1-4,9,12-15." } } },
                            .required = { "page", "revision", "title", "topic", "period", "summary", "blocks" } },
            .handler = [&run](OpenAITools::Ctx ctx) -> AFuture<AString> { co_return run.structure(ctx.args, false); } },
          { .name = "finish_structure", .description = "Validate and stage the completed plan. Unassigned blocks stay on the original page.",
            .parameters = { .properties = { { "page", { .description = "Assigned pages/ path." } },
                                            { "revision", { .description = "Revision from diary_read." } } },
                            .required = { "page", "revision" } },
            .handler = [&run](OpenAITools::Ctx ctx) -> AFuture<AString> { co_return run.structure(ctx.args, true); } },
        };
    }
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

bool publishStructure(Run& run, const Target& target) {
    const auto& parent = target.page.get();
    const auto pages = run.diary.pages().list();
    const auto current = std::ranges::find(pages, parent.fileName, &Pages::Page::fileName);
    if (current == pages.end() || current->revision != parent.revision) {
        maintenance_log::log(run.session, "organizer.structure", { .outcome = "rejected", .reason = "stale-revision",
                             .title = parent.title });
        return false;
    }
    auto prepared = page_structure::prepare(parent, target.blocks, target.moves, pages);
    if (const auto* reason = std::get_if<AString>(&prepared)) {
        maintenance_log::log(run.session, "organizer.structure", { .outcome = "rejected", .reason = *reason,
                             .title = parent.title });
        return false;
    }
    auto& plan = std::get<page_structure::Plan>(prepared);
    std::ranges::stable_sort(plan.details, std::greater {}, [](const auto& page) {
        return page.property("diary_structure") == "detail";
    });
    try {
        // Publish destinations first. A failed or interrupted write leaves the old overview and all of its text intact.
        for (const auto& page : plan.details) {
            if (page.revision.empty()) {
                run.diary.pages().create(page);
                run.result.createdTitles << page.title;
                maintenance_log::log(run.session, "page.written", { .title = page.title, .created = true,
                                     .mode = "organizer-structure" });
                continue;
            }
            const auto before = std::ranges::find(pages, page.fileName, &Pages::Page::fileName);
            if (before == pages.end() || before->revision != page.revision) {
                throw AException("Detail page changed: {}"_format(page.title));
            }
            const auto written = run.diary.pages().writeBody(*before, page.note, false);
            if (written == Pages::WriteBodyResult::STALE || written == Pages::WriteBodyResult::TOO_LARGE) {
                throw AException("Detail page changed: {}"_format(page.title));
            }
            if (written == Pages::WriteBodyResult::WRITTEN) {
                run.result.updatedTitles << page.title;
            }
        }
        const auto written = run.diary.pages().writeBody(parent, plan.overview, false);
        if (written == Pages::WriteBodyResult::STALE || written == Pages::WriteBodyResult::TOO_LARGE) {
            throw AException("Overview page changed: {}"_format(parent.title));
        }
        if (written == Pages::WriteBodyResult::WRITTEN) {
            run.result.updatedTitles << parent.title;
            maintenance_log::log(run.session, "page.rebuilt", { .reason = "organizer-structure", .title = parent.title,
                                 .bodyBefore = static_cast<int>(Pages::bodySize(parent.note)),
                                 .bodyAfter = static_cast<int>(Pages::bodySize(plan.overview)) });
        }
    } catch (const AException& e) {
        maintenance_log::log(run.session, "maintenance.error", { .stage = "organizer-structure", .what = e.getMessage() });
        return false;
    }
    return true;
}

}   // namespace

AFuture<Result> run(Diary& diary, Options options) {
    if (!options.openAI) {
        throw AException("pages-organize: no LLM client");
    }
    Result result;
    const auto pages = diary.pages().list();
    auto targets = selectStructureTargets(pages, options.titles);
    const bool restructuring = !targets.empty();
    const auto fresh = restructuring ? AVector<page_view::Source> {} : freshSources(diary, options.entries);
    const auto prompt = restructuring ? prompts().diaryPageStructure : prompts().diaryOrganizer;
    AString signature = page_lifecycle::bodyFingerprint(prompt);
    for (const auto& source : fresh) {
        signature += "\n{} {}"_format(source.note, page_lifecycle::bodyFingerprint(source.text));
    }
    const auto fingerprint = page_lifecycle::bodyFingerprint(signature);
    if (!restructuring && !fresh.empty()) {
        targets = selectTargets(pages, page_lifecycle::readState(diary.directory()), fresh, options.titles, fingerprint);
    }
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
                                      .maxOutputTokens = restructuring ? 3'600 : 1'800,
                                      .config = config().llmDiary,
                                      .reasoningEffort = restructuring ? AOptional<AString>("low") : config().llmReasoningEffort,
                                      .temperature = 0.f,
                                      .tools = tools.asJson() };
    AJson::Array assigned;
    for (const auto& target : targets) {
        assigned << AJson::Object { { "page", target.key }, { "title", target.page.get().title } };
    }
    AJson::Object assignment { { "assigned_pages", std::move(assigned) } };
    if (restructuring) {
        AJson::Array topics;
        for (const auto& page : pages) {
            if (page.property("diary_structure") && topics.size() < 40) {
                topics << AJson(page.title);
            }
        }
        assignment.emplace_back("existing_detail_pages", std::move(topics));
        assignment.emplace_back("focus", options.focus);
    }
    IOpenAIChat::Session messages { { .role = IOpenAIChat::Message::Role::USER,
                                    .content = json(std::move(assignment)) } };
    const auto start = std::chrono::steady_clock::now();
    const auto wallLimit = restructuring ? 280s : WALL_LIMIT;
    const auto requestLimit = restructuring ? 120'000ms : 60'000ms;
    const auto requestCount = restructuring ? 16 : MAX_REQUESTS;
    const auto tokenLimit = restructuring ? STRUCTURE_TOKEN_LIMIT : MAX_TOKENS;
    int structureRetries = 0;
    result.stoppedBy = "request-budget";
    try {
        for (; result.requests < requestCount;) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                start + wallLimit - std::chrono::steady_clock::now());
            if (remaining <= 0ms) {
                result.stoppedBy = "time-budget";
                break;
            }
            ++result.requests;
            auto response = co_await options.openAI->chat(params, messages).withTimeout(std::min(remaining, requestLimit));
            result.tokens += response.usage.total_tokens;
            if (response.choices.empty()) {
                result.stoppedBy = "empty-response";
                break;
            }
            auto& choice = response.choices.front();
            const auto calls = static_cast<int>(choice.message.tool_calls.size());
            if (calls == 0) {
                if (restructuring && structureRetries < 2 &&
                    result.requests < requestCount && result.tokens < tokenLimit) {
                    ++structureRetries;
                    messages << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER,
                      .content = "The structure plan is still open. Move one topic from the visible blocks with move_blocks, "
                                 "or get the next catalog window with next_blocks. When the complete catalog has been reviewed "
                                 "and the overview fits, call finish_structure." };
                    continue;
                }
                result.stoppedBy = choice.finish_reason == "length" ? "output-limit" :
                    restructuring ? "structure-incomplete" :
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
            if (restructuring && targets.front().structureReady) {
                result.stoppedBy = "complete";
                break;
            }
            if (result.tokens >= tokenLimit) {
                result.stoppedBy = "token-budget";
                break;
            }
        }
    } catch (const AException& e) {
        result.stoppedBy = "model-error";
        maintenance_log::log(options.session, "maintenance.error", { .stage = "organizer", .what = e.getMessage() });
    }

    for (auto& target : targets) {
        if (restructuring) {
            if (!target.structureReady && !target.moves.empty() && target.visibleBlocks == target.blocks.size() &&
                std::holds_alternative<page_structure::Plan>(
                    page_structure::prepare(target.page.get(), target.blocks, target.moves, pages))) {
                target.structureReady = true;
                ++result.accepted;
                maintenance_log::log(options.session, "organizer.structure", { .outcome = "staged",
                                     .reason = "validated-on-stop", .title = target.page.get().title });
            }
            if (target.structureReady && options.apply && !publishStructure(turn, target)) {
                result.stoppedBy = "structure-write-failed";
            }
            continue;
        }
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
        } else if (written == Pages::WriteBodyResult::STALE || written == Pages::WriteBodyResult::TOO_LARGE) {
            maintenance_log::log(options.session, "organizer.page", { .reason = written == Pages::WriteBodyResult::STALE
                ? AString("stale-revision") : AString("page-body-too-large"), .title = page.title });
        }
    }
    maintenance_log::log(options.session, "organizer.done", { .attempts = result.requests,
                         .entries = static_cast<int>(fresh.size()), .pagesCreated = static_cast<int>(result.createdTitles.size()),
                         .pagesUpdated = static_cast<int>(result.updatedTitles.size()),
                         .applied = options.apply, .stoppedBy = result.stoppedBy, .toolCalls = result.toolCalls,
                         .tokens = result.tokens, .accepted = result.accepted, .rejected = result.rejected,
                         .citationsWritten = result.citationsWritten });
    co_return result;
}

}   // namespace diary_organizer
