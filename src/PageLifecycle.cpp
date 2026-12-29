//
// PageLifecycle: the nightly entity pass that builds pages and tells the character which pages to rewrite and
// which names deserve one. See PageLifecycle.h.
//

#include "PageLifecycle.h"

#include "PageEvidence.h"
#include "PageResolver.h"
#include "DiaryOrganizer.h"
#include "PageView.h"
#include "config.h"
#include "prompts.h"
#include "tools/page_common.h"
#include "util/diary_save_entries.h"
#include "util/fold_case.h"
#include "util/json_utils.h"
#include "util/page_sections.h"
#include "util/publish_file.h"
#include "util/stop_words.h"

#include <AUI/Common/AByteBuffer.h>
#include <AUI/IO/AFileInputStream.h>
#include <AUI/Logging/ALogger.h>
#include <AUI/Util/kAUI.h>

#include <range/v3/view/take.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>

static constexpr auto LOG_TAG = "PageLifecycle";

using namespace std::chrono_literals;

AJSON_FIELDS(page_lifecycle::ListCandidate, AJSON_FIELDS_ENTRY(name) AJSON_FIELDS_ENTRY(entries))

AJSON_FIELDS(page_lifecycle::PendingList::Grown, AJSON_FIELDS_ENTRY(title) AJSON_FIELDS_ENTRY(newEntries))

AJSON_FIELDS(page_lifecycle::PendingList, AJSON_FIELDS_ENTRY(enqueuedAt) AJSON_FIELDS_ENTRY(grown) AJSON_FIELDS_ENTRY(candidates))

AJSON_FIELDS(
    page_lifecycle::State::Page::PendingWrite,
    AJSON_FIELDS_ENTRY(bodyFp) AJSON_FIELDS_ENTRY(digestsFp) AJSON_FIELDS_ENTRY(evidenceFp)(
        evidenceReferences, "evidenceReferences", AJsonFieldFlags::OPTIONAL)(
        organizerInputFp, "organizerInputFp", AJsonFieldFlags::OPTIONAL))

AJSON_FIELDS(
    page_lifecycle::State::Name,
    AJSON_FIELDS_ENTRY(spellings) AJSON_FIELDS_ENTRY(spellingCounts) AJSON_FIELDS_ENTRY(entries) AJSON_FIELDS_ENTRY(lastListed)(
        lastDraftAttempt, "lastDraftAttempt", AJsonFieldFlags::OPTIONAL))

// the ownership fingerprints ride with the OPTIONAL flag: a state file written before they existed must keep
// reading (a missing field leaves the record empty, and an empty record counts as hand-made)
AJSON_FIELDS(
    page_lifecycle::State::Page,
    AJSON_FIELDS_ENTRY(title) AJSON_FIELDS_ENTRY(mtime) AJSON_FIELDS_ENTRY(newEntries) AJSON_FIELDS_ENTRY(lastListed)(
        ownedBodyFp, "ownedBodyFp", AJsonFieldFlags::OPTIONAL)(ownedDigestsFp, "ownedDigestsFp",
        AJsonFieldFlags::OPTIONAL)(ownedEvidenceFp, "ownedEvidenceFp", AJsonFieldFlags::OPTIONAL)(
        evidenceReferences, "evidenceReferences", AJsonFieldFlags::OPTIONAL)(
        organizerInputFp, "organizerInputFp", AJsonFieldFlags::OPTIONAL)(
        pendingWrite, "pendingWrite", AJsonFieldFlags::OPTIONAL))

AJSON_FIELDS(
    page_lifecycle::State,
    AJSON_FIELDS_ENTRY(scanned) AJSON_FIELDS_ENTRY(entryFailures) AJSON_FIELDS_ENTRY(names) AJSON_FIELDS_ENTRY(pages)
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
 * @brief The note normalized the way a page file reads back ({@link Pages::parseFile} trims the newlines): the
 *       basis the ownership fingerprints are computed over, so a saved body and its read-back copy fingerprint
 *       the same.
 */
AString normalizedNote(AStringView note) { return AString(note).trim('\n'); }

/**
 * @brief FNV-1a over the bytes: the stable fingerprint of a page body (std::hash is not stable between runs).
 */
std::uint64_t fnv1a(std::string_view bytes) {
    std::uint64_t hash = 0xcbf29ce484222325;
    for (const auto c : bytes) {
        hash ^= static_cast<std::uint8_t>(c);
        hash *= 0x100000001b3;
    }
    return hash;
}

/**
 * @brief The hex fingerprint of a body: the ownership record {@link refreshPages} compares against the body on disk.
 */
AString fingerprintHex(std::uint64_t hash) {
    AString result;
    for (int i = 60; i >= 0; i -= 4) {
        result += "0123456789abcdef"[static_cast<int>((hash >> i) & 0xF)];
    }
    return result;
}

/**
 * @brief The body fingerprint of the page as the file now holds it: the note parsed back from the vault.
 * @details
 * Alex2772 (13 Dec 2026): the ownership fingerprint is recorded from the written file, not from the in-memory
 * note — the two agree only through the serialize/parse round-trip, and a drift between them fences the page off
 * as hand-edited forever (a real run lost one page this way). A page that names itself — the pyramid builder
 * links its digest texts, so a created or rebuilt body can carry [[<its own title>]] — stays harness-owned either
 * way: the fingerprint is the fingerprint of exactly the bytes the file holds.
 */
AString ownedBodyFingerprint(const APath& diaryDir, const Pages::Page& page) {
    const auto file = diaryDir / "pages" / "{}.md"_format(Diary::sanitizeFileName(page.title));
    const auto onDisk = Pages::parseFile(
        file.filenameWithoutExtension(), AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(file))));
    return bodyFingerprint(onDisk.note);
}

/**
 * @brief The fingerprint of the set of digests that name the subject: the rebuild trigger of a harness-owned page.
 * @details
 * Every digest whose text names the subject takes part by note name and, when available, by revision. That covers
 * both a new source and a source rebuilt under its existing name.
 */
AString digestSetFingerprint(const page_view::Subject& subject,
                             const AVector<page_view::Source>& digests,
                             std::span<const AString> foldedDigests = {}) {
    const auto folds = page_view::subjectFolds(subject);
    AStringVector notes;
    for (std::size_t i = 0; i < digests.size(); ++i) {
        const auto& digest = digests[i];
        const auto folded = foldedDigests.empty() ? page_view::foldName(digest.text) : AString();
        if (page_view::namesSubject(foldedDigests.empty() ? AStringView(folded) : AStringView(foldedDigests[i]), folds)) {
            notes << (digest.revision.empty() ? digest.note : digest.note + "\t" + digest.revision);
        }
    }
    std::sort(notes.begin(), notes.end());
    return fingerprintHex(fnv1a(notes.join('\n').bytes()));
}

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
        const bool rightOk =
            end >= foldedBody.size() || !page_tools::isWordCodepoint(page_tools::decodeCodepoint(foldedBody, end));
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
        messages << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER, .content = std::move(userPrompt) };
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
 * @brief How many closing brackets back from the end the candidate spans may walk: the real answer needed six
 *       (two of them inside a string), eight gives headroom.
 * @details
 * Alex2772 (13 Dec 2026): the answer that broke the pass closed an object while its inner array was still open,
 * closed the array after it and left one stray `]` on top — `["…", "…"}] ]`; the widest span never parses, and
 * neither does any span bounded by a `]` alone: the walk steps over `}` too and closes the array behind a
 * complete element, so the answer's complete prefix is taken and its broken tail is dropped, not salvaged.
 */
constexpr std::size_t MAX_JSON_SPAN_BACKSTEPS = 8;

/**
 * @brief Cuts out a candidate `[...]` array of a model answer: from the first `[` to the `backSteps`-th closing
 *       bracket (`]` or `}`) from the end.
 */
AOptional<AString> jsonArraySpan(AStringView raw, std::size_t backSteps) {
    const auto bytes = stripJsonFences(raw).bytes();
    const auto begin = bytes.find('[');
    if (begin == std::string_view::npos) {
        return std::nullopt;
    }
    auto end = bytes.size();
    for (std::size_t i = 0; i <= backSteps && end > begin; ++i) {
        end = bytes.find_last_of("]}", end - 1);
        if (end == std::string_view::npos || end < begin) {
            return std::nullopt;   // no more brackets to step back to
        }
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

constexpr std::size_t EVIDENCE_BODY_BUDGET = 1'600;
constexpr std::size_t EVIDENCE_INPUT_BYTES = 28'000;
constexpr int EVIDENCE_REQUEST_LIMIT = 8;
constexpr std::size_t EVIDENCE_SELECTION_LIMIT = 4;

struct EvidenceInput {
    AString json;
    AVector<page_evidence::Passage> passages;
};

AString evidenceReferenceLinks(AStringView page) {
    const auto details = page.find(page_sections::DETAILS);
    const auto seeAlso = details == AStringView::NPOS ? AStringView::NPOS : page.find("## See also\n", details);
    auto links = Diary::foldedLinkTargets(page.substr(0, details));
    if (seeAlso != AStringView::NPOS) {
        const auto footer = Diary::foldedLinkTargets(page.substr(seeAlso));
        links.insert(footer.begin(), footer.end());
    }
    AString references;
    for (const auto& link : links) {
        references += "[[{}]]\n"_format(link);
    }
    return references;
}

EvidenceInput evidenceInput(const Pages::Page& page, AVector<page_evidence::Passage> passages, AStringView prompt) {
    constexpr std::size_t CHAT_ENVELOPE_BYTES = 1'024;
    EvidenceInput input;
    AJson::Array cards;
    std::size_t bytes = prompt.size() + CHAT_ENVELOPE_BYTES + AJson::toString(AJson(page.title)).size() +
                       AJson::toString(AJson(page.note)).size();
    std::ranges::stable_partition(passages, [](const auto& passage) { return passage.level == 0; });
    for (auto& passage : passages) {
        if (page.note.contains(passage.text) || passage.note.contains("]") || passage.note.contains("|")) {
            continue;
        }
        AJson card = AJson::Object {
            { "n", static_cast<int>(cards.size() + 1) },
            { "source", passage.note },
            { "level", passage.level },
            { "kind", passage.level == 0 ? AString("исходная запись") : AString("дайджест") },
            { "text", passage.text },
        };
        const auto cardBytes = AJson::toString(card).size() + 2;
        if (bytes + cardBytes > EVIDENCE_INPUT_BYTES) {
            continue;
        }
        bytes += cardBytes;
        cards << std::move(card);
        input.passages << std::move(passage);
    }
    input.json = AJson::toString(AJson::Object {
        { "title", page.title },
        { "overview", page.note },
        { "passages", std::move(cards) },
    });
    return input;
}

AFuture<AOptional<AVector<std::size_t>>> chooseEvidence(
    _<IOpenAIChat> openAI, AString prompt, AString input, std::size_t passageCount) {
    try {
        IOpenAIChat::Session messages {
            { .role = IOpenAIChat::Message::Role::USER, .content = std::move(input) },
        };
        const auto response = co_await openAI->chat(
            { .systemPrompt = std::move(prompt),
              .maxOutputTokens = 220,
              .config = config().llmDiary,
              .reasoningEffort = AString("none"),
              .temperature = 0.f,
              .responseFormat = AJson::Object { { "type", "json_object" } } },
            std::move(messages)).withTimeout(90s);
        if (response.choices.empty() || response.choices.front().finish_reason != "stop" ||
            !response.choices.front().message.tool_calls.empty()) {
            co_return std::nullopt;
        }
        const auto json = AJson::fromString(AString(stripJsonFences(response.choices.front().message.content)));
        const auto object = json.asObjectOpt();
        if (!object) {
            co_return std::nullopt;
        }
        const auto it = std::ranges::find(*object, AString("picks"), &AJson::Object::value_type::first);
        if (it == object->end()) {
            co_return std::nullopt;
        }
        const auto picks = it->second.asArrayOpt();
        if (!picks || picks->size() > EVIDENCE_SELECTION_LIMIT) {
            co_return std::nullopt;
        }
        AVector<std::size_t> chosen;
        for (const auto& pick : *picks) {
            const auto number = pick.asLongIntOpt();
            if (!number || *number < 1 || static_cast<std::size_t>(*number) > passageCount) {
                co_return std::nullopt;
            }
            const auto index = static_cast<std::size_t>(*number - 1);
            if (!chosen.contains(index)) {
                chosen << index;
            }
        }
        co_return chosen;
    } catch (const AException& e) {
        ALogger::warn(LOG_TAG) << "page evidence request failed: " << e.getMessage();
        co_return std::nullopt;
    }
}

AOptional<AString> renderEvidence(const APath& diaryDir,
                                  const AVector<page_evidence::Passage>& passages,
                                  const AVector<std::size_t>& picks) {
    AString details = "\n";
    details += page_sections::DETAILS;
    auto used = page_tools::lengthInCodepoints(details);
    bool any = false;
    for (const auto index : picks) {
        const auto& passage = passages.at(index);
        const auto filename = passage.note + ".md";
        const auto source = passage.level == 0 ? diaryDir / filename : diaryDir / "digests" / filename;
        if (!source.isRegularFileExists() ||
            !AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(source))).contains(passage.text)) {
            return std::nullopt;
        }
        const auto line = "- {} ([[{}]])\n"_format(passage.text, passage.note);
        const auto length = page_tools::lengthInCodepoints(line);
        if (used + length > EVIDENCE_BODY_BUDGET) {
            continue;
        }
        used += length;
        any = true;
        details += line;
    }
    return any ? std::move(details) : AString {};
}

/**
 * @brief Validates the parsed array into entity items: every element must be an object with a non-empty `name`,
 *       its `also` an array of strings (or null). One broken item invalidates the whole answer.
 */
AOptional<AVector<EntityItem>> parseEntityArray(const AJson& json) {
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

/**
 * @brief Parses the extraction answer: a JSON list of {"name", "also"} objects.
 * @details
 * The widest span fails when a closing bracket is stray or misplaced (a real answer closed an object while its
 * inner array was still open, closed the array after it and left one stray `]` on top): the candidate spans walk
 * back over the closing brackets, a bounded number of steps, and the first span that parses whole wins. The tail
 * after the accepted span is dropped, never salvaged — one broken item inside the accepted span still
 * invalidates the whole answer, as the experiment did. Nothing is asked again either way: the same prompt at
 * temperature 0 returns the same bytes back.
 */
AOptional<AVector<EntityItem>> parseEntities(AStringView raw) {
    const auto parse = [](AStringView text) -> AOptional<AJson> {
        try {
            return AJson::fromString(AString(text));
        } catch (const AException&) {
            return std::nullopt;
        }
    };
    for (std::size_t backSteps = 0; backSteps <= MAX_JSON_SPAN_BACKSTEPS; ++backSteps) {
        auto span = jsonArraySpan(raw, backSteps);
        if (!span) {
            return std::nullopt;   // no more brackets to step back to
        }
        // the span as it is; when it does not parse, the span may end inside the array (at the `}` of a complete
        // element): closing it may finish the answer. A span that ends inside a string stays broken (the string
        // reader runs to the end).
        auto json = parse(*span);
        if (!json) {
            json = parse(*span + "]");
        }
        if (json) {
            return parseEntityArray(*json);
        }
    }
    return std::nullopt;
}

struct EntryRow {
    AString noteName;
    AString body;
    std::int64_t date = 0;   ///< unix seconds; 0 when the note carries no date (it never counts as new for a page).
    bool memoryUpdate = false;
};

/**
 * @brief An owned pass snapshot in note-name order. The diary cache can change while extraction awaits the model.
 */
AVector<EntryRow> snapshotEntries(const Diary& diary) {
    const auto& entries = diary.list();
    AVector<EntryRow> rows;
    rows.reserve(entries.size());
    for (const auto& entry : entries) {
        rows << EntryRow { .noteName = entry.fileStemOrId(), .body = entry.freeformBody,
                           .date = entryDateUnix(entry).valueOr(0), .memoryUpdate = page_tools::isMemoryUpdate(entry) };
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
    const PageResolver resolver(pages);
    for (const auto& page : pages) {
        const auto titleFold = foldSpelling(page.title);
        result[titleFold] = titleFold;
        if (!page.fileName.empty()) {
            result[foldSpelling(page.fileName)] = titleFold;
        }
    }
    for (const auto& page : pages) {
        for (const auto& alias : page.aliases) {
            const auto owner = resolver.resolve(alias);
            if (owner && &pages[*owner] == &page) {
                result.emplace(foldSpelling(alias), foldSpelling(page.title));
            }
        }
    }
    return result;
}

/**
 * @brief Drops the page records filed under anything but the fold of a page's own title — the key every path
 *       looks records up by — and returns how many were dropped.
 * @details
 * Alex2772 (13 Dec 2026): the creation filed records under the fold of the model-returned name, and a model name
 * that folds differently from the most frequent spelling (the title) left the record unreachable — the refresh
 * then minted an empty phantom by looking, an empty record counts as hand-made, and with `--apply` the phantom
 * was saved. The state is a rebuildable cache: the orphans are dropped on load, and the journal says how many.
 */
int dropOrphanPageRecords(State& state, const AVector<Pages::Page>& pages) {
    ASet<AString> titleFolds;
    for (const auto& page : pages) {
        titleFolds << foldSpelling(page.title);
    }
    int dropped = 0;
    for (auto it = state.pages.begin(); it != state.pages.end();) {
        if (!titleFolds.contains(it->first)) {
            it = state.pages.erase(it);
            ++dropped;
        } else {
            ++it;
        }
    }
    return dropped;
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
 * @brief The page file's modification time, unix seconds; 0 when the file is gone. The file is the one
 *       {@link Pages} writes for that title.
 */
std::int64_t pageMtime(const APath& diaryDir, const Pages::Page& page) {
    const auto file = diaryDir / "pages" / "{}.md"_format(Diary::sanitizeFileName(page.title));
    return file.isRegularFileExists() ? static_cast<std::int64_t>(file.fileModifyTime()) : 0;
}

void recoverPageWrite(const APath& diaryDir, const Pages::Page& page, State::Page& record) {
    if (!record.pendingWrite) {
        return;
    }
    const auto& pending = *record.pendingWrite;
    if (bodyFingerprint(page.note) == pending.bodyFp) {
        record.ownedBodyFp = pending.bodyFp;
        record.ownedDigestsFp = pending.digestsFp;
        record.ownedEvidenceFp = pending.evidenceFp;
        record.evidenceReferences = pending.evidenceReferences;
        record.organizerInputFp = pending.organizerInputFp;
        record.mtime = pageMtime(diaryDir, page);
    }
    record.pendingWrite.reset();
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
    if (noteName[4] != '-' || noteName[7] != '-' || noteName[10] != ' ' || noteName[13] != '-' || noteName[16] != '-' ||
        month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
        second < 0 || second > 59) {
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

AString bodyFingerprint(AStringView note) { return fingerprintHex(fnv1a(note.bytes())); }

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
    util::publishFile(path, AJson::toString(aui::to_json(state)));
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

BootstrapResult bootstrap(Diary& diary, const APath& diaryDir, bool dryRun) {
    State state;
    for (const auto& entry : diary.list()) {
        state.scanned << entry.fileStemOrId();
    }
    for (const auto& page : diary.pages().list()) {
        state.pages[foldSpelling(page.title)] =
            State::Page { .title = page.title, .mtime = pageMtime(diaryDir, page), .newEntries = 0, .lastListed = 0 };
    }
    if (!dryRun) {
        saveState(diaryDir, state);
    }
    return BootstrapResult {
        .entriesScanned = static_cast<int>(state.scanned.size()), .pagesTracked = static_cast<int>(state.pages.size())
    };
}

DumpTail takeDumpTail(Diary& diary) {
    const auto diaryDir = diary.directory();
    auto state = readState(diaryDir);
    if (state.pending.empty()) {
        return {};
    }
    DumpTail tail { .prompt = renderListTail(state.pending), .listedTitles = state.pending.listedTitles() };
    const maintenance_log::Session session { .trigger = "dump" };
    maintenance_log::log(
        session,
        "pages.list_delivered",
        { .grownTitles = state.pending.grownTitles(), .candidatesTitles = state.pending.candidateNames() });
    state.pending = {};
    saveState(diaryDir, state);
    return tail;
}

AString renderListTail(const PendingList& list) {
    AString grown;
    for (const auto& page : list.grown) {
        grown += "- [[{}]] — {} новых записей с момента последней записи страницы\n"_format(page.title, page.newEntries);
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
    tail.replaceAll("${CANDIDATES}", candidates.empty() ? "- (нет)" : AString(util::trimAscii(AStringView(candidates))));
    return tail;
}

AFuture<PassResult> runPass(PassOptions options, Diary& diary) {
    // a run without a client must be refused before anything happens, as the pyramid build does
    if (!options.openAI && !options.dryRun) {
        throw AException("pages-pass: no LLM client");
    }
    PassResult result;
    const auto now = options.now.valueOr(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    const maintenance_log::Session fallbackSession { .trigger = "pages-pass" };
    const auto& session = options.session ? *options.session : fallbackSession;
    const auto startedAt = std::chrono::steady_clock::now();
    const auto journalSeconds = [&] {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - startedAt).count();
    };

    auto state = readState(options.diaryDir);
    auto rows = snapshotEntries(diary);
    const auto pages = diary.pages().list();
    auto folds = pageFoldsOf(pages);
    const PageResolver resolver(pages);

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
    // page records filed under anything but a page's own title fold are orphans: dropped on load, the journal
    // says how many (the state is a rebuildable cache)
    const auto orphans = dropOrphanPageRecords(state, pages);
    if (orphans > 0) {
        maintenance_log::log(session, "pages.state_pruned", { .orphansDropped = orphans });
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
    ASet<AString> failedExtractions;   // note names that ended the pass without an extraction
    const auto abortAfter = options.abortAfter > 0 ? options.abortAfter : MAX_CONSECUTIVE_FAILURES;
    const auto guardTriggered = [&] { return consecutiveFailures >= abortAfter; };

    const auto extractPrompt = [&](const EntryRow& row) {
        return "### запись {}\n\n{}"_format(
            row.noteName, truncateCodepoints(util::trimAscii(AStringView(row.body)), EXTRACT_BODY_CODEPOINTS));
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
            batch << InFlight {
                .future = chatOnce(options, prompts().entityExtract, extractPrompt(*row), EXTRACTION_MAX_TOKENS),
                .row = row,
                .prompt = extractPrompt(*row)
            };
            ++next;
        }
        for (const auto& flight : batch) {
            auto answer = co_await flight.future;
            ++result.requests;
            if (answer.failed) {
                ++consecutiveFailures;
                // transport failure: no answer arrived, so the repeated request can differ — the one case a
                // failed extraction is retried. A complete answer that does not parse is never asked again: the
                // same prompt at temperature 0 returns the same bytes back (a real night paid two requests per
                // entry cut at the old 300-token cap, every night, and could never succeed).
                // Alex2772 (13 Dec 2026): the retry moved here from the unparsable branch, which gave it away
                // for nothing.
                auto retry = co_await chatOnce(options, prompts().entityExtract, flight.prompt, EXTRACTION_MAX_TOKENS);
                ++result.requests;
                if (retry.failed) {
                    ++consecutiveFailures;
                    failedExtractions << flight.row->noteName;
                    continue;
                }
                answer = std::move(retry);
            }
            auto items = parseEntities(answer.content);
            if (!items) {
                // a poison entry: remembered with a failure count and retried on a later pass, given up after
                // ENTRY_GIVE_UP_AFTER failed passes — it must not keep the sleep from ending. Not asked again
                // within this pass: temperature 0 reproduces the answer byte for byte.
                const auto failures = ++state.entryFailures[flight.row->noteName];
                failedExtractions << flight.row->noteName;
                if (failures >= ENTRY_GIVE_UP_AFTER) {
                    ++result.entriesGivenUp;
                    ALogger::warn(LOG_TAG)
                        << "{}: extraction given up after {} failed passes"_format(flight.row->noteName, failures);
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
        maintenance_log::log(
            session,
            "maintenance.error",
            { .stage = "pages.pass",
              .what = "{} requests failed in a row (--abort-after {})"_format(consecutiveFailures, abortAfter) });
    }

    // -------- the extraction's bill: what failed this pass, so that a supervisor never reads `done` as
    // "everything extracted". The entries left for the next pass are counted at the end, where the scanned set
    // is complete.
    result.extractionFailures = static_cast<int>(failedExtractions.size());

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
        for (const auto& target : linkTargets(row->body)) {
            if (auto it = folds.find(foldSpelling(target)); it != folds.end()) {
                countedFor << it->second;
            }
        }
        if (auto items = itemsByNote.find(row->noteName); items != itemsByNote.end()) {
            for (const auto& item : items->second) {
                FoldedItem folded {
                    .folded = foldSpelling(item.name), .name = SpellingCount { .original = item.name, .count = 1 }
                };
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
                if (matched.empty() && resolver.ambiguous(item.name)) {
                    continue;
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

    // -------- page creation: unmatched names that PAGE_ENTRIES_MIN or more entries mention and that no page
    // covers. In organizer mode these groups stay queued until an overview has been validated.
    AVector<std::pair<AString, AString>> creations;   // (folded key, display title)
    for (auto& [folded, group] : state.names) {
        if (static_cast<int>(group.entries.size()) >= PAGE_ENTRIES_MIN) {
            creations << std::pair { folded, displaySpelling(group) };
        }
    }
    std::sort(creations.begin(), creations.end(), [&](const auto& a, const auto& b) {
        if (options.draftWithOrganizer && state.names.at(a.first).lastDraftAttempt != state.names.at(b.first).lastDraftAttempt) {
            return state.names.at(a.first).lastDraftAttempt < state.names.at(b.first).lastDraftAttempt;
        }
        const auto entriesOf = [&](const AString& key) {
            return state.names.contains(key) ? state.names.at(key).entries.size() : std::size_t { 0 };
        };
        if (entriesOf(a.first) != entriesOf(b.first)) {
            return entriesOf(a.first) > entriesOf(b.first);
        }
        return a.first < b.first;
    });

    // The local fallback renders the digest pyramid. The organizer reads originals on demand.
    page_view::Digests sources;
    if (!options.draftWithOrganizer) {
        const auto& pendingDigests = diary.memoryUpdates().pendingNoteNames;
        for (const auto& digest : Digests(Digests::Init { .diaryDir = options.diaryDir }).list()) {
            sources.digests << page_view::Source { .note = digest.fileName, .level = digest.level,
                .text = pendingDigests.contains(digest.fileName) ? AString() : digest.text,
                .revision = digest.appliedUpdates.join(" ") };
        }
        for (auto& row : rows) {
            if (!row.memoryUpdate) {
                sources.entries << page_view::Source { .note = row.noteName, .level = 0, .text = std::move(row.body) };
            }
        }
    }

    if (options.draftWithOrganizer && !creations.empty()) {
        saveState(options.diaryDir, state);
    }
    const auto draftDeadline = std::chrono::steady_clock::now() + 10min;
    int created = 0;
    for (const auto& [folded, title] : creations) {
        if (created >= static_cast<int>(MAX_PAGES_PER_PASS)) {
            break;   // the rest wait for the next sleep
        }
        // the record is filed under the fold of the page's own title — the key every other path (the growth
        // counting, the refresh) looks records up by — which may differ from the group key: the model may name
        // the entity with a spelling whose fold never becomes the title (a real run: a single capital letter
        // foldCodepoint cannot lowercase, while the entries' most frequent spelling won the title).
        const auto titleFold = foldSpelling(title);
        if (!state.names.contains(folded)) {
            continue;   // the group dissolved: a page created above claimed one of its spellings
        }
        if (resolver.ambiguous(title) || resolver.hasQualifiedName(title)) {
            continue;
        }
        if (folds.contains(folded) || folds.contains(titleFold)) {
            state.names.erase(folded);
            continue;   // resolved while we were working (a page appeared)
        }
        const auto& group = state.names.at(folded);

        // aliases: the group's other spellings that are long enough, unclaimed and not contested by another
        // unmatched group — the model-given spelling among them, so it stays as data (the alias resolves it
        // to this page from the next pass on)
        AStringVector aliases;
        for (const auto& spelling : group.spellings) {
            const auto spellingFold = foldSpelling(spelling);
            const bool claimedByOtherGroup =
                spellingFold != folded && (folds.contains(spellingFold) || state.names.contains(spellingFold));
            if (spellingFold == titleFold || codepointLength(spelling) < MIN_ALIAS_CODEPOINTS || claimedByOtherGroup) {
                continue;   // the title itself, too short, claimed by another page, or another group's name
            }
            aliases << spelling;
        }

        const page_view::Subject subject { .title = title, .aliases = aliases };
        AString body;
        if (options.draftWithOrganizer) {
            if (std::chrono::steady_clock::now() >= draftDeadline) {
                ++result.draftsPending;
                break;
            }
            const auto file = Diary::sanitizeFileName(title);
            if (file.empty() || resolver.resolve(file) || resolver.ambiguous(file)) {
                continue;
            }
            // The assignment is deliberately conservative. An extracted synonym on its
            // own is only a search hint, never proof that two subjects coincide.
            AStringVector notes(group.entries.begin(), group.entries.end());
            std::ranges::sort(notes, std::greater {});
            state.names.at(folded).lastDraftAttempt = now;
            auto draft = co_await diary_organizer::run(diary, diary_organizer::Options {
                .openAI = options.openAI, .session = session, .entries = std::move(notes),
                .candidate = Pages::Page { .title = title, .fileName = file, .revision = "new" },
            });
            result.requests += draft.requests;
            if (draft.draft.empty()) {
                ++result.draftsPending;
                if (draft.stoppedBy == "model-error" || draft.stoppedBy == "time-budget") {
                    break;
                }
                continue;
            }
            body = std::move(draft.draft);
            // Keep only aliases explicitly attested as labels of this subject.
            aliases.erase(std::remove_if(aliases.begin(), aliases.end(), [&](const auto& alias) {
                const auto link = "[[{}|{}]]"_format(title, alias);
                return std::ranges::none_of(group.entries, [&](const auto& note) {
                    const auto* entry = diary.entryByNoteName(note);
                    return entry && entry->freeformBody.contains(link);
                });
            }), aliases.end());
        } else {
            body = page_view::build(subject, pages, sources);
        }
        if (body.empty()) {
            maintenance_log::log(session, "page.write_rejected", { .reason = "page-without-overview", .title = title });
            continue;
        }

        Pages::Page page { .title = title, .aliases = std::move(aliases), .note = normalizedNote(body) };
        if (Pages::bodySize(page.note) > Pages::MAX_BODY_CODEPOINTS) {
            maintenance_log::log(session, "page.write_rejected", { .reason = "page-body-too-large", .title = title });
            continue;
        }
        // the harness writes a page only at creation, and only where no page stands: the title was resolved as
        // unmatched above, so a hand-edited page file stays byte-identical
        if (options.draftWithOrganizer) {
            const auto current = diary.pages().list();
            const PageResolver latest(current);
            if (latest.resolve(title) || latest.ambiguous(title) || latest.hasQualifiedName(title)) {
                continue;
            }
        }
        diary.pages().create(page);
        ++created;
        ++result.pagesCreated;
        result.createdTitles << page.title;
        maintenance_log::log(
            session,
            "page.written",
            { .title = page.title, .created = true, .entriesLinked = util::countEntryLinks(diary, page.note) });
        ALogger::info(LOG_TAG) << "page \"{}\" created from {} entr{}"_format(
            page.title, group.entries.size(), group.entries.size() == 1 ? "y" : "ies");

        // the new page claims its title and aliases: names that fold onto them resolve from now on. The
        // ownership record rides along, filed under the title's fold. The ownership fingerprints ride along
        // too: this body was written by the harness (the nightly refresh may rebuild it when the digests
        // naming the subject change), and the digest set it was built from is the rebuild trigger.
        state.pages[titleFold] = State::Page {
            .title = page.title,
            .mtime = pageMtime(options.diaryDir, page),
            .newEntries = 0,
            .lastListed = 0,
            .ownedBodyFp = ownedBodyFingerprint(options.diaryDir, page),
            .ownedDigestsFp = digestSetFingerprint(subject, sources.digests)
        };
        folds.emplace(folded, titleFold);
        for (const auto& alias : page.aliases) {
            folds.emplace(foldSpelling(alias), titleFold);
        }
        state.names.erase(folded);
        dissolveResolvedNames(state, folds, page.title);
        if (options.draftWithOrganizer) {
            saveState(options.diaryDir, state);
        }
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
            // a name under the threshold is a candidate; names at or over it got their pages above
            if (static_cast<int>(group.entries.size()) < PAGE_ENTRIES_MIN) {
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
                    const auto rowIt = std::find_if(rows.begin(), rows.end(), [&](const EntryRow& row) {
                        return row.noteName == entry;
                    });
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
        maintenance_log::log(
            session, "pages.list_enqueued", { .grownTitles = result.grownTitles, .candidatesTitles = result.candidatesTitles });
    }

    // the entries left for the next pass: the extraction failed (transport or unparsable) or the failure guard
    // stopped the pass before the entry was attempted; the given-up ones are scanned and are not left.
    std::size_t left = 0;
    for (const auto* row : todo) {
        if (!state.scanned.contains(row->noteName)) {
            ++left;
        }
    }
    result.entriesLeft = static_cast<int>(left);

    saveState(options.diaryDir, state);

    maintenance_log::log(
        session,
        "pages.pass",
        { .entriesScanned = result.entriesScanned,
          .extractionFailures = result.extractionFailures,
          .entriesLeft = result.entriesLeft,
          .entriesGivenUp = result.entriesGivenUp,
          .createdTitles = result.createdTitles,
          .grownTitles = result.grownTitles,
          .candidatesTitles = result.candidatesTitles,
          .seconds = journalSeconds() });

    co_return result;
}

AFuture<RefreshResult> refreshPages(RefreshOptions options, Diary& diary) {
    RefreshResult result;
    const maintenance_log::Session fallbackSession { .trigger = "pages-rebuild" };
    const auto& session = options.session ? *options.session : fallbackSession;

    auto state = readState(options.diaryDir);
    auto pages = diary.pages().list();

    // page records filed under anything but a page's own title fold are orphans (a phantom a previous refresh
    // minted by looking, or a record from an older shape of this code): dropped on load, the journal says how
    // many — the state is a rebuildable cache
    const auto orphans = dropOrphanPageRecords(state, pages);
    if (orphans > 0) {
        maintenance_log::log(session, "pages.state_pruned", { .orphansDropped = orphans });
    }

    // The page draws from the current digest and entry views. Its links follow the names on disk.
    page_view::Digests sources;
    const auto& updates = diary.memoryUpdates();
    for (const auto& digest : Digests(Digests::Init { .diaryDir = options.diaryDir }).list()) {
        sources.digests << page_view::Source { .note = digest.fileName, .level = digest.level,
            .text = updates.pendingNoteNames.contains(digest.fileName) ? AString() : digest.text,
            .revision = digest.appliedUpdates.join(" "),
            .links = digest.links };
    }
    for (const auto& entry : diary.list()) {
        if (!page_tools::isMemoryUpdate(entry) && !updates.entryAnchors.contains(entry.id)) {
            sources.entries << page_view::Source { .note = entry.fileStemOrId(), .level = 0, .text = entry.freeformBody };
        }
    }
    std::ranges::sort(sources.entries, std::less {}, &page_view::Source::note);

    AVector<AString> foldedDigests;
    foldedDigests.reserve(sources.digests.size());
    for (const auto& digest : sources.digests) {
        foldedDigests << page_view::foldName(digest.text);
    }
    AOptional<page_evidence::Index> evidenceIndex;
    AString evidencePrompt;
    if (options.openAI) {
        evidencePrompt = prompts().pageEvidence;
        evidenceIndex.emplace(sources);
        std::ranges::stable_sort(pages, [&](const Pages::Page& a, const Pages::Page& b) {
            const auto time = [&](const Pages::Page& page) {
                const auto it = state.pages.find(foldSpelling(page.title));
                return it == state.pages.end() ? std::int64_t {} : it->second.mtime;
            };
            return time(a) < time(b);
        });
    }

    for (const auto& page : pages) {
        const auto folded = foldSpelling(page.title);
        const bool named = std::any_of(options.titles.begin(), options.titles.end(), [&](const AString& t) {
            if (foldSpelling(t) == folded) {
                return true;
            }
            return std::any_of(page.aliases.begin(), page.aliases.end(), [&](const AString& alias) {
                return foldSpelling(alias) == foldSpelling(t);
            });
        });
        if (!named && !options.all) {
            continue;
        }
        ++result.considered;

        // the ownership record is compared against the note as it is on disk, not the whole file: a property she
        // added by hand must not fence the page off from the refresh
        const auto file = options.diaryDir / "pages" / "{}.md"_format(page.fileName);
        if (!file.isRegularFileExists()) {
            continue;   // gone between the listing and the refresh
        }
        const auto onDisk = Pages::parseFile(
            file.filenameWithoutExtension(), AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(file))));
        // the record is looked up, never minted by looking: a page without one counts as hand-made and leaves
        // no record behind (a phantom record a previous refresh minted made the page hand-made forever)
        const auto recordIt = state.pages.find(folded);
        const auto currentFp = bodyFingerprint(onDisk.note);
        if (recordIt != state.pages.end()) {
            recoverPageWrite(options.diaryDir, onDisk, recordIt->second);
        }

        const bool handMade = recordIt == state.pages.end() || recordIt->second.ownedBodyFp.empty();
        const bool handEdited = !handMade && currentFp != recordIt->second.ownedBodyFp;
        if ((handMade || handEdited) && !(options.force && named)) {
            maintenance_log::log(
                session, "page.rebuild", { .reason = handMade ? AString("hand-made") : AString("hand-edited"), .title = page.title });
            continue;
        }
        auto& record = recordIt == state.pages.end() ? state.pages[folded] : recordIt->second;

        const page_view::Subject subject { .title = onDisk.title, .aliases = onDisk.aliases };
        const auto digestFp = digestSetFingerprint(subject, sources.digests, foldedDigests);
        const auto digestChanged = record.ownedDigestsFp.empty() || digestFp != record.ownedDigestsFp;
        const auto missingOverview = onDisk.note.trim().startsWith("## See also\n");
        if (!evidenceIndex && !options.force && !digestChanged && !missingOverview) {
            maintenance_log::log(session, "page.rebuild", { .reason = AString("digest-set-unchanged"), .title = page.title });
            continue;
        }

        EvidenceInput evidence;
        AString evidenceFp;
        AString references;
        page_view::Overview overview;
        if (evidenceIndex) {
            constexpr auto OVERVIEW_BUDGET = page_view::PAGE_VIEW_BODY_CODEPOINTS - EVIDENCE_BODY_BUDGET;
            // Evidence selection must see the lower-layer passages that are still missing from the upper overview.
            overview = page_view::overview(subject, sources, OVERVIEW_BUDGET, foldedDigests, false);
            auto modelPage = onDisk;
            modelPage.note = overview.body;
            references = record.ownedEvidenceFp.empty() || options.force
                           ? evidenceReferenceLinks(onDisk.note)
                           : record.evidenceReferences;
            evidence = evidenceInput(modelPage,
                                     evidenceIndex->select(modelPage, pages, references + overview.body),
                                     evidencePrompt);
            evidenceFp = bodyFingerprint(evidencePrompt + "\n" + evidence.json);
            if (!options.force && !digestChanged && !missingOverview && evidenceFp == record.ownedEvidenceFp) {
                maintenance_log::log(session, "page.rebuild", { .reason = AString("evidence-unchanged"), .title = page.title });
                continue;
            }
        }

        const AString reason = missingOverview ? "missing-overview" : digestChanged ? "digest-set-changed"
                                                                                    : "evidence-changed";
        if (!options.apply) {
            ++result.wouldRebuild;
            maintenance_log::log(session, "page.rebuild", { .reason = reason, .title = page.title, .applied = false });
            continue;
        }

        AString body;
        if (!evidence.passages.empty()) {
            constexpr int EVIDENCE_FAILURE_LIMIT = 3;
            if (result.evidenceRequests >= EVIDENCE_REQUEST_LIMIT || result.evidenceFailures >= EVIDENCE_FAILURE_LIMIT) {
                ++result.evidenceDeferred;
                maintenance_log::log(session, "page.rebuild", { .reason = AString("evidence-budget"), .title = page.title });
                continue;
            }
            ++result.evidenceRequests;
            const auto picks = co_await chooseEvidence(options.openAI, evidencePrompt,
                                                       std::move(evidence.json), evidence.passages.size());
            const auto details = picks ? renderEvidence(options.diaryDir, evidence.passages, *picks)
                                       : AOptional<AString> {};
            if (!details) {
                ++result.evidenceFailures;
                maintenance_log::log(session, "page.rebuild", { .reason = AString("evidence-rejected"), .title = page.title });
                continue;
            }
            if (!details->empty()) {
                overview.body += *details;
                body = page_view::buildWithOverview(subject, pages, sources, std::move(overview));
            }
        }
        if (body.empty()) {
            body = page_view::build(subject, pages, sources);
        }
        if (body.empty()) {
            maintenance_log::log(session, "page.rebuild", { .reason = "page-without-overview", .title = page.title });
            continue;
        }
        body = AString(body.trim());
        const auto nextFp = bodyFingerprint(body);
        record.title = onDisk.title;
        if (nextFp != currentFp) {
            record.pendingWrite = State::Page::PendingWrite { .bodyFp = nextFp,
                                                             .digestsFp = digestFp,
                                                             .evidenceFp = evidenceFp,
                                                             .evidenceReferences = references };
            saveState(options.diaryDir, state);
            const auto written = diary.pages().writeBody(onDisk, body, false);
            if (written == Pages::WriteBodyResult::STALE || written == Pages::WriteBodyResult::TOO_LARGE) {
                record.pendingWrite.reset();
                maintenance_log::log(session, "page.rebuild", { .reason = written == Pages::WriteBodyResult::STALE
                    ? AString("stale-revision") : AString("page-body-too-large"), .title = page.title });
                continue;
            }
            record.pendingWrite.reset();
            record.organizerInputFp.clear();
            record.mtime = pageMtime(options.diaryDir, onDisk);
            ++result.rebuilt;
            result.rebuiltTitles << onDisk.title;
            maintenance_log::log(
                session,
                "page.rebuilt",
                { .title = onDisk.title,
                  .bodyBefore = static_cast<int>(page_tools::lengthInCodepoints(onDisk.note)),
                  .bodyAfter = static_cast<int>(page_tools::lengthInCodepoints(body)) });
            ALogger::info(LOG_TAG) << "page \"{}\" rebuilt from the diary"_format(onDisk.title);
        }
        record.ownedBodyFp = nextFp;
        record.ownedDigestsFp = digestFp;
        record.ownedEvidenceFp = evidenceFp;
        record.evidenceReferences = references;
    }

    if (options.apply) {
        saveState(options.diaryDir, state);
    }

    co_return result;
}

AOptional<AString> appendOrganizerEvidence(const APath& diaryDir,
                                          const Pages::Page& page,
                                          const AVector<page_evidence::Passage>& passages) {
    if (passages.empty()) {
        return page.note;
    }
    AVector<std::size_t> picks;
    for (std::size_t i = 0; i < passages.size(); ++i) {
        picks << i;
    }
    const auto rendered = renderEvidence(diaryDir, passages, picks);
    if (!rendered || rendered->empty()) {
        return {};
    }
    const auto note = AStringView(page.note);
    const auto details = note.find(page_sections::DETAILS);
    const auto footer = note.find("\n## See also\n");
    const bool hasDetails = details != AStringView::NPOS && (details == 0 || note[details - 1] == '\n');
    const auto insertion = hasDetails
        ? note.find("\n## ", details + page_sections::DETAILS.size() - 1)
        : footer;
    const auto addition = hasDetails ? AStringView(*rendered).substr(1 + page_sections::DETAILS.size())
                                    : AStringView(*rendered);
    const auto priorDetails = hasDetails ? note.substr(details, insertion == AStringView::NPOS
        ? AStringView::NPOS : insertion - details) : AStringView {};
    if (page_tools::lengthInCodepoints(priorDetails) + page_tools::lengthInCodepoints(addition) + 1 > EVIDENCE_BODY_BUDGET) {
        return {};
    }
    AString body(note.substr(0, insertion).trimRight('\n'));
    body += '\n';
    body += addition;
    if (insertion != AStringView::NPOS) {
        body += note.substr(insertion);
    }
    const auto overviewEnd = body.find("\n## See also\n");
    if (Pages::bodySize(body) > Pages::MAX_BODY_CODEPOINTS ||
        page_tools::lengthInCodepoints(AStringView(body).substr(0, overviewEnd)) > page_view::PAGE_VIEW_BODY_CODEPOINTS) {
        return {};
    }
    return AString(body.trim());
}

Pages::WriteBodyResult publishOrganizerPage(Diary& diary,
                                          const Pages::Page& page,
                                          AStringView body,
                                          AStringView inputFingerprint) {
    const auto diaryDir = diary.directory();
    auto state = readState(diaryDir);
    const auto position = state.pages.find(foldSpelling(page.title));
    if (position == state.pages.end()) {
        return Pages::WriteBodyResult::STALE;
    }
    auto& record = position->second;
    recoverPageWrite(diaryDir, page, record);
    if (record.ownedBodyFp != bodyFingerprint(page.note)) {
        return Pages::WriteBodyResult::STALE;
    }

    const auto fingerprint = bodyFingerprint(body);
    const auto nextInput = inputFingerprint.empty() ? record.organizerInputFp : AString(inputFingerprint);
    if (fingerprint != record.ownedBodyFp) {
        record.pendingWrite = State::Page::PendingWrite { .bodyFp = fingerprint,
                                                         .digestsFp = record.ownedDigestsFp,
                                                         .evidenceFp = record.ownedEvidenceFp,
                                                         .evidenceReferences = record.evidenceReferences,
                                                         .organizerInputFp = nextInput };
        saveState(diaryDir, state);
    }
    const auto result = diary.pages().writeBody(page, body, false);
    record.pendingWrite.reset();
    if (result == Pages::WriteBodyResult::WRITTEN || result == Pages::WriteBodyResult::UNCHANGED) {
        record.organizerInputFp = nextInput;
        record.ownedBodyFp = fingerprint;
        record.mtime = pageMtime(diaryDir, page);
    }
    saveState(diaryDir, state);
    return result;
}

}   // namespace page_lifecycle
