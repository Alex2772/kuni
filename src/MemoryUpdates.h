#pragma once

#include "Digests.h"
#include "util/memory_update.h"

class Diary;

namespace memory_updates {

/** A page author's interpretation of two or more dated originals, distinct from a verified subject update. */
struct Clarification {
    AStringVector oldIds;
    AString newId;
    AString newNote;
    AString text;

    bool operator==(const Clarification&) const = default;
};

struct Clarifications {
    AVector<Clarification> items;
    AString error;
};

/** Obsidian callout: "> [!update] [[old]]" then "> Short clarification. [[new]]". */
[[nodiscard]] Clarifications parseClarifications(const Diary& diary, AStringView body);
[[nodiscard]] AMap<AString, AString> buildPageClarifications(Diary& diary);

struct Record {
    memory_update::Update update;
    AString id;
    AString noteName;
    AString subject;
};

struct Index {
    AMap<AString, AVector<Record>> direct;
    AMap<AString, AVector<Record>> digests;
    AMap<std::int64_t, AVector<Record>> pages;
    ASet<AString> pendingNoteNames;
    AMap<AString, AVector<Record>> entryAnchors;
};

struct Target {
    AString id;
    AStringVector sourceEntries;
};

/** Resolves a target using the subject's numeric key and the digest's source entries. */
[[nodiscard]] AOptional<Target> resolveTarget(Diary& diary, const memory_update::Update& update);
[[nodiscard]] Index buildIndex(const Diary& diary);
[[nodiscard]] bool pending(const Digests::Digest& digest, const AVector<Record>& updates);
[[nodiscard]] AString render(const AVector<Record>& updates);
void merge(AVector<Record>& result, const AVector<Record>& updates);

}   // namespace memory_updates
