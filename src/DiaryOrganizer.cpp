#include "DiaryOrganizer.h"

#include "Diary.h"
#include "OpenAITools.h"
#include "PageEvidence.h"
#include "PageLifecycle.h"
#include "PageStructure.h"
#include "PageResolver.h"
#include "config.h"
#include "prompts.h"
#include "tools/diary_grep.h"
#include "tools/diary_read.h"
#include "tools/entry_common.h"
#include "tools/page_common.h"
#include "util/context_dedup.h"
#include "util/page_sections.h"
#include "util/publish_file.h"

#include <AUI/IO/AFileInputStream.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <tuple>

namespace diary_organizer {
namespace {

using namespace std::chrono_literals;
using context_dedup::NoteKind;

constexpr std::size_t MAX_ENTRIES = 20;
constexpr std::size_t MAX_PAGES = 2;
constexpr std::size_t MAX_CITATIONS_PER_PAGE = 3;
constexpr std::size_t MAX_READ_CODEPOINTS = 1'600;
constexpr auto WALL_LIMIT = 150s;
constexpr auto STRUCTURE_WALL_LIMIT = 280s;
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
    AString introduction;
    std::size_t visibleBlocks = 0;
    bool introductionOnly = false;
    bool structureReady = false;
    AString overview;
    int overviewCitations = 0;
    AString inputFingerprint;
    AStringVector conflictingLinks;
};

struct StructureAttempt {
    AString revision;
    std::int64_t order = 0;
    bool completed = false;
};

using StructureAttempts = AMap<AString, StructureAttempt>;

StructureAttempts readStructureAttempts(const APath& path, const AVector<Pages::Page>& pages,
                                        const maintenance_log::Session& session) {
    StructureAttempts attempts;
    if (!path.isRegularFileExists()) {
        return attempts;
    }
    try {
        auto data = AJson::fromStream(AFileInputStream(path));
        for (const auto& page : pages) {
            const auto value = data.containsOpt(page.fileName);
            if (!value || !value->isObject()) {
                continue;
            }
            const auto order = (*value)["order"].asLongIntOpt().valueOr(0);
            if ((*value)["revision"].asStringOpt().valueOr("") == page.revision && order > 0 &&
                order < std::numeric_limits<std::int64_t>::max()) {
                attempts.emplace(page.fileName, StructureAttempt { .revision = page.revision, .order = order,
                                 .completed = (*value)["completed"].asBoolOpt().valueOr(false) });
            }
        }
    } catch (const AException& e) {
        maintenance_log::log(session, "maintenance.error", { .stage = "organizer.schedule", .what = e.getMessage() });
    }
    return attempts;
}

void writeStructureAttempts(const APath& path, const StructureAttempts& attempts,
                            const maintenance_log::Session& session) {
    AJson::Object data;
    for (const auto& [name, attempt] : attempts) {
        data.emplace_back(name, AJson::Object { { "revision", attempt.revision }, { "order", attempt.order },
                                               { "completed", attempt.completed } });
    }
    try {
        path.parent().makeDirs();
        util::publishFile(path, json(std::move(data)));
    } catch (const AException& e) {
        maintenance_log::log(session, "maintenance.error", { .stage = "organizer.schedule", .what = e.getMessage() });
    }
}

void completeStructureAttempt(const APath& path, StructureAttempts& attempts, const Pages& pages,
                              const Pages::Page& source, AStringView overview, const maintenance_log::Session& session) {
    try {
        const auto text = AString::fromUtf8(AByteBuffer::fromStream(
            AFileInputStream(pages.directory() / (source.fileName + ".md"))));
        const auto published = Pages::parseFile(source.fileName, text);
        if (published.note.trim() == overview.trim()) {
            auto& attempt = attempts.at(source.fileName);
            attempt.revision = published.revision;
            attempt.completed = true;
            writeStructureAttempts(path, attempts, session);
        }
    } catch (const AException& e) {
        maintenance_log::log(session, "maintenance.error", { .stage = "organizer.schedule", .what = e.getMessage() });
    }
}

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
    const PageResolver resolver(pages);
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
        AString signature(inputFingerprint);
        for (const auto& passage : passages) {
            signature += "\n{}\t{}"_format(passage.note, passage.text);
            if (page.note.contains(passage.text)) {
                continue;
            }
            ++count;
            if (hints.size() < MAX_CITATIONS_PER_PAGE && notes.insert(passage.note).second) {
                hints << passage;
            }
        }
        auto conflicts = resolver.check(page.note).conflicts;
        if (!conflicts.empty()) {
            signature += "\n" + conflicts.join("\n");
        }
        const auto fingerprint = page_lifecycle::bodyFingerprint(signature);
        if (titles.empty()) {
            const auto& lastInput = recovered ? pending->organizerInputFp : record->second.organizerInputFp;
            if ((count == 0 && conflicts.empty()) || lastInput == fingerprint) {
                continue;
            }
        } else if (!std::ranges::any_of(titles, [&](const auto& title) {
            return page_lifecycle::foldSpelling(title) == folded;
        })) {
            continue;
        }
        selected << Target { .page = std::cref(page), .key = "pages/" + page.fileName,
                             .freshPassages = count, .hints = std::move(hints), .inputFingerprint = fingerprint,
                             .conflictingLinks = std::move(conflicts) };
    }
    std::ranges::stable_sort(selected, std::greater {}, &Target::freshPassages);
    if (selected.size() > MAX_PAGES) {
        selected.erase(selected.begin() + static_cast<std::ptrdiff_t>(MAX_PAGES), selected.end());
    }
    return selected;
}

AVector<Target> selectStructureTargets(const AVector<Pages::Page>& pages, const AStringVector& titles,
                                       const StructureAttempts& attempts) {
    const Pages::Page* selected = nullptr;
    bool selectedRepair = false;
    std::int64_t selectedOrder = 0;
    std::size_t selectedSize = 0;
    for (const auto& page : pages) {
        if (!titles.empty() && !std::ranges::any_of(titles, [&](const auto& title) {
                return page_lifecycle::foldSpelling(title) == page_lifecycle::foldSpelling(page.title);
            })) {
            continue;
        }
        const auto size = Pages::bodySize(page.note);
        if (page.note.trim().empty()) {
            continue;
        }
        std::int64_t order = 0;
        const auto attempt = attempts.find(page.fileName);
        const bool tried = attempt != attempts.end() && attempt->second.revision == page.revision;
        const bool needsIntro = (!titles.empty() || tried) &&
            page_structure::introductionBlocks(page_structure::blocks(page.note)) == 0;
        if (!needsIntro && size < page_structure::REORGANIZE_AT && Pages::stripWriteHeaders(page.note) == page.note) {
            continue;
        }
        if (tried) {
            if (attempt->second.completed && !needsIntro) {
                continue;
            }
            order = attempt->second.order;
        }
        const bool repair = needsIntro && tried && attempt->second.completed;
        if (!selected || (repair && !selectedRepair) ||
            (repair == selectedRepair && (order < selectedOrder || (order == selectedOrder && size > selectedSize)))) {
            selected = &page;
            selectedRepair = repair;
            selectedOrder = order;
            selectedSize = size;
        }
    }
    if (!selected) {
        return {};
    }
    auto blocks = page_structure::blocks(selected->note);
    const bool introductionOnly = selectedSize + page_sections::INTRODUCTION_CODEPOINTS + 2 <=
                                      Pages::MAX_BODY_CODEPOINTS && page_structure::introductionBlocks(blocks) == 0;
    return { Target { .page = std::cref(*selected), .key = "pages/" + selected->fileName,
                      .blocks = std::move(blocks), .introductionOnly = introductionOnly } };
}

class RepeatedSteps {
public:
    bool record(const AVector<Target>& targets, const AVector<IOpenAIChat::Message::ToolCall>& calls) {
        AJson::Array steps;
        for (const auto& call : calls) {
            const auto& name = call.function.name;
            const auto args = context_dedup::parseArguments(call.function.arguments);
            const auto key = args ? context_dedup::canonicalCallKey(name, *args)
                                  : "{}({})"_format(name, call.function.arguments);
            if ((name == "diary_read" || name == "diary_grep") && mInspected.insert(key).second) {
                mSteps.clear();
            }
            steps << AJson(key);
        }
        return record(targets, std::move(steps));
    }

    bool recordOutputLimit(const AVector<Target>& targets) { return record(targets, AJson::Array {}); }

private:
    bool record(const AVector<Target>& targets, AJson::Array steps) {
        AJson::Array progress;
        for (const auto& target : targets) {
            AJson::Object moves;
            for (const auto& move : target.moves) {
                AJson::Array blocks;
                for (const auto index : move.blocks) {
                    blocks << AJson(static_cast<std::int64_t>(index));
                }
                moves.emplace_back(move.title, AJson::Object { { "topic", move.topic }, { "period", move.period },
                    { "summary", move.summary }, { "topic_summary", move.topicSummary },
                    { "blocks", std::move(blocks) } });
            }
            AJson::Array proposed;
            for (const auto& source : target.proposed) {
                proposed << AJson::Array { AJson(source.note), AJson(source.text) };
            }
            progress << AJson::Object { { "read", target.read },
                { "visible_blocks", static_cast<std::int64_t>(target.visibleBlocks) },
                { "moves", context_dedup::canonicalJson(AJson(std::move(moves))) },
                { "proposed", std::move(proposed) } };
        }
        return !mSteps.insert(json({ { "progress", std::move(progress) }, { "steps", std::move(steps) } })).second;
    }

    ASet<AString> mSteps;
    ASet<AString> mInspected;
};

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
        if (first) {
            const auto intro = page_structure::introductionBlocks(target.blocks);
            text += intro > 0 ? "Keep blocks 1-{} as the introduction on this page.\n"_format(intro)
                              : AString("This page has no short prose introduction. Write one in finish_structure.\n");
        }
        for (auto i = start; i < end; ++i) {
            const auto& block = target.blocks[i];
            text += "{} [{}]: {}\n"_format(i + 1, Pages::bodySize(block),
                     entry_tools::excerpt(block, 140).replaceAll("\n", " "));
        }
        text += target.introductionOnly
            ? "Keep all existing sections and links. Read the sources and use finish_structure to add the introduction."
            : "Use move_blocks for a coherent group you can already see. Use next_blocks to continue the catalog.";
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
            if (target->moves.empty() && page_structure::introductionBlocks(target->blocks) != 0 &&
                Pages::stripWriteHeaders(target->page.get().note) == target->page.get().note) {
                return reject("no-blocks-moved");
            }
            auto introduction = AString(args["introduction"].asStringOpt().valueOr("").trim());
            if (target->introductionOnly && !introduction.empty() &&
                !std::ranges::any_of(Diary::foldedLinkTargets(introduction), [&](const auto& name) {
                    const auto* entry = resolveEntry(diary, name);
                    return entry && shownEntries.contains(entry->id);
                })) {
                return reject("introduction-needs-source: read and link an original diary entry supporting the introduction");
            }
            const auto planned = page_structure::prepare(target->page.get(), target->blocks, target->moves, pages,
                                                          page_structure::Validation::COMPLETE, introduction);
            if (const auto* reason = std::get_if<AString>(&planned)) {
                return reject(*reason);
            }
            target->introduction = std::move(introduction);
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
        const auto conflict = std::ranges::find_if(target->moves, [&](const auto& assigned) {
            return assigned.title != title &&
                std::ranges::any_of(next.blocks, [&](auto index) { return std::ranges::binary_search(assigned.blocks, index); });
        });
        if (conflict != target->moves.end()) {
            return reject("block-already-assigned-to-another-page: {}"_format(conflict->title));
        }
        auto proposal = target->moves;
        if (existing == target->moves.end()) {
            proposal << std::move(next);
        } else {
            proposal[existing - target->moves.begin()] = std::move(next);
        }
        const auto planned = page_structure::prepare(target->page.get(), target->blocks, proposal, pages,
                                                      page_structure::Validation::DRAFT);
        if (const auto* reason = std::get_if<AString>(&planned)) {
            return reject(*reason);
        }
        target->moves = std::move(proposal);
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

    AString writeOverview(const AJson& args) {
        const auto reject = [&](AString reason) {
            ++result.rejected;
            maintenance_log::log(session, "organizer.overview", { .outcome = "rejected", .reason = reason });
            return json({ { "accepted", false }, { "reason", std::move(reason) } });
        };
        const auto target = std::ranges::find(targets, args["page"].asStringOpt().valueOr(""), &Target::key);
        if (target == targets.end()) {
            return reject("page_outside_scope");
        }
        if (!target->read) {
            return reject("Existing page. Call diary_read with note={} and use its revision."_format(target->key));
        }
        if (!target->proposed.empty()) {
            return reject("citation_edit_already_staged");
        }
        const auto& page = target->page.get();
        if (args["revision"].asStringOpt().valueOr("") != page.revision) {
            return reject("stale_revision");
        }
        auto body = AString(args["body"].asStringOpt().valueOr("").trim());
        if (!page_sections::isProse(AStringView(body).substr(0, body.find('\n'))) ||
            Pages::stripWriteHeaders(body) != body || body.contains("## See also")) {
            return reject("start_with_prose_and_omit_headers_and_link_lists");
        }
        const page_view::Subject subject { .title = page.title, .aliases = page.aliases };
        if (!page_view::namesSubject(page_view::foldName(body), page_view::subjectFolds(subject))) {
            return reject("name_the_assigned_subject_in_the_overview");
        }
        const PageResolver resolver(pages);
        auto checked = resolver.check(body);
        if (!checked.conflicts.empty()) {
            return reject("conflicting_links: " + checked.conflicts.join(", "));
        }
        body = std::move(checked.text);
        ASet<AString> cited;
        ASet<AString> sourceIds;
        const auto sources = args["sources"].asArrayOpt();
        if (!sources || sources->empty()) {
            return reject("missing_sources");
        }
        for (const auto& source : *sources) {
            const auto reference = context_dedup::parseNoteReference(source.asStringOpt().valueOr(""));
            const auto* entry = resolveEntry(diary, reference.name);
            if (!entry || (reference.kind && reference.kind != NoteKind::ENTRY) ||
                diary.memoryUpdates().entryAnchors.contains(entry->id) || page_tools::isMemoryUpdate(*entry)) {
                return reject("invalid_source: " + reference.name);
            }
            const auto& id = entry->id;
            const auto shown = shownEntries.find(id);
            if (shown == shownEntries.end()) {
                return reject("read_original_source: " + id);
            }
            const auto note = entry->fileStemOrId();
            const std::array visible { page_view::Source { .note = note, .text = shown->second } };
            if (note.contains(']') || note.contains('|') ||
                page_evidence::passagesFor(page, pages, visible).empty()) {
                return reject("source_does_not_identify_subject: " + id);
            }
            sourceIds << id;
            if (note != id) {
                body.replaceAll("[[{}]]"_format(id), "[[{}]]"_format(note));
            }
            if (cited.insert(Diary::foldedNoteName(note)).second &&
                !Diary::foldedLinkTargets(body).contains(Diary::foldedNoteName(note))) {
                body += "\n- [[{}]]"_format(note);
            }
        }
        if (page.revision == "new" && cited.size() < 2) {
            return reject("read_two_distinct_originals_for_a_new_page");
        }
        const auto updates = memory_updates::parseClarifications(diary, body);
        if (!updates.error.empty()) {
            return reject(updates.error);
        }
        const auto existing = memory_updates::parseClarifications(diary, page.note);
        for (const auto& update : existing.items) {
            if (std::ranges::find(updates.items, update) == updates.items.end()) {
                return reject("preserve_existing_update: " + update.newId);
            }
        }
        for (const auto& update : updates.items) {
            if (std::ranges::find(existing.items, update) != existing.items.end()) {
                continue;
            }
            if (!sourceIds.contains(update.newId) ||
                !std::ranges::all_of(update.oldIds, [&](const auto& id) { return sourceIds.contains(id); })) {
                return reject("read_and_cite_both_sides_of_update");
            }
        }
        const auto previous = Diary::foldedLinkTargets(resolver.check(page.note).text);
        const auto links = Diary::foldedLinkTargets(body);
        for (const auto& link : previous) {
            if (!links.contains(link)) {
                return reject("preserve_existing_link: " + link);
            }
        }
        for (const auto& link : links) {
            if (!previous.contains(link) && !cited.contains(link) && !resolver.resolve(link)) {
                return reject("unknown_link: " + link);
            }
        }
        if (Pages::bodySize(body) > Pages::MAX_BODY_CODEPOINTS) {
            return reject("overview_over_budget_including_sources");
        }
        target->overview = std::move(body);
        target->overviewCitations = static_cast<int>(cited.size());
        ++result.accepted;
        maintenance_log::log(session, "organizer.overview", { .outcome = "staged", .title = page.title });
        return json({ { "accepted", true } });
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
        if (target->page.get().revision == "new" || !target->overview.empty() || !target->conflictingLinks.empty()) {
            return reject("use_write_overview");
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
                    result = header + it->note;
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
        OpenAITools tools {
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
          { .name = "finish_structure", .description = "Validate and stage the completed plan. Unassigned blocks stay on the original page.",
            .parameters = { .properties = { { "page", { .description = "Assigned pages/ path." } },
                                            { "revision", { .description = "Revision from diary_read." } },
                                            { "introduction", { .description = "Null when the catalog marks an existing introduction. Otherwise, a short self-contained paragraph on the subject and key facts. For an introduction-only repair, read an original diary entry and include its wikilink in the paragraph.", .nullable = true } } },
                            .required = { "page", "revision", "introduction" } },
            .handler = [&run](OpenAITools::Ctx ctx) -> AFuture<AString> { co_return run.structure(ctx.args, true); } },
        };
        if (!run.targets.front().introductionOnly) {
            tools.insert({ .name = "move_blocks", .description = "Assign source blocks to one thematic detail page. Repeating its title replaces the assignment. An empty block string removes it.",
            .parameters = { .properties = { { "page", { .description = "Assigned pages/ path." } },
                                            { "revision", { .description = "Revision from diary_read." } },
                                            { "title", { .description = "Canonical title of the detail page." } },
                                            { "topic", { .description = "Shared index title for several phases, or null.", .nullable = true } },
                                            { "period", { .description = "Short heading for the overview, e.g. 2026 or December 2026." } },
                                            { "summary", { .description = "One factual sentence about this phase (or the entire standalone event), up to 240 characters." } },
                                            { "topic_summary", { .description = "For a shared topic, one sentence about the whole episode for the parent overview. Use the source language, name the main participants, state what happened and how it developed or ended. Set it on one phase, with the whole episode's period. Null on other moves.", .nullable = true } },
                                            { "blocks", { .description = "Comma-separated block numbers and compact ranges, e.g. 1-4,9,12-15." } } },
                            .required = { "page", "revision", "title", "topic", "period", "summary", "topic_summary", "blocks" } },
            .handler = [&run](OpenAITools::Ctx ctx) -> AFuture<AString> { co_return run.structure(ctx.args, false); } });
        }
        return tools;
    }
    return OpenAITools {
        { .name = "list_new", .description = "List recent source candidates for each assigned page, with a short preview.",
          .dedupWhenRepeated = true, .handler = [&run](OpenAITools::Ctx) -> AFuture<AString> { co_return run.listNew(); } },
        std::move(read), std::move(grep),
        { .name = "write_overview", .description = "Submit a complete sourced overview in the language of its sources.",
          .parameters = { .properties = {
              { "page", { .description = "Assigned pages/ path." } },
              { "revision", { .description = "Current revision, or new for a creation." } },
              { "body", { .description = "Article starting with a prose introduction. Preserve existing links." } },
              { "sources", { .type = "array", .description = "Original diary entry IDs inspected with diary_read.",
                             .items = OpenAITools::Tool::Parameters::Property::make({ .type = "string" }) } },
          }, .required = { "page", "revision", "body", "sources" } },
          .handler = [&run](OpenAITools::Ctx ctx) -> AFuture<AString> { co_return run.writeOverview(ctx.args); } },
        { .name = "propose_updates", .description = "Propose one source citation for an assigned page. Call again for another fact.",
          .parameters = { .properties = { { "page", { .description = "The assigned pages/ path." } },
                                          { "revision", { .description = "The revision from your diary_read result." } },
                                          { "source", { .description = "Copy the ID from the <diary_entry id=...> tag in your read result." } },
                                          { "quote", { .description = "An exact short line or excerpt that explicitly names the page subject or an alias." } } },
                          .required = { "page", "revision", "source", "quote" } },
          .handler = [&run](OpenAITools::Ctx ctx) -> AFuture<AString> { co_return run.propose(ctx.args); } },
    };
}

AOptional<AString> publishStructure(Run& run, const Target& target) {
    const auto& parent = target.page.get();
    const auto pages = run.diary.pages().list();
    const auto current = std::ranges::find(pages, parent.fileName, &Pages::Page::fileName);
    if (current == pages.end() || current->revision != parent.revision) {
        maintenance_log::log(run.session, "organizer.structure", { .outcome = "rejected", .reason = "stale-revision",
                             .title = parent.title });
        return {};
    }
    auto prepared = page_structure::prepare(parent, target.blocks, target.moves, pages,
                                            page_structure::Validation::COMPLETE, target.introduction);
    if (const auto* reason = std::get_if<AString>(&prepared)) {
        maintenance_log::log(run.session, "organizer.structure", { .outcome = "rejected", .reason = *reason,
                             .title = parent.title });
        return {};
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
        return {};
    }
    return std::move(plan.overview);
}

}   // namespace

AFuture<Result> run(Diary& diary, Options options) {
    if (!options.openAI) {
        throw AException("pages-organize: no LLM client");
    }
    Result result;
    const auto pages = diary.pages().list();
    const bool schedule = options.scheduleStructures && options.apply && options.titles.empty();
    const auto schedulePath = diary.directory() / ".kuni" / "structure_attempts.json";
    auto attempts = schedule ? readStructureAttempts(schedulePath, pages, options.session) : StructureAttempts {};
    auto targets = options.candidate || options.updatesOnly ? AVector<Target> {}
        : selectStructureTargets(pages, options.titles, attempts);
    const bool restructuring = !targets.empty();
    const auto fresh = restructuring ? AVector<page_view::Source> {} : freshSources(diary, options.entries);
    const auto prompt = restructuring ? prompts().diaryPageStructure
        : prompts().diaryOrganizer + "\n\n" + prompts().diaryOverview;
    if (options.candidate && !fresh.empty()) {
        const auto& page = *options.candidate;
        Target target { .page = std::cref(page), .key = "pages/" + page.fileName, .read = true };
        for (const auto& source : fresh) {
            target.hints << page_evidence::Passage { .note = source.note, .text = entry_tools::excerpt(source.text, 220) };
        }
        targets << std::move(target);
    } else if (!restructuring && !options.candidate) {
        targets = selectTargets(pages, page_lifecycle::readState(diary.directory()), fresh, options.titles,
                                page_lifecycle::bodyFingerprint(prompt));
    }
    if (targets.empty()) {
        result.stoppedBy = "no-work";
        result.completed = true;
        maintenance_log::log(options.session, "organizer.done", { .outcome = "done", .entries = static_cast<int>(fresh.size()),
                             .stoppedBy = result.stoppedBy });
        co_return result;
    }
    if (schedule && restructuring) {
        std::int64_t order = 0;
        for (const auto& [name, attempt] : attempts) {
            order = std::max(order, attempt.order);
        }
        const auto& page = targets.front().page.get();
        attempts[page.fileName] = { .revision = page.revision, .order = order + 1 };
        writeStructureAttempts(schedulePath, attempts, options.session);
    }

    Run turn { .diary = diary, .session = options.session, .pages = pages,
               .targets = targets, .result = result };
    const auto tools = registerTools(turn);
    const auto reasoning = AOptional<AString>(restructuring && !targets.front().introductionOnly ? "low" : "off");
    const IOpenAIChat::Params params { .systemPrompt = prompt,
                                      .maxOutputTokens = restructuring ? 3'600 : 1'800,
                                      .config = config().llmDiary,
                                      .reasoningEffort = reasoning,
                                      .temperature = 0.f,
                                      .tools = tools.asJson() };
    AJson::Array assigned;
    for (const auto& target : targets) {
        AJson::Object item { { "page", target.key }, { "title", target.page.get().title } };
        if (!options.candidate && !restructuring) {
            item.emplace_back("existing_page_to_read", target.key);
        }
        if (!target.conflictingLinks.empty()) {
            item.emplace_back("conflicting_links_to_review", target.conflictingLinks.join(", "));
        }
        assigned << std::move(item);
    }
    AJson::Object assignment { { "assigned_pages", std::move(assigned) } };
    AString mentions;
    for (const auto& target : targets) {
        const auto& page = target.page.get();
        mentions += page.title + "\n" + page.aliases.join("\n") + "\n" + page.note + "\n";
        for (const auto& passage : target.hints) {
            mentions += passage.text + "\n";
        }
    }
    if (auto hints = page_tools::ambiguityHints(diary.pages(), pages, PageResolver(pages), mentions); !hints.empty()) {
        assignment.emplace_back("ambiguous_names", std::move(hints));
    }
    if (options.candidate) {
        assignment.emplace_back("new_page_revision", "new");
        assignment.emplace_back("candidate_sources", turn.listNew());
    }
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
    const auto deadline = std::chrono::steady_clock::now() + (restructuring ? STRUCTURE_WALL_LIMIT : WALL_LIMIT);
    int structureRetries = 0;
    RepeatedSteps repeatedSteps;
    const auto stalled = [&](AStringView reason) {
        result.stoppedBy = "no-progress";
        maintenance_log::log(options.session, "organizer.stalled", { .reason = AString(reason),
                             .title = targets.front().page.get().title });
    };
    try {
        for (;;) {
            const auto remaining =
                std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            if (remaining <= 0ms) {
                result.stoppedBy = "time-budget";
                break;
            }
            ++result.requests;
            auto response = co_await options.openAI->chat(params, messages).withTimeout(remaining);
            result.tokens += response.usage.total_tokens;
            if (response.choices.empty()) {
                result.stoppedBy = "empty-response";
                break;
            }
            auto& choice = response.choices.front();
            const auto calls = static_cast<int>(choice.message.tool_calls.size());
            if (calls == 0) {
                if (restructuring && choice.finish_reason == "length" && repeatedSteps.recordOutputLimit(targets)) {
                    stalled("repeated-output-limit");
                    break;
                }
                if (restructuring && structureRetries < 2) {
                    ++structureRetries;
                    messages << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER,
                      .content = targets.front().introductionOnly
                        ? "Read the relevant sources and use finish_structure to submit the missing introduction."
                        : "The structure plan is still open. Move one topic from the visible blocks with move_blocks, "
                                 "or get the next catalog window with next_blocks. When the complete catalog has been reviewed "
                                 "and the overview fits, call finish_structure." };
                    continue;
                }
                result.stoppedBy = choice.finish_reason == "length" ? "output-limit" :
                    restructuring ? "structure-incomplete" :
                    choice.finish_reason == "stop" && result.toolCalls ? "complete" : "incomplete";
                break;
            }
            if (repeatedSteps.record(targets, choice.message.tool_calls)) {
                stalled("repeated-tool-calls");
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
            if ((restructuring && targets.front().structureReady) ||
                std::ranges::all_of(targets, [](const auto& target) { return !target.overview.empty(); })) {
                result.stoppedBy = "complete";
                break;
            }
        }
    } catch (const AException& e) {
        if (std::chrono::steady_clock::now() >= deadline) {
            result.stoppedBy = "time-budget";
        } else {
            result.stoppedBy = "model-error";
            maintenance_log::log(options.session, "maintenance.error",
                                 { .stage = "organizer", .what = e.getMessage() });
        }
    }

    result.completed = !restructuring && result.stoppedBy == "complete";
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
            if (!target.structureReady) {
                continue;
            }
            if (!options.apply) {
                result.completed = true;
                continue;
            }
            if (const auto overview = publishStructure(turn, target)) {
                result.completed = true;
                if (schedule) {
                    completeStructureAttempt(schedulePath, attempts, diary.pages(), target.page.get(), *overview,
                                             options.session);
                }
            } else {
                result.stoppedBy = "structure-write-failed";
            }
            continue;
        }
        if (options.candidate) {
            result.draft = std::move(target.overview);
            result.citationsWritten = target.overviewCitations;
            result.completed = !result.draft.empty();
            continue;
        }
        if (!options.apply || (target.overview.empty() && target.proposed.empty())) {
            continue;
        }
        const auto& page = target.page.get();
        const auto body = target.overview.empty()
            ? page_lifecycle::appendOrganizerEvidence(diary.directory(), page, target.proposed)
            : AOptional<AString>(target.overview);
        if (!body) {
            result.completed = false;
            maintenance_log::log(options.session, "organizer.page", { .reason = "source-changed", .title = page.title });
            continue;
        }
        const auto nextInput = result.stoppedBy == "complete"
            ? AStringView(target.inputFingerprint) : AStringView {};
        const auto written = page_lifecycle::publishOrganizerPage(diary, page, *body, nextInput);
        if (written == Pages::WriteBodyResult::WRITTEN) {
            result.updatedTitles << page.title;
            const int citations = target.overviewCitations + static_cast<int>(target.proposed.size());
            result.citationsWritten += citations;
            maintenance_log::log(options.session, "page.rebuilt", { .reason = "organizer", .title = page.title,
                                 .bodyBefore = static_cast<int>(page_tools::lengthInCodepoints(page.note)),
                                 .bodyAfter = static_cast<int>(page_tools::lengthInCodepoints(*body)),
                                 .citationsWritten = citations });
        } else if (written == Pages::WriteBodyResult::STALE || written == Pages::WriteBodyResult::TOO_LARGE) {
            result.completed = false;
            maintenance_log::log(options.session, "organizer.page", { .reason = written == Pages::WriteBodyResult::STALE
                ? AString("stale-revision") : AString("page-body-too-large"), .title = page.title });
        }
    }
    if (!result.completed && result.stoppedBy == "complete") {
        result.stoppedBy = "page-write-failed";
    }
    maintenance_log::log(options.session, "organizer.done", { .outcome = result.completed ? "done" : "pending",
                         .attempts = result.requests,
                         .entries = static_cast<int>(fresh.size()), .pagesCreated = static_cast<int>(result.createdTitles.size()),
                         .pagesUpdated = static_cast<int>(result.updatedTitles.size()),
                         .applied = options.apply, .stoppedBy = result.stoppedBy, .toolCalls = result.toolCalls,
                         .tokens = result.tokens, .accepted = result.accepted, .rejected = result.rejected,
                         .citationsWritten = result.citationsWritten });
    co_return result;
}

}   // namespace diary_organizer
