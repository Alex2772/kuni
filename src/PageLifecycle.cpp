//
// PageLifecycle: the nightly entity pass that builds pages and tells the character which pages to rewrite and
// which names deserve one. See PageLifecycle.h.
//

#include "PageLifecycle.h"

#include "config.h"
#include "prompts.h"
#include "tools/page_common.h"
#include "util/diary_save_entries.h"
#include "util/fold_case.h"
#include "util/json_utils.h"
#include "util/stop_words.h"

#include <AUI/IO/AFileInputStream.h>
#include <AUI/Logging/ALogger.h>
#include <AUI/Util/kAUI.h>

#include <range/v3/view/take.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>

static constexpr auto LOG_TAG = "PageLifecycle";

using namespace std::chrono_literals;

AJSON_FIELDS(page_lifecycle::ListCandidate,
             AJSON_FIELDS_ENTRY(name)
             AJSON_FIELDS_ENTRY(entries))

AJSON_FIELDS(page_lifecycle::PendingList::Grown,
             AJSON_FIELDS_ENTRY(title)
             AJSON_FIELDS_ENTRY(newEntries))

AJSON_FIELDS(page_lifecycle::PendingList,
             AJSON_FIELDS_ENTRY(enqueuedAt)
             AJSON_FIELDS_ENTRY(grown)
             AJSON_FIELDS_ENTRY(candidates))

AJSON_FIELDS(page_lifecycle::State::Name,
             AJSON_FIELDS_ENTRY(spellings)
             AJSON_FIELDS_ENTRY(spellingCounts)
             AJSON_FIELDS_ENTRY(entries)
             AJSON_FIELDS_ENTRY(lastListed)
             AJSON_FIELDS_ENTRY(draftFailures))

AJSON_FIELDS(page_lifecycle::State::Page,
             AJSON_FIELDS_ENTRY(title)
             AJSON_FIELDS_ENTRY(mtime)
             AJSON_FIELDS_ENTRY(newEntries)
             AJSON_FIELDS_ENTRY(lastListed))

AJSON_FIELDS(page_lifecycle::State,
             AJSON_FIELDS_ENTRY(scanned)
             AJSON_FIELDS_ENTRY(entryFailures)
             AJSON_FIELDS_ENTRY(names)
             AJSON_FIELDS_ENTRY(pages)
             AJSON_FIELDS_ENTRY(pending))

namespace page_lifecycle {

namespace {

APath statePath(const APath& diaryDir) { return diaryDir / ".kuni" / "pages_state.json"; }

/**
 * @brief Codepoints of a UTF-8 string (a continuation byte never starts a codepoint) — the unit the prompt budgets
 *       are measured in.
 */
std::size_t codepointLength(std::string_view s) {
    std::size_t count = 0;
    for (const auto c : s) {
        count += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    }
    return count;
}

/**
 * @brief The first `maxCodepoints` codepoints of a UTF-8 string.
 */
AString truncateCodepoints(AStringView s, std::size_t maxCodepoints) {
    std::size_t count = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) {
            continue;
        }
        if (count++ == maxCodepoints) {
            return AString(s.substr(0, i));
        }
    }
    return AString(s);
}

/**
/**
 * @brief Non-overlapping whole-word occurrences of an already-folded `name` in an already-folded `body`.
 * @details
 * The same discipline the title linkify follows: a match stands between neighbours that are not word codepoints
 * (letters, digits, `_`, `@` — the Cyrillic block included), exact folded spelling only.
 */
std::size_t countWholeWords(std::string_view foldedBody, std::string_view foldedName) {
    if (foldedName.empty()) {
        return 0;
    }
    std::size_t count = 0;
    for (auto pos = foldedBody.find(foldedName); pos != std::string_view::npos;
         pos = foldedBody.find(foldedName, pos + foldedName.size())) {
        const auto end = pos + foldedName.size();
        const bool leftOk = pos == 0 || !page_tools::isWordCodepoint(page_tools::codepointBefore(foldedBody, pos));
        const bool rightOk = end >= foldedBody.size() || !page_tools::isWordCodepoint(
                                                                   page_tools::decodeCodepoint(foldedBody, end));
        if (leftOk && rightOk) {
            ++count;
        }
    }
    return count;
}

/**
 * @brief An original spelling with its occurrences, kept by the folded form it folds onto.
 */
struct SpellingCount {
    AString original;
    int count = 0;
};

/**
 * @brief One extracted entity of one entry, after folding: the name it is counted by and the spellings it brought.
 */
struct FoldedItem {
    AString folded;
    SpellingCount name;
    AVector<SpellingCount> also;
};

/**
 * @brief One request to the diary endpoint, the way the pyramid builder talks: temperature 0, reasoning off.
 * @details
 * A request that threw is `failed` and counts toward the consecutive-failure guard; an empty or unparsable answer
 * is not a request failure — the endpoint worked and the model answered garbage, which the per-entry give-up
 * handles.
 */
struct ChatOutcome {
    AString content;
    bool failed = false;
};

AFuture<ChatOutcome> chatOnce(const PassOptions& options, AString systemPrompt, AString userPrompt, int maxTokens) {
    ChatOutcome outcome;
    try {
        IOpenAIChat::Params params {
          .systemPrompt = std::move(systemPrompt),
          .maxOutputTokens = maxTokens,
          .config = config().llmDiary,
          .reasoningEffort = "off",
          .temperature = 0.f,
        };
        IOpenAIChat::Session messages;
        messages << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER,
                                           .content = std::move(userPrompt) };
        auto response = co_await options.openAI->chat(std::move(params), std::move(messages));
        outcome.content = response.choices.at(0).message.content;
    } catch (const AException& e) {
        ALogger::warn(LOG_TAG) << "chat request failed: " << e.getMessage();
        outcome.failed = true;
    }
    co_return outcome;
}

/**
 * @brief Strips the markdown fences the model may wrap its JSON in.
 */
AStringView stripJsonFences(AStringView raw) {
    auto text = AStringView(util::trimAscii(raw));
    if (text.startsWith("```")) {
        text = text.substr(3);
        for (const auto* language : { "json", "md" }) {
            if (text.startsWith(language)) {
                text = text.substr(std::strlen(language));
                break;
            }
        }
        while (!text.empty() && util::isSpaceAscii(text.front())) {
            text = text.substr(1);
        }
    }
    if (text.endsWith("```")) {
        text = text.substr(0, text.size() - 3);
        while (!text.empty() && util::isSpaceAscii(text.back())) {
            text = text.substr(0, text.size() - 1);
        }
    }
    return text;
}

/**
 * @brief Cuts out the `[...]` array of a model answer.
 */
AOptional<AString> jsonArraySpan(AStringView raw) {
    const auto bytes = stripJsonFences(raw).bytes();
    const auto begin = bytes.find('[');
    if (begin == std::string_view::npos) {
        return std::nullopt;
    }
    const auto end = bytes.rfind(']');
    if (end == std::string_view::npos || end <= begin) {
        return std::nullopt;
    }
    return AString(bytes.substr(begin, end - begin + 1));
}

/**
 * @brief Cuts out the `{...}` object of a model answer.
 */
AOptional<AString> jsonObjectSpan(AStringView raw) {
    const auto bytes = stripJsonFences(raw).bytes();
    const auto begin = bytes.find('{');
    if (begin == std::string_view::npos) {
        return std::nullopt;
    }
    const auto end = bytes.rfind('}');
    if (end == std::string_view::npos || end <= begin) {
        return std::nullopt;
    }
    return AString(bytes.substr(begin, end - begin + 1));
}

/**
 * @brief Parses the extraction answer: a JSON list of {"name", "also"} objects. A half-garbage answer is retried
 *       whole, not trusted in parts — one broken item invalidates the whole answer, as the experiment did.
 */
AOptional<AVector<EntityItem>> parseEntities(AStringView raw) {
    auto span = jsonArraySpan(raw);
    if (!span) {
        return std::nullopt;
    }
    AJson json;
    try {
        json = AJson::fromString(*span);
    } catch (const AException&) {
        return std::nullopt;
    }
    auto array = json.asArrayOpt();
    if (!array) {
        return std::nullopt;
    }
    AVector<EntityItem> items;
    for (const auto& element : *array) {
        auto object = element.asObjectOpt();
        if (!object) {
            return std::nullopt;
        }
        auto name = [&]() -> AOptional<AString> {
            if (auto field = object->contains("name"); field && field->second.isString()) {
                auto trimmed = field->second.asString().trim();
                if (!trimmed.empty()) {
                    return trimmed;
                }
            }
            return std::nullopt;
        }();
        if (!name) {
            return std::nullopt;
        }
        // a function word is not a name: «мне» as the answer's name means the model found no entity at all.
        // Alex2772 (11 Dec 2026): the smoke made «мной» and «мне» aliases of the character's own page this way.
        if (util::isOnlyFunctionWords(*name)) {
            continue;
        }
        EntityItem item { .name = std::move(*name) };
        if (auto field = object->contains("also"); field && !field->second.isNull()) {
            auto also = field->second.asArrayOpt();
            if (!also) {
                return std::nullopt;
            }
            for (const auto& spelling : *also) {
                if (!spelling.isString()) {
                    return std::nullopt;
                }
                auto trimmed = spelling.asString().trim();
                if (!trimmed.empty() && !util::isOnlyFunctionWords(trimmed)) {
                    item.also << std::move(trimmed);
                }
            }
        }
        items << std::move(item);
    }
    return items;
}

struct EntryRow {
    const Diary::EntryEx* entry;
    AString noteName;
    std::int64_t date = 0;   ///< unix seconds; 0 when the note carries no date (it never counts as new for a page).
};

/**
 * @brief The entries in note-name order, oldest first — the same order the pyramid builder feeds its sources in.
 */
AVector<EntryRow> orderedEntries(Diary& diary) {
    AVector<EntryRow> rows;
    for (const auto& entry : diary.list()) {
        rows << EntryRow { .entry = &entry, .noteName = entry.fileStemOrId(),
                           .date = entryDateUnix(entry).valueOr(0) };
    }
    std::sort(rows.begin(), rows.end(), [](const EntryRow& a, const EntryRow& b) { return a.noteName < b.noteName; });
    return rows;
}

/**
 * @brief Folds of every name an existing page answers to: its title, its aliases and its file name. The first
 *       page in the listing wins a fold, the way {@link page_tools::findPage} resolves.
 */
AMap<AString, AString> pageFoldsOf(const AVector<Pages::Page>& pages) {
    AMap<AString, AString> result;
    for (const auto& page : pages) {
        const auto titleFold = foldSpelling(page.title);
        result.emplace(titleFold, titleFold);
        for (const auto& alias : page.aliases) {
            result.emplace(foldSpelling(alias), titleFold);
        }
        if (!page.fileName.empty()) {
            result.emplace(foldSpelling(page.fileName), titleFold);
        }
    }
    return result;
}

/**
 * @brief Every `[[target]]` of a note, as written (without the display part and anchors).
 */
AStringVector linkTargets(AStringView note) {
    AStringVector result;
    const auto bytes = AStringView(note).bytes();
    for (auto pos = bytes.find("[["); pos != std::string_view::npos;) {
        const auto end = bytes.find("]]", pos + 2);
        if (end == std::string_view::npos) {
            break;
        }
        auto target = bytes.substr(pos + 2, end - pos - 2);
        if (const auto bar = target.find('|'); bar != std::string_view::npos) {
            target = target.substr(0, bar);
        }
        if (const auto anchor = target.find('#'); anchor != std::string_view::npos) {
            target = target.substr(0, anchor);
        }
        const auto trimmed = util::trimAscii(target);
        if (!trimmed.empty()) {
            result << AString(trimmed);
        }
        pos = bytes.find("[[", end + 2);
    }
    return result;
}

/**
 * @brief True when the note carries a line that would parse as a dump-piece header (`Page:`, `ID:`, `Aliases:`,
 *       `Users:`): the draft must not smuggle structure into its note.
 */
bool hasHeaderLines(AStringView note) {
    for (const auto& line : AStringView(note).split('\n')) {
        const auto colon = line.find(':');
        if (colon == AStringView::npos) {
            continue;
        }
        const auto key = AString(line.substr(0, colon).trim()).lowercase();
        if (key == "page" || key == "id" || key == "aliases" || key == "users") {
            return true;
        }
    }
    return false;
}

/**
 * @brief The page file's modification time, unix seconds; 0 when the file is gone. The file is the one
 *       {@link Pages} writes for that title.
 */
std::int64_t pageMtime(const APath& diaryDir, const Pages::Page& page) {
    const auto file = diaryDir / "pages" / "{}.md"_format(Diary::sanitizeFileName(page.title));
    return file.isRegularFileExists() ? static_cast<std::int64_t>(file.fileModifyTime()) : 0;
}

/**
 * @brief The display spelling of a group: the one seen most often, earliest inserted on a tie.
 */
AString displaySpelling(const State::Name& name) {
    if (name.spellings.empty()) {
        return {};
    }
    std::size_t best = 0;
    for (std::size_t i = 1; i < name.spellings.size() && i < name.spellingCounts.size(); ++i) {
        if (name.spellingCounts[i] > name.spellingCounts[best]) {
            best = i;
        }
    }
    return name.spellings[best];
}

/**
 * @brief Adds one occurrence of a spelling to the group, folding-deduped, counting the occurrences.
 */
void addSpelling(State::Name& name, AStringView spelling) {
    const auto folded = foldSpelling(spelling);
    if (folded.empty()) {
        return;
    }
    for (std::size_t i = 0; i < name.spellings.size() && i < name.spellingCounts.size(); ++i) {
        if (foldSpelling(name.spellings[i]) == folded) {
            name.spellingCounts[i] += 1;
            return;
        }
    }
    name.spellings << AString(spelling.trim());
    name.spellingCounts << 1;
}

void mergeItem(State::Name& name, const FoldedItem& item) {
    addSpelling(name, item.name.original);
    for (const auto& spelling : item.also) {
        addSpelling(name, spelling.original);
    }
}

/**
 * @brief The entries a group names, sorted (note names sort chronologically: the timestamp prefix leads).
 */
AStringVector sortedEntries(const State::Name& group) {
    AStringVector entries(group.entries.begin(), group.entries.end());
    std::sort(entries.begin(), entries.end());
    return entries;
}

/**
 * @brief The user message of the page draft: the decided title, the spellings, the entries' titles and openings.
 */
AString buildDraftPrompt(const AString& title, const State::Name& group, const AVector<EntryRow>& rows) {
    AString userPrompt = "Страница: {}\nНаписания имени: {}\n\nМои записи, в которых упоминается {} (от старых "
                         "к новым, отделяются линией):\n\n"_format(title, group.spellings.join(", "), title);
    std::size_t budget = DRAFT_BUDGET_CODEPOINTS;
    for (const auto& entryName : sortedEntries(group)) {
        const auto rowIt =
          std::find_if(rows.begin(), rows.end(), [&](const EntryRow& row) { return row.noteName == entryName; });
        if (rowIt == rows.end()) {
            continue;
        }
        const auto opening = truncateCodepoints(util::trimAscii(AStringView(rowIt->entry->freeformBody)),
                                                std::min(DRAFT_OPENING_CODEPOINTS, budget));
        if (opening.empty()) {
            continue;
        }
        budget -= codepointLength(opening);
        userPrompt += "### {}\n{}\n\n"_format(entryName, opening);
        if (budget == 0) {
            break;
        }
    }
    return userPrompt;
}

/**
 * @brief Validates the draft answer: a `Page:` piece whose title folds onto no existing page, whose note is within
 *       the length bounds and carries no header lines. Returns the note.
 */
AOptional<AString> validateDraft(const AString& title, const AString& answer, const AMap<AString, AString>& folds) {
    auto piece = Pages::fromPiece(answer);
    if (!piece) {
        ALogger::warn(LOG_TAG) << "page \"{}\": the draft answer does not start with a Page: line"_format(title);
        return std::nullopt;
    }
    if (folds.contains(foldSpelling(piece->title))) {
        ALogger::warn(LOG_TAG)
          << "page \"{}\": the draft's title \"{}\" folds onto an existing page; rejected"_format(title, piece->title);
        return std::nullopt;
    }
    auto note = AString(util::trimAscii(AStringView(piece->note)));
    const auto length = codepointLength(note);
    if (length < NOTE_MIN_CODEPOINTS || length > NOTE_MAX_CODEPOINTS) {
        ALogger::warn(LOG_TAG)
          << "page \"{}\": the draft note is {} codepoints, out of {}..{}; rejected"_format(
            title, length, NOTE_MIN_CODEPOINTS, NOTE_MAX_CODEPOINTS);
        return std::nullopt;
    }
    if (hasHeaderLines(note)) {
        ALogger::warn(LOG_TAG) << "page \"{}\": the draft note carries header lines; rejected"_format(title);
        return std::nullopt;
    }
    return note;
}

/**
 * @brief The unix date of an entry note name's `YYYY-MM-DD HH-MM-SS` prefix; nullopt when the name carries none.
 */
AOptional<std::int64_t> dateFromNoteName(AStringView noteName) {
    constexpr std::size_t TIMESTAMP_LENGTH = 19;
    if (noteName.length() < TIMESTAMP_LENGTH) {
        return std::nullopt;
    }
    const auto digitsAt = [&](std::size_t offset, std::size_t count) -> int {
        for (std::size_t i = offset; i < offset + count; ++i) {
            if (noteName[i] < '0' || noteName[i] > '9') {
                return -1;
            }
        }
        return static_cast<int>(AString(noteName.substr(offset, count)).toUInt().valueOr(0));
    };
    const auto year = digitsAt(0, 4);
    const auto month = digitsAt(5, 2);
    const auto day = digitsAt(8, 2);
    const auto hour = digitsAt(11, 2);
    const auto minute = digitsAt(14, 2);
    const auto second = digitsAt(17, 2);
    if (noteName[4] != '-' || noteName[7] != '-' || noteName[10] != ' ' || noteName[13] != '-' ||
        noteName[16] != '-' || month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 || hour > 23 ||
        minute < 0 || minute > 59 || second < 0 || second > 59) {
        return std::nullopt;
    }
    const std::chrono::year_month_day date { std::chrono::year { year } / month / day };
    if (!date.ok()) {
        return std::nullopt;
    }
    const auto moment =
      std::chrono::sys_days(date) + std::chrono::hours { hour } + std::chrono::minutes { minute } +
      std::chrono::seconds { second };
    return std::chrono::duration_cast<std::chrono::seconds>(moment.time_since_epoch()).count();
}

/**
 * @brief Drops the names that now resolve to a page (its title, an alias or the file name): the group dissolves.
 */
void dissolveResolvedNames(State& state, const AMap<AString, AString>& folds, AStringView pageTitle) {
    for (auto it = state.names.begin(); it != state.names.end();) {
        if (folds.contains(it->first)) {
            ALogger::info(LOG_TAG) << "name \"{}\" resolves to page \"{}\"; the group dissolves"_format(
              displaySpelling(it->second), pageTitle);
            it = state.names.erase(it);
        } else {
            ++it;
        }
    }
}

}   // namespace

AString foldSpelling(AStringView spelling) { return Diary::foldedNoteName(page_tools::foldName(spelling)); }

State readState(const APath& diaryDir) {
    const auto path = statePath(diaryDir);
    if (!path.isRegularFileExists()) {
        return {};
    }
    try {
        return aui::from_json<State>(AJson::fromStream(AFileInputStream(path)));
    } catch (const AException& e) {
        // the state is a rebuildable cache: an unreadable file costs a re-scan, not a memory corruption
        ALogger::warn(LOG_TAG) << "unreadable pages state (" << path << "): " << e.getMessage() << "; starting fresh";
        return {};
    }
}

void saveState(const APath& diaryDir, const State& state) {
    const auto path = statePath(diaryDir);
    path.parent().makeDirs();
    const auto temp = AString(path) + ".tmp";
    AFileOutputStream(temp) << AJson::toString(aui::to_json(state));
    APath::move(temp, path);
}

AOptional<std::int64_t> entryDateUnix(const Diary::EntryEx& entry) {
    if (auto date = dateFromNoteName(entry.fileStemOrId())) {
        return date;
    }
    // legacy: the id is unix seconds
    if (!entry.id.empty() && entry.id.length() <= 11) {
        if (const auto seconds = entry.id.toLong(); seconds && *seconds > 0) {
            return *seconds;
        }
    }
    return std::nullopt;
}

AOptional<AString> aboutRejectReason(AStringView note,
                                     const AStringVector& subjectNames,
                                     const AVector<Pages::Page>& otherPages) {
    const auto foldedBody = util::foldCase(note).bytes();
    const auto countable = [](AStringView name) {
        return page_tools::lengthInCodepoints(name) >= ABOUT_NAME_MIN_CODEPOINTS;
    };
    std::size_t subjectCount = 0;
    ASet<AString> subjectFolds;
    for (const auto& name : subjectNames) {
        const auto folded = util::foldCase(AString(name).trim());
        if (folded.empty() || !countable(folded) || !subjectFolds.insert(folded).second) {
            continue;
        }
        subjectCount += countWholeWords(foldedBody, folded.bytes());
    }
    for (const auto& page : otherPages) {
        AStringVector names;
        names << page.title;
        names << page.aliases;
        for (const auto& name : names) {
            const auto folded = util::foldCase(AString(name).trim());
            if (folded.empty() || !countable(folded) || subjectFolds.contains(folded)) {
                continue;   // noise, too short to mean anybody, or the subject's own spelling
            }
            const auto occurrences = countWholeWords(foldedBody, folded.bytes());
            if (occurrences > ABOUT_OTHER_NAME_MAX) {
                return "имя «{}» чужой страницы встречается в записке {} раз"_format(name, occurrences);
            }
            if (occurrences > subjectCount) {
                return "чужое имя «{}» ({}) перевешивает имя субъекта ({})"_format(name, occurrences, subjectCount);
            }
        }
    }
    return std::nullopt;
}

namespace {

/**
 * @brief The model check's answer, parsed defensively: a boolean verdict, a name the judge answered instead of
 *       the boolean, or nothing readable at all.
 * @details
 * // Alex2772 (13 Dec 2026): the check used to demand whom the page is about, and the judge answering with a
 * role or a real name («Собеседник», «Подруга», a first name) rejected 35 of 41 good drafts on a real-diary dry
 * run - a first-person draft often never names its subject, and the judge describing the person by their role
 * is a page about the subject. The question now is whether, not whom.
 */
struct AboutAnswer {
    enum class Kind { Boolean, Name, Unparsable };
    Kind kind = Kind::Unparsable;
    bool boolean = false;   ///< Kind::Boolean: the verdict.
    AString name;           ///< Kind::Name: what the judge answered instead of the boolean.
};

AboutAnswer parseAboutAnswer(AStringView raw) {
    auto span = jsonObjectSpan(raw);
    if (!span) {
        return {};
    }
    AJson json;
    try {
        json = AJson::fromString(*span);
    } catch (const AException&) {
        return {};
    }
    auto object = json.asObjectOpt();
    if (!object) {
        return {};
    }
    auto field = object->contains("about");
    if (!field) {
        return {};
    }
    AboutAnswer parsed;
    if (field->second.isString()) {
        auto trimmed = field->second.asString().trim();
        if (!trimmed.empty()) {
            parsed.kind = AboutAnswer::Kind::Name;
            parsed.name = std::move(trimmed);
        }
        return parsed;
    }
    if (field->second.isBool()) {
        parsed.kind = AboutAnswer::Kind::Boolean;
        parsed.boolean = field->second.asBool();
        return parsed;
    }
    return parsed;   // neither a boolean nor a name: unparsable
}

/**
 * @brief True when a parsed verdict names the subject: its folded spelling equals the title's or an alias's.
 */
bool namesSubject(AStringView verdict, const AString& title, const AStringVector& subjectNames) {
    const auto folded = foldSpelling(verdict);
    if (folded == foldSpelling(title)) {
        return true;
    }
    for (const auto& name : subjectNames) {
        if (folded == foldSpelling(name)) {
            return true;
        }
    }
    return false;
}

/**
 * @brief True when a verdict names a page other than the subject: its folded spelling equals another page's
 *       title or one of that page's aliases.
 */
bool namesAnotherPage(AStringView verdict, const AVector<Pages::Page>& otherPages) {
    const auto folded = foldSpelling(verdict);
    for (const auto& page : otherPages) {
        if (foldSpelling(page.title) == folded) {
            return true;
        }
        for (const auto& alias : page.aliases) {
            if (foldSpelling(alias) == folded) {
                return true;
            }
        }
    }
    return false;
}

}   // namespace

AboutVerdict aboutCheckVerdict(AStringView answer,
                                      const AString& title,
                                      const AStringVector& subjectNames,
                                      const AVector<Pages::Page>& otherPages) {
    const auto parsed = parseAboutAnswer(answer);
    switch (parsed.kind) {
    case AboutAnswer::Kind::Boolean:
        return { .accepted = parsed.boolean };
    case AboutAnswer::Kind::Name:
        // the judge answered with a name or a role instead of the boolean: naming the subject (by any of its
        // names) accepts, naming a different existing page rejects, anything else - «Подруга», a real name
        // without a page, a nickname - is the judge describing whom the page is about, and it accepts
        if (namesSubject(parsed.name, title, subjectNames)) {
            return { .accepted = true, .name = parsed.name };
        }
        if (namesAnotherPage(parsed.name, otherPages)) {
            return { .accepted = false, .name = parsed.name };
        }
        return { .accepted = true, .name = parsed.name };
    case AboutAnswer::Kind::Unparsable:
        return { .accepted = false, .unparsable = true };
    }
    return { .accepted = false, .unparsable = true };
}

BootstrapResult bootstrap(Diary& diary, const APath& diaryDir, bool dryRun) {
    State state;
    const auto rows = orderedEntries(diary);
    for (const auto& row : rows) {
        state.scanned << row.noteName;
    }
    for (const auto& page : diary.pages().list()) {
        state.pages[foldSpelling(page.title)] = State::Page { .title = page.title,
                                                              .mtime = pageMtime(diaryDir, page),
                                                              .newEntries = 0,
                                                              .lastListed = 0 };
    }
    if (!dryRun) {
        saveState(diaryDir, state);
    }
    return BootstrapResult { .entriesScanned = static_cast<int>(state.scanned.size()),
                             .pagesTracked = static_cast<int>(state.pages.size()) };
}

DumpTail takeDumpTail(Diary& diary) {
    const auto diaryDir = diary.directory();
    auto state = readState(diaryDir);
    if (state.pending.empty()) {
        return {};
    }
    DumpTail tail { .prompt = renderListTail(state.pending), .listedTitles = state.pending.listedTitles() };
    const maintenance_log::Session session { .trigger = "dump" };
    maintenance_log::log(session, "pages.list_delivered",
                         { .grownTitles = state.pending.grownTitles(),
                           .candidatesTitles = state.pending.candidateNames() });
    state.pending = {};
    saveState(diaryDir, state);
    return tail;
}

AString renderListTail(const PendingList& list) {
    AString grown;
    for (const auto& page : list.grown) {
        grown += "- [[{}]] — {} новых записей с момента последней записи страницы\n"_format(page.title,
                                                                                           page.newEntries);
    }
    AString candidates;
    for (const auto& candidate : list.candidates) {
        AStringVector links;
        for (const auto& entry : candidate.entries) {
            links << "[[{}]]"_format(entry);
        }
        candidates += "- {} — записи: {}\n"_format(candidate.name, links.join(", "));
    }
    auto tail = prompts().pageLists;
    tail.replaceAll("${GROWN}", grown.empty() ? "- (нет)" : AString(util::trimAscii(AStringView(grown))));
    tail.replaceAll("${CANDIDATES}",
                    candidates.empty() ? "- (нет)" : AString(util::trimAscii(AStringView(candidates))));
    return tail;
}

AFuture<PassResult> runPass(PassOptions options, Diary& diary) {
    // a run without a client must be refused before anything happens, as the pyramid build does
    if (!options.openAI && !options.dryRun) {
        throw AException("pages-pass: no LLM client");
    }
    PassResult result;
    const auto now = options.now.valueOr(std::chrono::duration_cast<std::chrono::seconds>(
                                           std::chrono::system_clock::now().time_since_epoch())
                                           .count());
    const maintenance_log::Session fallbackSession { .trigger = "pages-pass" };
    const auto& session = options.session ? *options.session : fallbackSession;
    const auto startedAt = std::chrono::steady_clock::now();
    const auto journalSeconds = [&] {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - startedAt).count();
    };

    auto state = readState(options.diaryDir);
    const auto rows = orderedEntries(diary);
    const auto pages = diary.pages().list();
    auto folds = pageFoldsOf(pages);

    ASet<AString> existingNoteNames;
    for (const auto& row : rows) {
        existingNoteNames << row.noteName;
    }

    // the state derives from the diary: entries and pages that are gone take their records with them
    for (auto it = state.scanned.begin(); it != state.scanned.end();) {
        if (!existingNoteNames.contains(*it)) {
            it = state.scanned.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = state.entryFailures.begin(); it != state.entryFailures.end();) {
        if (!existingNoteNames.contains(it->first)) {
            it = state.entryFailures.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = state.names.begin(); it != state.names.end();) {
        ASet<AString> alive;
        for (const auto& entry : it->second.entries) {
            if (existingNoteNames.contains(entry)) {
                alive << entry;
            }
        }
        it->second.entries = std::move(alive);
        if (it->second.entries.empty()) {
            it = state.names.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = state.pages.begin(); it != state.pages.end();) {
        if (!folds.contains(it->first)) {
            it = state.pages.erase(it);
        } else {
            ++it;
        }
    }

    // page records: a page the state does not know yet starts with its file mtime and a zero count; a file that
    // changed since the last pass (she rewrote it, or a hand edit) starts counting from zero
    for (const auto& page : pages) {
        const auto folded = foldSpelling(page.title);
        const auto mtime = pageMtime(options.diaryDir, page);
        auto& record = state.pages[folded];
        record.title = page.title;
        if (record.mtime != mtime) {
            record.mtime = mtime;
            record.newEntries = 0;
        }
    }

    // the unscanned entries (or all of them for --discover), oldest first
    AVector<const EntryRow*> todo;
    for (const auto& row : rows) {
        if (options.discover || !state.scanned.contains(row.noteName)) {
            todo << &row;
        }
    }
    if (options.limit > 0 && todo.size() > static_cast<std::size_t>(options.limit)) {
        todo.erase(todo.begin() + static_cast<std::ptrdiff_t>(options.limit), todo.end());
    }
    result.entriesScanned = static_cast<int>(todo.size());

    if (options.dryRun) {
        co_return result;
    }

    // -------- extraction: up to misc.pyramid_build_streams requests in flight, batches like the pyramid build
    struct Extraction {
        const EntryRow* row = nullptr;
        AVector<EntityItem> items;
    };
    AVector<Extraction> extracted;
    int consecutiveFailures = 0;
    const auto abortAfter = options.abortAfter > 0 ? options.abortAfter : MAX_CONSECUTIVE_FAILURES;
    const auto guardTriggered = [&] { return consecutiveFailures >= abortAfter; };

    const auto extractPrompt = [&](const EntryRow& row) {
        return "### запись {}\n\n{}"_format(
          row.noteName,
          truncateCodepoints(util::trimAscii(AStringView(row.entry->freeformBody)), EXTRACT_BODY_CODEPOINTS));
    };

    std::size_t next = 0;
    while (next < todo.size()) {
        if (guardTriggered()) {
            break;   // an endpoint that went away must not burn the whole night; the rest waits for the next sleep
        }
        struct InFlight {
            AFuture<ChatOutcome> future;
            const EntryRow* row;
            AString prompt;
        };
        const auto streams = std::clamp<std::size_t>(config().pyramidBuildStreams, 1, 16);
        AVector<InFlight> batch;
        while (batch.size() < streams && next < todo.size() && !guardTriggered()) {
            const auto* row = todo[next];
            batch << InFlight { .future = chatOnce(options, prompts().entityExtract, extractPrompt(*row), 300),
                                .row = row,
                                .prompt = extractPrompt(*row) };
            ++next;
        }
        for (const auto& flight : batch) {
            auto answer = co_await flight.future;
            ++result.requests;
            if (answer.failed) {
                ++consecutiveFailures;
                continue;
            }
            auto items = parseEntities(answer.content);
            if (!items) {
                // one retry of an unparsable answer; a request failure of the retry counts as any other
                auto retry = co_await chatOnce(options, prompts().entityExtract, flight.prompt, 300);
                ++result.requests;
                if (retry.failed) {
                    ++consecutiveFailures;
                    continue;
                }
                items = parseEntities(retry.content);
            }
            if (!items) {
                // a poison entry: remembered with a failure count and retried on a later pass, given up after
                // ENTRY_GIVE_UP_AFTER failed passes — it must not keep the sleep from ending
                const auto failures = ++state.entryFailures[flight.row->noteName];
                if (failures >= ENTRY_GIVE_UP_AFTER) {
                    ALogger::warn(LOG_TAG) << "{}: extraction given up after {} failed passes"_format(
                      flight.row->noteName, failures);
                    state.entryFailures.erase(flight.row->noteName);
                    state.scanned << flight.row->noteName;
                }
                continue;
            }
            consecutiveFailures = 0;
            state.entryFailures.erase(flight.row->noteName);   // a stale count does not outlive a success
            extracted << Extraction { .row = flight.row, .items = std::move(*items) };
        }
    }
    if (guardTriggered()) {
        result.stoppedByFailures = true;
        maintenance_log::log(session, "maintenance.error",
                             { .stage = "pages.pass",
                               .what = "{} requests failed in a row (--abort-after {})"_format(consecutiveFailures,
                                                                                              abortAfter) });
    }

    // -------- resolution and accumulation: a spelling that folds onto a page (its title, an alias or the file
    // name) links the entry to it; otherwise it is an unmatched name, grouped by the folded spelling and nothing
    // else — no merging by similarity, containment or an LLM call. Every processed entry takes part, its
    // extraction succeeded or not: the body's [[links]] count for what they name either way.
    AMap<AString, AVector<EntityItem>> itemsByNote;
    for (const auto& extraction : extracted) {
        itemsByNote[extraction.row->noteName] = std::move(extraction.items);
    }
    for (const auto* row : todo) {
        ASet<AString> countedFor;
        for (const auto& target : linkTargets(row->entry->freeformBody)) {
            if (auto it = folds.find(foldSpelling(target)); it != folds.end()) {
                countedFor << it->second;
            }
        }
        if (auto items = itemsByNote.find(row->noteName); items != itemsByNote.end()) {
            for (const auto& item : items->second) {
                FoldedItem folded { .folded = foldSpelling(item.name),
                                    .name = SpellingCount { .original = item.name, .count = 1 } };
                for (const auto& spelling : item.also) {
                    folded.also << SpellingCount { .original = spelling, .count = 1 };
                }
                // the name first, then its other spellings; the first page match wins and only one page is counted
                AString matched;
                auto matchOf = [&](AStringView spelling) -> AOptional<AString> {
                    if (auto it = folds.find(foldSpelling(spelling)); it != folds.end()) {
                        return it->second;
                    }
                    return std::nullopt;
                };
                if (auto m = matchOf(item.name)) {
                    matched = *m;
                } else {
                    for (const auto& spelling : item.also) {
                        if (auto m = matchOf(spelling)) {
                            matched = *m;
                            break;
                        }
                    }
                }
                if (matched.empty()) {
                    auto& group = state.names[folded.folded];
                    mergeItem(group, folded);
                    group.entries << row->noteName;
                } else {
                    countedFor << matched;
                }
            }
        }
        // an entry counts for a page at most once per pass, and only when it is newer than the page file
        for (const auto& folded : countedFor) {
            if (auto it = state.pages.find(folded); it != state.pages.end() && row->date > it->second.mtime) {
                ++it->second.newEntries;
            }
        }
    }

    // -------- page creation: unmatched names that PAGE_ENTRIES_MIN or more entries mention and that no page covers
    AVector<std::pair<AString, AString>> drafts;   // (folded key, display title)
    for (auto& [folded, group] : state.names) {
        if (static_cast<int>(group.entries.size()) >= PAGE_ENTRIES_MIN && group.draftFailures < DRAFT_GIVE_UP_AFTER) {
            drafts << std::pair { folded, displaySpelling(group) };
        }
    }
    std::sort(drafts.begin(), drafts.end(), [&](const auto& a, const auto& b) {
        const auto entriesOf = [&](const AString& key) {
            return state.names.contains(key) ? state.names.at(key).entries.size() : std::size_t { 0 };
        };
        if (entriesOf(a.first) != entriesOf(b.first)) {
            return entriesOf(a.first) > entriesOf(b.first);
        }
        return a.first < b.first;
    });

    int created = 0;
    for (const auto& [folded, title] : drafts) {
        if (created >= static_cast<int>(MAX_PAGES_PER_PASS) || guardTriggered()) {
            break;   // the rest wait for the next sleep; a gone endpoint must not burn through the names
        }
        if (!state.names.contains(folded)) {
            continue;   // the group dissolved: a page created above claimed one of its spellings
        }
        if (folds.contains(folded)) {
            state.names.erase(folded);
            continue;   // resolved while we were working (a page appeared)
        }
        const auto& group = state.names.at(folded);

        // aliases: the group's other spellings that are long enough, unclaimed and not contested by another
        // unmatched group; the model's own Aliases: line is never trusted
        AStringVector aliases;
        for (const auto& spelling : group.spellings) {
            const auto spellingFold = foldSpelling(spelling);
            if (spellingFold == folded || codepointLength(spelling) < MIN_ALIAS_CODEPOINTS ||
                folds.contains(spellingFold) || state.names.contains(spellingFold)) {
                continue;   // the title itself, too short, claimed by another page, or another group's name
            }
            aliases << spelling;
        }

        // the draft: one request plus one retry; a draft that fails validation is given up for this sleep and
        // retried on a later one, at most DRAFT_GIVE_UP_AFTER times. The draft is built from the entries alone.
        const auto userPrompt = buildDraftPrompt(title, group, rows);

        // the subject's own names the about-subject checks count by: the decided title and the validated aliases.
        // Alex2772 (12 Dec 2026): copied by hand - AUI's operator<< appends a non-const lvalue container through
        // make_move_iterator and empties it, and aliases must survive until the page is built from it.
        AStringVector subjectNames = aliases;
        subjectNames << title;

        AOptional<AString> note;

        /**
         * @brief A draft that is not about its subject: the journal's reason token, the model's verdict and the
         *       human-readable detail.
         */
        struct Rejection {
            AString reason;
            AOptional<AString> about;
            AOptional<AString> what;
        };
        AOptional<Rejection> rejection;
        for (int attempt = 0; attempt < MAX_ATTEMPTS && !note.hasValue() && !rejection.hasValue() &&
                               !guardTriggered();
             ++attempt) {
            auto answer = co_await chatOnce(options, prompts().pageDraft, userPrompt, 1500);
            ++result.requests;
            if (answer.failed) {
                ++consecutiveFailures;
                continue;
            }
            consecutiveFailures = 0;
            note = validateDraft(title, answer.content, folds);
            if (!note.hasValue()) {
                continue;   // a junk answer: retried, then given up for this sleep, as before
            }
            // the mechanical check first: another page's name outweighing the subject's own is already a draft
            // about somebody else, and it costs no model call
            if (auto reason = aboutRejectReason(*note, subjectNames, pages)) {
                rejection = Rejection { .reason = "mechanical",
                                        .what = AString(util::trimAscii(AStringView(*reason))) };
                note.reset();
                break;
            }
            auto verdict = co_await chatOnce(options, prompts().pageAboutCheck,
                                             "Заголовок страницы: {}\n\n{}"_format(title, *note),
                                             ABOUT_CHECK_MAX_TOKENS);
            ++result.requests;
            if (verdict.failed) {
                ++consecutiveFailures;
                note.reset();
                continue;   // a gone endpoint is any other transport failure; the attempt loop may redraft
            }
            consecutiveFailures = 0;
            const auto verdictCheck = aboutCheckVerdict(verdict.content, title, subjectNames, pages);
            if (!verdictCheck.accepted) {
                const bool unparsable = verdictCheck.unparsable;
                rejection = Rejection {
                    .reason = unparsable ? AString("model-unparsable") : AString("model-someone-else"),
                    .about = verdictCheck.name,
                    .what = unparsable ? AString("the model check's answer did not parse")
                             : verdictCheck.name ? "the model check said: «{}»"_format(*verdictCheck.name)
                                                 : AString("the model check said the page is not mainly about the "
                                                           "subject"),
                };
                note.reset();
                break;
            }
        }
        if (guardTriggered()) {
            result.stoppedByFailures = true;
            maintenance_log::log(session, "maintenance.error",
                                 { .stage = "pages.pass",
                                   .what = "{} requests failed in a row (--abort-after {})"_format(
                                     consecutiveFailures, abortAfter) });
            break;
        }
        if (rejection.hasValue()) {
            // Alex2772 (12 Dec 2026): a draft that is not about its subject is definitive — at temperature 0 the
            // same input writes the same wrong page, so the harness stops drafting the name and hands it to her:
            // draftFailures reaches DRAFT_GIVE_UP_AFTER, which is exactly the candidates path of the list below.
            // A rejection is not a transport failure: the guard above stays untouched.
            state.names[folded].draftFailures = DRAFT_GIVE_UP_AFTER;
            maintenance_log::log(session, "page.draft_rejected",
                                 { .reason = rejection->reason,
                                   .title = title,
                                   .about = rejection->about,
                                   .what = rejection->what });
            ALogger::warn(LOG_TAG) << "page \"" << title << "\": the draft is not about its subject ("
                                   << rejection->reason << "); the name goes to her candidates";
            continue;
        }
        if (!note.hasValue()) {
            ++state.names[folded].draftFailures;
            ALogger::warn(LOG_TAG) << "page \"{}\": no valid draft this pass ({} failed pass(es))"_format(
              title, state.names[folded].draftFailures);
            continue;
        }

        Pages::Page page { .title = title, .aliases = std::move(aliases), .note = std::move(*note) };
        page.note = page_tools::linkifyPageOwnNote(page.note, pages, page, config().linkifyPageAliases);
        // the harness writes a page only at creation, and only where no page stands: the title was resolved as
        // unmatched above, so a hand-edited page file stays byte-identical
        diary.pages().save(page);
        ++created;
        ++result.pagesCreated;
        result.createdTitles << page.title;
        maintenance_log::log(session, "page.written",
                             { .title = page.title,
                               .created = true,
                               .entriesLinked = util::countEntryLinks(diary, page.note) });
        ALogger::info(LOG_TAG) << "page \"{}\" created from {} entr{}"_format(
          page.title, group.entries.size(), group.entries.size() == 1 ? "y" : "ies");

        // the new page claims its title and aliases: names that fold onto them resolve from now on
        state.pages[folded] = State::Page { .title = page.title,
                                            .mtime = pageMtime(options.diaryDir, page),
                                            .newEntries = 0,
                                            .lastListed = 0 };
        folds.emplace(folded, folded);
        for (const auto& alias : page.aliases) {
            folds.emplace(foldSpelling(alias), folded);
        }
        state.names.erase(folded);
        dissolveResolvedNames(state, folds, page.title);
    }

    // -------- the list for the next dump: grown pages and candidates she has not heard from in time
    PendingList list;
    {
        AVector<const State::Page*> grown;
        for (const auto& [folded, record] : state.pages) {
            if (record.newEntries >= PAGE_GROWN_NEW_ENTRIES && now - record.lastListed >= LISTED_TODAY_SECONDS) {
                grown << &record;
            }
        }
        std::sort(grown.begin(), grown.end(), [](const State::Page* a, const State::Page* b) {
            if (a->newEntries != b->newEntries) {
                return a->newEntries > b->newEntries;
            }
            return a->title < b->title;
        });
        for (const auto* record : grown | ranges::view::take(LIST_MAX_PER_KIND)) {
            list.grown << PendingList::Grown { .title = record->title, .newEntries = record->newEntries };
        }

        AVector<std::pair<AString, AString>> candidates;   // (folded key, display name)
        for (const auto& [folded, group] : state.names) {
            if (now - group.lastListed < CANDIDATE_LIST_COOLDOWN) {
                continue;   // a name she ignores must not come back every night
            }
            const bool givenUp = group.draftFailures >= DRAFT_GIVE_UP_AFTER;
            if (static_cast<int>(group.entries.size()) < PAGE_ENTRIES_MIN || givenUp) {
                candidates << std::pair { folded, displaySpelling(group) };
            }
        }
        std::sort(candidates.begin(), candidates.end(), [&](const auto& a, const auto& b) {
            const auto newestOf = [&](const AString& key) {
                std::int64_t newest = 0;
                if (!state.names.contains(key)) {
                    return newest;
                }
                for (const auto& entry : state.names.at(key).entries) {
                    const auto rowIt =
                      std::find_if(rows.begin(), rows.end(), [&](const EntryRow& row) { return row.noteName == entry; });
                    if (rowIt != rows.end()) {
                        newest = std::max(newest, rowIt->date);
                    }
                }
                return newest;
            };
            const auto entriesA = state.names.contains(a.first) ? state.names.at(a.first).entries.size() : 0;
            const auto entriesB = state.names.contains(b.first) ? state.names.at(b.first).entries.size() : 0;
            if (entriesA != entriesB) {
                return entriesA > entriesB;   // two entries first
            }
            const auto newestA = newestOf(a.first);
            const auto newestB = newestOf(b.first);
            if (newestA != newestB) {
                return newestA > newestB;   // most recent first
            }
            return a.first < b.first;
        });
        for (const auto& [folded, name] : candidates | ranges::view::take(LIST_MAX_PER_KIND)) {
            AStringVector entries;
            if (auto it = state.names.find(folded); it != state.names.end()) {
                entries = sortedEntries(it->second);
                it->second.lastListed = now;
            }
            list.candidates << ListCandidate { .name = name, .entries = std::move(entries) };
        }
        for (const auto& page : list.grown) {
            if (auto it = state.pages.find(foldSpelling(page.title)); it != state.pages.end()) {
                it->second.lastListed = now;
            }
        }
    }

    if (!list.empty()) {
        state.pending = std::move(list);
        // a newer list replaces one that was never delivered; an empty list leaves the pending one alone
        result.grownTitles = state.pending.grownTitles();
        result.candidatesTitles = state.pending.candidateNames();
        maintenance_log::log(session, "pages.list_enqueued",
                             { .grownTitles = result.grownTitles,
                               .candidatesTitles = result.candidatesTitles });
    }

    // -------- scanned: everything processed this run, the given-up entries included; --discover leaves the
    // entries it could not extract unscanned, so the nightly pass retries them
    for (const auto& extraction : extracted) {
        state.scanned << extraction.row->noteName;
    }
    if (options.discover) {
        for (const auto& row : rows) {
            if (!state.entryFailures.contains(row.noteName)) {
                state.scanned << row.noteName;
            }
        }
    }

    saveState(options.diaryDir, state);

    maintenance_log::log(session, "pages.pass",
                         { .entriesScanned = result.entriesScanned,
                           .createdTitles = result.createdTitles,
                           .grownTitles = result.grownTitles,
                           .candidatesTitles = result.candidatesTitles,
                           .seconds = journalSeconds() });

    co_return result;
}

}   // namespace page_lifecycle
