#pragma once
#include "AUI/Common/AString.h"
#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>

// Owned by App and accessed only on its event loop. A revision invalidates older asynchronous edit handlers.
class MessageEditTracker {
public:
    using Key = std::pair<int64_t, int64_t>;
    explicit MessageEditTracker(size_t capacity = 2048) : mCapacity(std::max(size_t(1), capacity)) {}

    void remember(Key key, AString text) {
        auto& entry = touch(key);
        if (!entry.pending)
            entry.text = std::move(text);
    }

    uint64_t schedule(Key key) {
        auto& entry = touch(key);
        entry.pending = true;
        return entry.revision = ++mRevision;
    }

    bool isCurrent(Key key, uint64_t revision) const {
        const auto it = mEntries.find(key);
        return it != mEntries.end() && it->second.revision == revision;
    }

    struct Change {
        bool changed = false;
        std::optional<AString> previous;
    };

    Change accept(Key key, uint64_t revision, AString text) {
        if (!isCurrent(key, revision))
            return {};
        auto& entry = mEntries.at(key);
        entry.pending = false;
        if (entry.text && *entry.text == text)
            return {};
        Change result { true, std::move(entry.text) };
        entry.text = std::move(text);
        return result;
    }

    void cancel(Key key, uint64_t revision) {
        if (isCurrent(key, revision))
            mEntries.at(key).pending = false;
    }

    size_t size() const { return mEntries.size(); }

private:
    struct Entry {
        std::optional<AString> text;
        uint64_t revision = 0;
        uint64_t touched = 0;
        bool pending = false;
    };
    size_t mCapacity;
    uint64_t mClock = 0;
    uint64_t mRevision = 0;
    std::map<Key, Entry> mEntries;

    Entry& touch(Key key) {
        if (!mEntries.contains(key) && mEntries.size() == mCapacity) {
            auto oldest = std::min_element(mEntries.begin(), mEntries.end(), [](const auto& a, const auto& b) {
                return a.second.touched < b.second.touched;
            });
            mEntries.erase(oldest);
        }
        auto& entry = mEntries[key];
        entry.touched = ++mClock;
        return entry;
    }
};
