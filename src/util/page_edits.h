#pragma once

#include "IOpenAIChat.h"
#include "Pages.h"

#include <AUI/Common/ASet.h>

class Diary;

namespace page_edits {

struct Result {
    AOptional<Pages::Page> page;
    AString reason;
    AString mode;
    AOptional<AStringVector> droppedAliases;
    bool changed = false;
    bool created = false;
};

/** Revisions from complete page reads in this conversation. */
[[nodiscard]] ASet<AString> readRevisions(const IOpenAIChat::Session& context);

/** Exact title, file name, alias, or title without its own numeric ID suffix. */
[[nodiscard]] bool names(const Pages::Page& page, AStringView title);

/** Applies a model's draft under the diary's page write policy. */
[[nodiscard]] Result apply(Diary& diary, Pages::Page draft, const ASet<AString>& revisionsRead);

}   // namespace page_edits
