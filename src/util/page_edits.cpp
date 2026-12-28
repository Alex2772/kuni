#include "page_edits.h"

#include "Diary.h"
#include "PageLifecycle.h"
#include "config.h"
#include "tools/page_common.h"

#include <AUI/Logging/ALogger.h>

#include <algorithm>

namespace page_edits {

ASet<AString> readRevisions(const IOpenAIChat::Session& context) {
    ASet<AString> readCalls;
    ASet<AString> revisions;
    for (const auto& message : context) {
        if (message.role == IOpenAIChat::Message::Role::ASSISTANT) {
            for (const auto& call : message.tool_calls) {
                if (!call.id.empty() &&
                    (call.function.name == "diary_read" || call.function.name == "diary_find_pages")) {
                    readCalls << AString(call.id);
                }
            }
        } else if (message.role == IOpenAIChat::Message::Role::TOOL && readCalls.contains(message.tool_call_id)) {
            const auto body = AStringView(message.content);
            if (!body.starts_with("<page ") || !body.contains("\n</page>")) {
                continue;
            }
            const auto header = body.substr(0, body.find('>'));
            constexpr AStringView KEY = " revision=\"";
            if (const auto pos = header.rfind(KEY); pos != AStringView::NPOS) {
                const auto value = header.substr(pos + KEY.size());
                const auto revision = value.substr(0, value.find('"'));
                if (revision.size() == 16 &&
                    std::all_of(revision.begin(), revision.end(), [](char c) {
                        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                    })) {
                    revisions << AString(revision);
                }
            }
        }
    }
    return revisions;
}

bool names(const Pages::Page& page, AStringView title) {
    const auto folded = Diary::foldedNoteName(title);
    const auto matches = [&](AStringView name) { return Diary::foldedNoteName(name) == folded; };
    if (matches(page.title) || matches(page.fileName) || std::any_of(page.aliases.begin(), page.aliases.end(), matches)) {
        return true;
    }
    const auto id = page.id();
    if (!id) {
        return false;
    }
    const auto suffix = " ({})"_format(*id);
    return page.title.ends_with(suffix) && matches(AStringView(page.title).substr(0, page.title.size() - suffix.size()));
}

Result apply(Diary& diary, Pages::Page draft, const ASet<AString>& revisionsRead) {
    const auto mode = draft.property("mode").valueOr("").lowercase();
    const auto baseRevision = draft.property("revision");
    const auto reject = [&](AString reason) -> Result { return { .reason = std::move(reason), .mode = mode }; };
    draft.properties.erase(std::remove_if(draft.properties.begin(), draft.properties.end(), [](const auto& property) {
        const auto key = property.key.lowercase();
        return key == "mode" || key == "revision";
    }), draft.properties.end());
    if (draft.note.trim().empty()) {
        return reject("empty-body");
    }
    if (Pages::stripWriteHeaders(draft.note) != draft.note) {
        return reject("embedded-page-write-header");
    }

    const auto all = diary.pages().list();
    const auto fileName = Diary::sanitizeFileName(draft.title);
    if (fileName.empty()) {
        return reject("invalid-filename");
    }
    const auto titleKey = Diary::foldedNoteName(draft.title);
    const auto fileKey = Diary::foldedNoteName(fileName);
    const auto requestedId = draft.id();
    const Pages::Page* existing = nullptr;
    for (const auto& page : all) {
        const bool sameName = Diary::foldedNoteName(page.title) == titleKey ||
                              Diary::foldedNoteName(page.fileName) == fileKey;
        const bool sameId = requestedId && page.id() == *requestedId;
        if (!sameName && !sameId) {
            continue;
        }
        if (existing || !sameName) {
            return reject("ambiguous-target");
        }
        existing = &page;
    }

    if (!existing) {
        for (const auto& page : all) {
            if (names(page, draft.title)) {
                return reject(page.id() != requestedId ? "page-id-mismatch" : "identity-needs-confirmation");
            }
        }
        if ((!mode.empty() && mode != "create") || baseRevision) {
            return reject("page-does-not-exist");
        }
        auto dropped = page_tools::dropCollidingAliases(draft, all);
        draft.note = page_tools::linkifyPageOwnNote(draft.note, all, draft, config().linkifyPageAliases);
        if (Pages::bodySize(draft.note) > Pages::MAX_BODY_CODEPOINTS) {
            return reject("page-body-too-large");
        }
        diary.pages().create(draft);
        return { .page = std::move(draft), .mode = "create",
                 .droppedAliases = dropped.empty() ? AOptional<AStringVector>() : std::move(dropped),
                 .changed = true, .created = true };
    }

    const bool append = mode == "append";
    if (!append && mode != "full-overwrite") {
        return reject("existing-page-requires-append-or-full-overwrite");
    }
    if (requestedId != existing->id() || (draft.property("id") && !requestedId)) {
        return reject("page-id-mismatch");
    }
    if (!draft.aliases.empty() ||
        std::any_of(draft.properties.begin(), draft.properties.end(), [](const auto& property) {
            return property.key.lowercase() != "id";
        })) {
        return reject("body-edit-cannot-change-properties");
    }

    auto state = append ? page_lifecycle::State() : page_lifecycle::readState(diary.directory());
    const auto ownership = state.pages.find(page_lifecycle::foldSpelling(existing->title));
    if (!append) {
        if (ownership == state.pages.end() ||
            ownership->second.ownedBodyFp != page_lifecycle::bodyFingerprint(existing->note)) {
            return reject("full-overwrite-requires-owner");
        }
        if (!baseRevision || *baseRevision != existing->revision) {
            return reject("revision-mismatch");
        }
        if (!revisionsRead.contains(*baseRevision)) {
            return reject("revision-was-not-read");
        }
    }
    auto body = page_tools::linkifyPageOwnNote(draft.note, all, *existing, config().linkifyPageAliases);
    body = AString(body.trim());
    const auto wrote = diary.pages().writeBody(*existing, body, append);
    if (wrote == Pages::WriteBodyResult::STALE) {
        return reject("revision-mismatch");
    }
    if (wrote == Pages::WriteBodyResult::TOO_LARGE) {
        return reject("page-body-too-large");
    }
    const bool changed = wrote == Pages::WriteBodyResult::WRITTEN;
    if (!changed) {
        return { .mode = mode };
    }
    auto saved = *existing;
    saved.note = append ? existing->note + "\n\n" + body : std::move(body);
    if (!append) {
        ownership->second.ownedBodyFp = page_lifecycle::bodyFingerprint(saved.note);
        try {
            page_lifecycle::saveState(diary.directory(), state);
        } catch (const AException& e) {
            // The body is already on disk. A stale ownership record protects it from another overwrite.
            ALogger::warn("PageEdits") << "Could not record page ownership: " << e.getMessage();
        }
    }
    return { .page = std::move(saved), .mode = mode, .changed = true };
}

}   // namespace page_edits
