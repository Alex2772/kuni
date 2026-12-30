#pragma once

#include <chrono>
#include <algorithm>

#include "entry_common.h"

namespace entry_tools {

/** Inclusive date range over the date on which a diary entry was recorded (UTC). */
struct DateRange {
    AOptional<std::int64_t> from;
    AOptional<std::int64_t> until;

    [[nodiscard]] bool active() const { return from.hasValue() || until.hasValue(); }

    [[nodiscard]] bool contains(AOptional<std::int64_t> date) const {
        return !active() || (date && (!from || *date >= *from) && (!until || *date < *until));
    }
};

inline AOptional<std::int64_t> parseDiaryDay(const AJson& value) {
    if (isUnset(value)) {
        return std::nullopt;
    }
    const auto text = value.asStringOpt().valueOrException("Date must use YYYY-MM-DD or null");
    const auto digits = [](AStringView part) {
        return std::all_of(part.begin(), part.end(), [](char c) { return c >= '0' && c <= '9'; });
    };
    if (text.size() != 10 || text[4] != '-' || text[7] != '-' || !digits(AStringView(text).substr(0, 4)) ||
        !digits(AStringView(text).substr(5, 2)) || !digits(AStringView(text).substr(8, 2))) {
        throw AException("Date must use YYYY-MM-DD or null");
    }
    const auto year = int(AString(AStringView(text).substr(0, 4)).toUInt().valueOr(0));
    const auto month = unsigned(AString(AStringView(text).substr(5, 2)).toUInt().valueOr(0));
    const auto day = unsigned(AString(AStringView(text).substr(8, 2)).toUInt().valueOr(0));
    const auto date = std::chrono::year { year } / month / day;
    if (!date.ok()) {
        throw AException("Invalid calendar date");
    }
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::sys_days(date).time_since_epoch()).count();
}

inline DateRange parseDiaryDateRange(const AJson& args) {
    DateRange result { .from = parseDiaryDay(args["from_date"]), .until = parseDiaryDay(args["to_date"]) };
    if (result.from && result.until && *result.from > *result.until) {
        throw AException("from_date must be on or before to_date");
    }
    if (result.until) {
        *result.until += 86'400;
    }
    return result;
}

}   // namespace entry_tools
