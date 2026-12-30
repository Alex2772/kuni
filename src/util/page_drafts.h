#pragma once

#include "util/page_edits.h"

#include <AUI/IO/APath.h>

namespace page_drafts {

struct Draft {
    APath path;
    AString text;
    AString reason;
    AVector<AString> readRevisions;
    AString approvedTitle;
    AString approvedId;
    AString approvedRevision;
    AVector<AString> sourceEntries;
};

struct Repair {
    Draft draft;
    AOptional<Pages::Page> target;
};

struct Attempt {
    Draft draft;
    page_edits::Result result;
};

[[nodiscard]] AVector<AString> entryLinks(Diary& diary, AStringView text);
[[nodiscard]] Draft stage(Diary& diary, AString text, const ASet<AString>& revisions, AString reason = {});
[[nodiscard]] AVector<Draft> pending(Diary& diary);
[[nodiscard]] Attempt attempt(Diary& diary, Draft draft);
void retryWrites(Diary& diary);
[[nodiscard]] AVector<Repair> repairs(Diary& diary, const AVector<Draft>& rejected, const ASet<AString>& revisions);
[[nodiscard]] AString feedbackPrompt(const AVector<Repair>& repairs);
void applyDecisions(Diary& diary, const AVector<Repair>& repairs, AStringView response);

}   // namespace page_drafts
