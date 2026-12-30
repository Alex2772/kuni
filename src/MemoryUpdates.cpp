#include "MemoryUpdates.h"

#include "Diary.h"
#include "util/context_dedup.h"

#include <algorithm>

namespace memory_updates {
namespace {

struct Original {
    AString id;
    AString note;
};

AOptional<Original> original(const Diary& diary, AStringView link) {
    const auto reference = context_dedup::parseNoteReference(link);
    if (reference.name.empty() || (reference.kind && *reference.kind != context_dedup::NoteKind::ENTRY)) {
        return std::nullopt;
    }
    if (const auto* entry = diary.entryByNoteName(reference.name)) {
        return Original { .id = entry->id, .note = entry->fileStemOrId() };
    }
    if (!Digests::isAllDigits(reference.name)) {
        return std::nullopt;
    }
    const auto& entries = diary.list();
    const auto entry = std::ranges::find(entries, reference.name, &Diary::EntryEx::id);
    if (entry == entries.end()) {
        return std::nullopt;
    }
    return Original { .id = entry->id, .note = entry->fileStemOrId() };
}

bool matches(const memory_update::Update& update, AStringView text) {
    return update.supplements || memory_update::uniqueMatch(text, update.oldText).hasValue();
}

void collectSubjectEntries(
    const Diary& diary,
    const AVector<Digests::Digest>& digests,
    const Digests::Digest& digest,
    std::int64_t pageId,
    ASet<AString>& visited,
    ASet<AString>& entries) {
    if (visited.contains(digest.id)) {
        return;
    }
    visited << digest.id;
    for (const auto& source : Digests::classifySources(diary, digests, digest)) {
        if (source.kind == Digests::Source::Kind::ENTRY) {
            if (const auto* entry = diary.entryByNoteName(source.noteName); entry && entry->users.contains(pageId)) {
                entries << entry->id;
            }
        } else if (source.kind == Digests::Source::Kind::DIGEST && source.level < digest.level) {
            if (auto child = Digests::findIn(digests, source.id)) {
                collectSubjectEntries(diary, digests, *child, pageId, visited, entries);
            }
        }
    }
}

}   // namespace

Clarifications parseClarifications(const Diary& diary, AStringView body) {
    constexpr AStringView MARKER = "> [!update]";
    constexpr std::size_t MAX_TEXT = 300;
    if (!body.contains(MARKER)) {
        return {};
    }
    Clarifications result;
    const auto lines = body.split('\n');
    for (std::size_t i = 0; i < lines.size(); ++i) {
        auto header = AStringView(lines[i]).trim(" \t\r");
        if (!header.startsWith(MARKER)) {
            continue;
        }
        header = header.substr(MARKER.size()).trim();
        if (header.empty() || i + 1 == lines.size()) {
            return { .error = "expected > [!update] [[old]] followed by > Clarification. [[new]]" };
        }
        const auto line = AStringView(lines[++i]).trim(" \t\r");
        const auto at = line.rfind("[[");
        if (!line.startsWith("> ") || at == AStringView::NPOS || !line.endsWith("]]")) {
            return { .error = "end the clarification line with a newer original [[note]]" };
        }
        const auto text = line.substr(2, at - 2).trim();
        if (text.empty() || Pages::bodySize(text) > MAX_TEXT || text.contains("[[") || text.contains("]]")) {
            return { .error = "use 1–300 characters of plain text before the newer source" };
        }
        const auto newer = original(diary, line.substr(at));
        if (!newer || newer->id.toLong().valueOr(0) <= 0) {
            return { .error = "unknown newer entry: " + AString(line.substr(at)) };
        }
        Clarification item { .newId = newer->id, .newNote = newer->note, .text = AString(text) };
        while (!header.empty()) {
            const auto end = header.find("]]");
            if (!header.startsWith("[[") || end == AStringView::NPOS) {
                return { .error = "list only original [[notes]] after > [!update]" };
            }
            const auto link = header.substr(0, end + 2);
            const auto older = original(diary, link);
            if (!older || older->id.toLong().valueOr(0) <= 0 ||
                older->id.toLong().valueOr(0) >= item.newId.toLong().valueOr(0)) {
                return { .error = "expected an existing older entry: " + AString(link) };
            }
            if (!item.oldIds.contains(older->id)) {
                item.oldIds << older->id;
            }
            header = header.substr(end + 2).trim();
        }
        result.items << std::move(item);
    }
    return result;
}

AMap<AString, AString> buildPageClarifications(Diary& diary) {
    AMap<AString, AString> result;
    AMap<AString, std::int64_t> newest;
    for (const auto& page : diary.pages().list()) {
        const auto parsed = parseClarifications(diary, page.note);
        for (const auto& item : parsed.items) {
            const auto date = item.newId.toLong().valueOr(0);
            for (const auto& id : item.oldIds) {
                if (date <= newest[id]) {
                    continue;
                }
                newest[id] = date;
                auto text = item.text;
                text.replaceAll("&", "&amp;");
                text.replaceAll("<", "&lt;");
                text.replaceAll(">", "&gt;");
                result[id] = "Page clarification: {} [[{}]]\nEarlier entry: "_format(text, item.newNote);
            }
        }
    }
    return result;
}

void merge(AVector<Record>& result, const AVector<Record>& updates) {
    for (const auto& record : updates) {
        if (std::none_of(result.begin(), result.end(), [&](const Record& existing) { return existing.id == record.id; })) {
            result << record;
        }
    }
}

AOptional<Target> resolveTarget(Diary& diary, const memory_update::Update& update) {
    if (update.target.empty()) {
        const auto page = diary.pages().byId(update.pageId);
        return page && matches(update, page->note) ? AOptional<Target>(Target {}) : std::nullopt;
    }
    if (Digests::isAllDigits(update.target)) {
        for (const auto& entry : diary.list()) {
            if (entry.id == update.target && entry.users.contains(update.pageId) && matches(update, entry.freeformBody)) {
                return Target { .id = entry.id, .sourceEntries = { entry.id } };
            }
        }
        return std::nullopt;
    }
    const auto digests = diary.digests().list();
    const auto digest = Digests::findIn(digests, update.target);
    if (!digest || digest->level <= 0 || !matches(update, digest->text)) {
        return std::nullopt;
    }
    ASet<AString> visited;
    ASet<AString> entries;
    collectSubjectEntries(diary, digests, *digest, update.pageId, visited, entries);
    if (entries.empty()) {
        return std::nullopt;
    }
    return Target { .id = digest->id, .sourceEntries = AStringVector(entries.begin(), entries.end()) };
}

Index buildIndex(const Diary& diary) {
    Index result;
    AVector<Record> records;
    for (const auto& entry : diary.list()) {
        for (const auto& property : entry.extraFrontmatter) {
            auto update = memory_update::fromProperty(property);
            if (!update || entry.users.size() != 1 || entry.users.front() != update->pageId ||
                (update->target.empty() && !update->supplements)) {
                continue;
            }
            const auto updateTitle = Diary::titleFromBody(entry.freeformBody);
            records << Record {
                .update = std::move(*update),
                .id = entry.id,
                .noteName = entry.fileStemOrId(),
                .subject =
                    updateTitle.startsWith("Memory update for ")
                        ? AString(AStringView(updateTitle).substr(AStringView("Memory update for ").size()))
                        : AString("page {}"_format(entry.users.front())),
            };
        }
    }
    std::stable_sort(records.begin(), records.end(), [](const Record& a, const Record& b) {
        return a.id.toLong().valueOr(0) > b.id.toLong().valueOr(0);
    });
    AMap<AString, const Record*> byId;
    for (const auto& record : records) {
        byId.emplace(record.id, &record);
    }
    auto digests = diary.digests().list();
    ASet<AString> digestIds;
    for (const auto& digest : digests) {
        digestIds << digest.id;
    }
    ASet<AString> superseded;
    for (const auto& record : records) {
        if (superseded.contains(record.id)) {
            continue;
        }
        auto& current = result.pages[record.update.pageId];
        if (!record.update.supplements && std::any_of(current.begin(), current.end(), [&](const Record& newer) {
                return !newer.update.supplements && record.update.target == newer.update.target &&
                       record.update.oldText == newer.update.oldText;
            })) {
            continue;
        }
        current << record;
        auto target = record.update.target;
        auto newerId = record.id.toLong().valueOr(0);
        auto sourceEntries = record.update.sourceEntries;
        while (!target.empty()) {
            result.direct[target] << record;
            const auto prior = byId.find(target);
            if (prior == byId.end() || prior->second->update.pageId != record.update.pageId) {
                break;
            }
            const auto olderId = prior->first.toLong().valueOr(0);
            if (olderId >= newerId) {
                break;
            }
            if (!record.update.supplements) {
                superseded << prior->first;
            }
            sourceEntries = prior->second->update.sourceEntries;
            target = prior->second->update.target;
            newerId = olderId;
        }
        for (const auto& id : sourceEntries) {
            merge(result.entryAnchors[id], { record });
            if (!Digests::isAllDigits(target) && !digestIds.contains(target)) {
                merge(result.direct[id], { record });
            }
        }
    }
    if (result.direct.empty() && std::none_of(digests.begin(), digests.end(), [](const auto& digest) {
            return !digest.appliedUpdates.empty();
        })) {
        return result;
    }
    std::stable_sort(digests.begin(), digests.end(), [](const auto& a, const auto& b) { return a.level < b.level; });
    for (const auto& digest : digests) {
        AVector<Record> updates;
        if (auto found = result.direct.find(digest.id); found != result.direct.end()) {
            updates = found->second;
        }
        for (const auto& source : Digests::classifySources(diary, digests, digest)) {
            if (source.kind == Digests::Source::Kind::ENTRY) {
                if (auto found = result.direct.find(source.id); found != result.direct.end()) {
                    merge(updates, found->second);
                }
            } else if (source.kind == Digests::Source::Kind::DIGEST && source.level < digest.level) {
                if (auto found = result.digests.find(source.id); found != result.digests.end()) {
                    merge(updates, found->second);
                }
            }
        }
        if (!updates.empty() || !digest.appliedUpdates.empty()) {
            if (pending(digest, updates)) {
                result.pendingNoteNames << digest.fileName;
            }
            result.digests.emplace(digest.id, std::move(updates));
        }
    }
    return result;
}

bool pending(const Digests::Digest& digest, const AVector<Record>& updates) {
    return digest.appliedUpdates.size() != updates.size() || std::any_of(updates.begin(), updates.end(), [&](const Record& record) {
               return !digest.appliedUpdates.contains(record.id);
           });
}

AString render(const AVector<Record>& updates) {
    AString text;
    for (const auto& record : updates) {
        text += "{} · {} — «{}» · [[{}]]\n"_format(
            record.update.supplements ? "Verified addition" : "Verified update",
            record.subject,
            memory_update::quotedText(record.update),
            record.noteName);
    }
    return text;
}

}   // namespace memory_updates
