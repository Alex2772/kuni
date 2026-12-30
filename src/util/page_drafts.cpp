#include "page_drafts.h"

#include "Diary.h"
#include "MaintenanceLog.h"
#include "prompts.h"
#include "tools/page_common.h"
#include "util/publish_file.h"

#include <AUI/IO/AFileInputStream.h>
#include <AUI/Json/AJson.h>
#include <AUI/Logging/ALogger.h>

#include <algorithm>
#include <chrono>
#include <mutex>

namespace page_drafts {
namespace {

std::mutex gDraftsMutex;
constexpr auto SESSION = "dump";

APath directory(Diary& diary) { return diary.directory() / ".kuni" / "page_drafts"; }

void save(const Draft& draft, bool replace = true) {
    AJson::Array revisions;
    for (const auto& revision : draft.readRevisions) {
        revisions << AJson(revision);
    }
    AJson::Array sources;
    for (const auto& name : draft.sourceEntries) {
        sources << AJson(name);
    }
    try {
        util::publishFile(draft.path, AJson::toString(AJson::Object {
            { "text", draft.text },
            { "reason", draft.reason },
            { "read_revisions", std::move(revisions) },
            { "approved_title", draft.approvedTitle },
            { "approved_id", draft.approvedId },
            { "approved_revision", draft.approvedRevision },
            { "source_entries", std::move(sources) },
        }), replace);
    } catch (const AException& e) {
        // Worker treats errors mentioning JSON as a damaged conversation and drops the context.
        ALogger::warn("PageDrafts") << "Could not persist draft: " << e.getMessage();
        throw AIOException("Could not persist pending page draft");
    }
}

Draft read(const APath& path) {
    AByteBuffer data;
    data << AFileInputStream(path);
    const auto json = AJson::fromString(AString(AStringView(data.data(), data.size())));
    Draft draft {
        .path = path,
        .text = json["text"].asString(),
        .reason = json["reason"].asString(),
        .approvedTitle = json["approved_title"].asString(),
        .approvedId = json["approved_id"].asString(),
        .approvedRevision = json["approved_revision"].asString(),
    };
    for (const auto& revision : json["read_revisions"].asArray()) {
        draft.readRevisions << revision.asString();
    }
    if (const auto sources = json["source_entries"].asArrayOpt()) {
        for (const auto& name : *sources) {
            draft.sourceEntries << name.asString();
        }
    }
    return draft;
}

bool identityRejection(AStringView reason) {
    return reason == "page-id-mismatch" || reason == "page-does-not-exist" || reason == "ambiguous-target" ||
           reason == "identity-needs-confirmation";
}

AOptional<Pages::Page> targetFromRead(const AVector<Pages::Page>& pages, const Draft& draft,
                                     const ASet<AString>& revisions) {
    const auto piece = Pages::fromPiece(draft.text);
    if (!piece || !identityRejection(draft.reason) || !draft.approvedId.empty() ||
        piece->property("mode").valueOr("").lowercase() != "append") {
        return {};
    }
    AOptional<Pages::Page> target;
    for (const auto& page : pages) {
        if (!page_edits::names(page, piece->title)) {
            continue;
        }
        if (target || !page.id() || !revisions.contains(page.revision)) {
            return {};
        }
        target = page;
    }
    return target;
}

page_edits::Result write(Diary& diary, const Draft& draft) {
    if (Pages::stripWriteHeaders(draft.text, true) != draft.text) {
        return { .reason = "embedded-page-write-header" };
    }
    auto page = Pages::fromPiece(page_tools::normalizeLinks(diary, draft.text));
    if (!page) {
        return { .reason = "invalid-page" };
    }
    const auto mode = page->property("mode").valueOr("").lowercase();
    if (!draft.approvedId.empty()) {
        const auto id = draft.approvedId.toLong();
        const auto target = id ? diary.pages().byId(*id) : std::nullopt;
        if (!target || target->title != draft.approvedTitle || target->revision != draft.approvedRevision) {
            return { .reason = "revision-mismatch", .mode = mode };
        }
        page->title = target->title;
        page->properties.erase(std::remove_if(page->properties.begin(), page->properties.end(), [](const auto& p) {
            return p.key.lowercase() == "id";
        }), page->properties.end());
        page->properties << Pages::Property { .key = "ID", .value = draft.approvedId };
    }
    ASet<AString> revisions;
    for (const auto& revision : draft.readRevisions) {
        revisions << revision;
    }
    try {
        return page_edits::apply(diary, std::move(*page), revisions);
    } catch (const AException& e) {
        ALogger::warn("PageDrafts") << "Page write failed: " << e.getMessage();
        return { .reason = "write-failed", .mode = mode };
    }
}

void logRetry(const Attempt& attempt, AStringView event) {
    if (attempt.result.changed) {
        maintenance_log::log({ .trigger = SESSION }, "page.written",
                             { .id = attempt.result.page->property("id"), .title = attempt.result.page->title,
                               .created = attempt.result.created, .droppedAliases = attempt.result.droppedAliases,
                               .mode = attempt.result.mode });
    }
    const auto original = Pages::fromPiece(attempt.draft.text);
    const auto failed = !attempt.result.reason.empty();
    maintenance_log::log({ .trigger = SESSION }, event,
                         { .id = original ? original->property("id") : AOptional<AString>(),
                           .outcome = failed ? "failed" : attempt.result.changed ? "written" : "unchanged",
                           .reason = failed ? AOptional<AString>(attempt.result.reason) : AOptional<AString>(),
                           .title = original ? original->title : AString(),
                           .mode = attempt.result.mode });
}

}   // namespace

AVector<AString> entryLinks(Diary& diary, AStringView text) {
    AVector<AString> result;
    const auto bytes = text.bytes();
    for (auto pos = bytes.find("[["); pos != std::string_view::npos; pos = bytes.find("[[", pos + 2)) {
        const auto end = bytes.find("]]", pos + 2);
        if (end == std::string_view::npos) {
            break;
        }
        auto target = bytes.substr(pos + 2, end - pos - 2);
        target = util::trimAscii(target.substr(0, target.find('|')));
        if (diary.entryByNoteName(target)) {
            result << AString(AStringView(target));
        }
    }
    return result;
}

Draft stage(Diary& diary, AString text, const ASet<AString>& revisions, AString reason) {
    std::scoped_lock lock(gDraftsMutex);
    static std::uint64_t serial = 0;
    const auto dir = directory(diary);
    if (!dir.isDirectoryExists()) {
        dir.makeDirs();
#if !AUI_PLATFORM_WIN
        dir.chmod(0700);
#endif
    }
    const auto now = std::chrono::system_clock::now().time_since_epoch().count();
    Draft draft { .path = dir / "{}-{}-{}.json"_format(now, AProcess::self()->getPid(), ++serial),
                  .text = std::move(text), .reason = std::move(reason) };
    draft.sourceEntries = entryLinks(diary, draft.text);
    for (const auto& revision : revisions) {
        draft.readRevisions << revision;
    }
    save(draft, false);
    return draft;
}

AVector<Draft> pending(Diary& diary) {
    std::scoped_lock lock(gDraftsMutex);
    AVector<Draft> result;
    const auto dir = directory(diary);
    if (!dir.isDirectoryExists()) {
        return result;
    }
    for (const auto& path : dir.listDir()) {
        if (!path.ends_with(".json") || !path.isRegularFileExists()) {
            continue;
        }
        try {
            result << read(path);
        } catch (const AException& e) {
            ALogger::warn("PageDrafts") << "Could not read draft " << path.filename() << ": " << e.getMessage();
        }
    }
    return result;
}

Attempt attempt(Diary& diary, Draft draft) {
    std::scoped_lock lock(gDraftsMutex);
    if (!draft.path.isRegularFileExists()) {
        return { .draft = std::move(draft) };
    }
    const auto stored = read(draft.path);
    if (stored.reason != draft.reason || stored.approvedId != draft.approvedId) {
        return { .draft = std::move(draft), .result = { .reason = "draft-changed" } };
    }
    auto result = write(diary, draft);
    if (result.reason.empty()) {
        draft.path.removeFile();
    } else {
        draft.reason = result.reason;
        if (result.reason == "revision-mismatch" && !draft.approvedId.empty()) {
            draft.approvedTitle.clear();
            draft.approvedId.clear();
            draft.approvedRevision.clear();
            draft.reason = "identity-needs-confirmation";
        }
        save(draft);
    }
    return { .draft = std::move(draft), .result = std::move(result) };
}

void retryWrites(Diary& diary) {
    for (auto& draft : pending(diary)) {
        if (draft.reason.empty() || draft.reason == "write-failed") {
            logRetry(attempt(diary, std::move(draft)), "page.write_retried");
        }
    }
}

AVector<Repair> repairs(Diary& diary, const AVector<Draft>& rejected, const ASet<AString>& revisions) {
    auto pages = diary.pages().list();
    AVector<Repair> result;
    ASet<AString> current;
    for (const auto& draft : rejected) {
        current << AString(draft.path);
        if (draft.reason != "write-failed") {
            result << Repair { .draft = draft, .target = targetFromRead(pages, draft, revisions) };
        }
    }
    for (auto& draft : pending(diary)) {
        if (current.contains(draft.path)) {
            continue;
        }
        if (auto target = targetFromRead(pages, draft, revisions)) {
            result << Repair { .draft = std::move(draft), .target = std::move(target) };
        }
    }
    return result;
}

AString feedbackPrompt(const AVector<Repair>& repairs) {
    AJson::Array reports;
    for (const auto& repair : repairs) {
        const auto original = Pages::fromPiece(repair.draft.text);
        AJson::Object report {
            { "draft", AString::number(reports.size() + 1) },
            { "reason", repair.draft.reason },
            { "submitted_title", original ? original->title : AString() },
            { "submitted_id", original ? original->property("id").valueOr("") : AString() },
            { "draft_text", repair.draft.text },
        };
        if (identityRejection(repair.draft.reason)) {
            report.emplace_back("error", "The submitted ID did not resolve to the requested page.");
        }
        if (repair.target) {
            report.emplace_back("verified_page", AJson::Object {
                { "title", repair.target->title }, { "id", AString::number(*repair.target->id()) },
            });
        }
        reports << AJson(std::move(report));
    }
    return prompts().pageFeedback + "\n\nKernel results:\n" + AJson::toString(AJson(std::move(reports)));
}

void applyDecisions(Diary& diary, const AVector<Repair>& repairs, AStringView response) {
    response = response.trim();
    if (response.starts_with("```json\n") && response.ends_with("```")) {
        response = response.substr(8, response.size() - 11);
    }
    const auto decisions = AJson::fromString(AString(response)).asArray();
    ASet<int> seen;
    for (const auto& decision : decisions) {
        const auto index = decision["draft"].asStringOpt().valueOr("").toInt();
        if (!index || *index < 1 || static_cast<std::size_t>(*index) > repairs.size() || seen.contains(*index)) {
            continue;
        }
        seen << *index;
        const auto& repair = repairs[*index - 1];
        if (!repair.target || decision["decision"].asStringOpt().valueOr("") != "retry" ||
            decision["id"].asStringOpt().valueOr("") != AString::number(*repair.target->id())) {
            const auto draft = Pages::fromPiece(repair.draft.text);
            maintenance_log::log({ .trigger = SESSION }, "page.write_deferred",
                { .id = draft ? draft->property("id") : AOptional<AString>(),
                  .reason = repair.target ? "repair-not-confirmed" : "no-verified-target",
                  .title = draft ? draft->title : AString() });
            continue;
        }
        auto draft = repair.draft;
        {
            std::scoped_lock lock(gDraftsMutex);
            if (!draft.path.isRegularFileExists() || read(draft.path).reason != draft.reason) {
                continue;
            }
            draft.approvedTitle = repair.target->title;
            draft.approvedId = AString::number(*repair.target->id());
            draft.approvedRevision = repair.target->revision;
            draft.reason.clear();
            save(draft);
        }
        logRetry(attempt(diary, std::move(draft)), "page.write_repaired");
    }
}

}   // namespace page_drafts
