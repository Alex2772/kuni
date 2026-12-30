#include "Diary.h"

#include "AppBase.h"

#include <array>
#include <cstdint>

#include "AUI/Common/AMap.h"
#include "AUI/Common/ASet.h"
#include "AUI/IO/AFileInputStream.h"
#include "AUI/IO/AFileOutputStream.h"
#include "AUI/Logging/ALogger.h"
#include "AUI/Thread/AThreadPool.h"
#include "AUI/Util/kAUI.h"
#include "IOpenAIChat.h"
#include "util/cosine_similarity.h"
#include "util/diary_piece.h"
#include "util/file_mtime.h"
#include "util/fold_case.h"
#include "util/frontmatter.h"
#include "util/page_sections.h"
#include "util/relatedness_key.h"
#include "util/stop_words.h"
#include "util/tokenize.h"
#include "util/visible_text.h"
#include "util/word_stems.h"

#include <range/v3/all.hpp>

#include "OpenAITools.h"
#include "prompts.h"
#include "AUI/Traits/parallel.h"

using namespace std::chrono_literals;

static constexpr auto LOG_TAG = "Diary";

namespace {

/**
 * @brief Computes a normalized lexical overlap score in [0, 1] between query and entry tokens.
 * @details
 * Uses Jaccard-like overlap biased towards the query: the fraction of query tokens that are
 * also present in the entry. This rewards entries that literally mention the keywords/names the
 * user asked about (e.g., "kiriko", "overwatch"), regardless of how the embedding model happened
 * to place them in vector space. With `inflection` (misc.search_inflection) a query token also
 * matches an entry token that begins with one of its stems and continues with a letter
 * (#util::wordStartsWithAStem, the rule the search passages share).
 */
double lexicalOverlap(const ASet<AString>& queryTokens, const ASet<AString>& entryTokens, bool inflection) {
    if (queryTokens.empty()) {
        return 0.0;
    }
    size_t matches = 0;
    for (const auto& token : queryTokens) {
        if (entryTokens.contains(token)) {
            ++matches;
        } else if (inflection) {
            for (const auto& entryToken : entryTokens) {
                if (util::wordStartsWithAStem(entryToken, token)) {
                    ++matches;
                    break;
                }
            }
        }
    }
    return double(matches) / double(queryTokens.size());
}

/**
 * @brief The ranking order of a query's results: the relatedness key quantised to three decimals (the listing
 *        prints two), then the diary_grep order for everything that prints equal - the note with the larger
 *        name (entries are named by their timestamp, so that is the newer note) first - deterministically,
 *        instead of whichever way the directory happened to be read.
 * @details
 * The embedding endpoint is not bit-reproducible: a vector embedded on one call and the vector it is stored as
 * differ in the last bits, which moves a note's relatedness at about 1e-7 — enough for the raw comparison to
 * swap two cards that print equal between two calls of the same instance. The bar of diaryMinRelatedness
 * compares the same keys (see #util::relatednessKey).
 */
constexpr auto queryRanking = [](const Diary::EntryExAndRelatedness& a, const Diary::EntryExAndRelatedness& b) {
    const auto aRank = util::relatednessKey(a.relatedness);
    const auto bRank = util::relatednessKey(b.relatedness);
    if (aRank != bRank) {
        return aRank > bRank;
    }
    return a.entry->fileStemOrId() > b.entry->fileStemOrId();
};

/**
 * @brief The words of a query that name something: its tokens without the stop words ({@link util::STOP_WORDS},
 *       the list shared with the page lifecycle's entity pass).
 */
ASet<AString> subjectTokens(AStringView query) {
    const auto all = util::tokenize(query);
    ASet<AString> subjects;
    for (const auto& token : all) {
        if (!util::STOP_WORDS.contains(util::foldCase(token))) {
            subjects << token;
        }
    }
    // a query made of stop words alone keeps them: without tokens there is no keyword boost at all
    return subjects.empty() ? all : subjects;
}

/**
 * characters that are trouble in file names on at least one of the platforms kuni runs on, or that Obsidian refuses
 * in a note name
 */
constexpr std::string_view FORBIDDEN_FILENAME_CHARS = "/\\:*?\"<>|#^[]";

constexpr std::size_t MAX_TITLE_LENGTH = 80;

/**
 * @brief How often {@link Diary::embedMissing} reports its progress: one line per this many entries, so a terminal
 *        is not flooded by a bulk re-embedding.
 */
constexpr std::size_t EMBEDDING_PROGRESS_STEP = 100;

/**
 * @brief Converts a day count since the epoch to a civil UTC date.
 */
constexpr std::array<int, 3> civilFromDays(std::int64_t z) noexcept {
    // Howard Hinnant's civil_from_days algorithm
    z += 719'468;
    const auto era = (z >= 0 ? z : z - 146'096) / 146'097;
    const auto doe = static_cast<std::uint64_t>(z - era * 146'097);   // [0, 146096]
    const auto yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const auto y = static_cast<std::int64_t>(yoe) + era * 400;
    const auto doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const auto mp = (5 * doy + 2) / 153;
    const auto d = doy - (153 * mp + 2) / 5 + 1;
    const auto m = mp + (mp < 10 ? 3 : -9);
    return { static_cast<int>(y + (m <= 2)), static_cast<int>(m), static_cast<int>(d) };
}

/**
 * @brief Formats the entry id as `YYYY-MM-DD HH-MM-SS` (UTC) when the id is unix seconds.
 */
AOptional<AString> timestampFromId(AStringView id) {
    if (id.empty() || id.size() > 11) {
        return std::nullopt;
    }
    for (char c : id) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
    }
    const auto seconds = AString(id).toLong();
    if (!seconds || *seconds < 0 || *seconds > 32503680000ll /* year 3000 */) {
        return std::nullopt;
    }
    const auto days = *seconds / 86400;
    const auto timeOfDay = std::size_t(*seconds % 86400);
    const auto [year, month, day] = civilFromDays(days);
    return "{:02}-{:02}-{:02} {:02}-{:02}-{:02}"_format(year, month, day, timeOfDay / 3600, (timeOfDay / 60) % 60,
                                                        timeOfDay % 60);
}

/**
 * @brief Whether the string is a legacy entry id: non-empty and all digits.
 * @details
 * Most legacy ids are unix seconds (up to 11 digits, what {@link timestampFromId} accepts), but a few are longer
 * (13 digits: some millisecond timestamp). They are legacy all the same: a new-format name
 * starts with a `YYYY-MM-DD HH-MM-SS` timestamp or a title, so no all-digit stem can belong to a new-format note.
 */
bool isAllDigits(AStringView s) {
    if (s.empty()) {
        return false;
    }
    for (char c : s) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

/**
 * @brief Quotes a frontmatter value when it is not a plain integer (YAML needs no quotes otherwise).
 */
AString quoteHeaderValue(AStringView value) {
    if (value.empty()) {
        return "\"\"";
    }
    for (char c : value) {
        if (c < '0' || c > '9') {
            AString quoted = "\"";
            for (char i : value) {
                quoted += i;
                if (i == '"') {
                    quoted += i;   // YAML escapes a quote by doubling it
                }
            }
            return quoted + "\"";
        }
    }
    return AString(value);
}

AString formatScore(float score) {
    auto s = AString("{:.4f}"_format(score));
    // at most 4 decimals: trim the trailing zeroes, 4.0300 -> 4.03, 0.0000 -> 0
    while (s.endsWith('0') && s.contains('.')) {
        s.pop_back();
    }
    if (s.endsWith('.')) {
        s.pop_back();
    }
    return s;
}

/**
 * @brief Parses one raw entry file into an extended entry: the tolerant reader.
 */

Diary::EntryEx parseEntry(Diary::Entry&& entry) {
    const AString text = entry.text.trim('\n');
    Diary::EntryEx result {
        .id = entry.id,
        .fileName = std::move(entry.id),
    };
    // the header's id is the identity when present; otherwise the identity is the file stem (set above).
    auto fm = util::findFrontmatter(std::string_view(text));
    if (!fm) {
        result.freeformBody = text;
        return result;
    }

    // legacy format: a one-line JSON header (embedding included) between the markers
    const auto firstLineEnd = fm->lines.find('\n');
    const auto firstLine = util::trimAscii(fm->lines.substr(0, std::min(firstLineEnd, fm->lines.size())));
    if (firstLine.starts_with('{')) {
        try {
            result.metadata = aui::from_json<Diary::EntryEx::Metadata>(AJson::fromString(AString(util::trimAscii(fm->lines))));
            result.freeformBody = AString(fm->body);
            return result;
        } catch (const AException& e) {
            ALogger::err("Diary") << "parse can't parse " << result.fileName << ": " << e;
            result.freeformBody = text;
            return result;
        }
    }

    result.freeformBody = AString(fm->body);
    bool inUsersList = false;
    std::size_t pos = 0;
    while (pos < fm->lines.size()) {
        auto eol = fm->lines.find('\n', pos);
        auto line = util::stripCarriageReturn(fm->lines.substr(pos, std::min(eol, fm->lines.size()) - pos));
        auto colon = line.find(':');
        bool consumedAsUsersItem = false;
        if (colon == std::string_view::npos) {
            if (inUsersList) {
                // a block-form item of the users list (`  - 123`)
                if (auto item = util::blockListItem(line)) {
                    if (auto id = util::parseFrontmatterInt(*item)) {
                        result.users << *id;
                        consumedAsUsersItem = true;
                    }
                }
                if (!consumedAsUsersItem) {
                    inUsersList = false;
                }
            }
            if (!consumedAsUsersItem) {
                // not a property: preserve the raw line
                result.extraFrontmatter << AString(line);
            }
        } else {
            auto key = util::unquote(util::trimAscii(line.substr(0, colon)));
            auto value = util::trimAscii(line.substr(colon + 1));
            if (key != "users") {
                inUsersList = false;
            }
            if (key == "id") {
                if (!value.empty()) {
                    result.id = AString(util::unquote(value));
                }
            } else if (key == "score") {
                if (auto parsed = AString(value).toFloat()) {
                    result.metadata.score = *parsed;
                }
            } else if (key == "confidence") {
                if (auto parsed = AString(value).toFloat()) {
                    result.metadata.confidence = *parsed;
                }
            } else if (key == "lastUsed") {
                result.metadata.lastUsed = AString(util::unquote(value));
            } else if (key == "usageCount") {
                if (auto parsed = AString(value).toInt()) {
                    result.metadata.usageCount = *parsed;
                }
            } else if (key == "users") {
                if (!value.empty()) {
                    inUsersList = false;
                    // flow form: `users: [1, 2]` or a single value (Obsidian may collapse the list)
                    auto flow = util::trimAscii(value);
                    if (!flow.empty() && flow.front() == '[' && flow.back() == ']') {
                        flow = flow.substr(1, flow.size() - 2);
                    }
                    for (const auto& item : AString(flow).split(',')) {
                        if (auto id = util::parseFrontmatterInt(std::string_view(item.bytes()))) {
                            result.users << *id;
                        }
                    }
                } else {
                    // block form: the items (`  - 123`) are consumed on the following lines
                    inUsersList = true;
                }
            } else {
                // a property Kuni cannot interpret (the user's tags, aliases, ...): preserve the raw line
                result.extraFrontmatter << AString(line);
            }
        }
        if (eol == std::string_view::npos) {
            break;
        }
        pos = eol + 1;
    }
    return result;
}

}   // namespace

Diary::Diary(Init init)
  : mInit(std::move(init))
  , mEmbeddingStore(mInit.diaryDir / ".kuni" / "embeddings")
  , mPages({ .diaryDir = mInit.diaryDir,
             // a page write changes the links of the vault (the pages' notes are part of the all-notes link
             // index): the index built before the write answers for the pages as they were then. The lambda
             // dereferences the index on the first save, long after the construction has finished.
             .onSaved = [this] {
                 invalidateLinkIndex();
                 mPageClarifications.reset();
             },
             .noteForModel = [this](const Pages::Page& page) {
                 const auto& index = memoryUpdates();
                 auto note = page_sections::forRecall(page.note);
                 if (!index.pendingNoteNames.empty() || !index.entryAnchors.empty()) {
                     auto lines = note.split('\n');
                     lines.erase(std::remove_if(lines.begin(), lines.end(), [&](const AString& line) {
                         const auto at = line.rfind(" ([[");
                         if (at == AString::NPOS || !line.endsWith("]])")) {
                             return false;
                         }
                         const auto source = AString(line.substr(at + 4, line.size() - at - 7));
                         if (index.pendingNoteNames.contains(source)) {
                             return true;
                         }
                         const auto entry = index.entryAnchors.empty() ? nullptr : entryByNoteName(source);
                         return entry && index.entryAnchors.contains(entry->id);
                     }), lines.end());
                     note = lines.join("\n");
                 }
                 if (const auto id = page.id()) {
                     AVector<memory_update::Update> replacements;
                     for (const auto& update : updatesForSubject(*id)) {
                         if (!update.supplements) {
                             replacements << update;
                         }
                     }
                     if (!replacements.empty()) {
                         note = memory_update::apply(note, replacements);
                     }
                     if (auto it = index.pages.find(*id); it != index.pages.end()) {
                         note = memory_updates::render(it->second) + "\n" + note;
                     }
                 }
                 return note;
             } })
  , mDigests({ .diaryDir = mInit.diaryDir }) {
    ALOG_TRACE(LOG_TAG) << "Diary::Diary: " << mInit.diaryDir;
    mInit.diaryDir.makeDirs();
    ensureObsidianFriendly(mInit.diaryDir);
}

void Diary::ensureObsidianFriendly(const APath& diaryDir) {
    auto appJson = diaryDir / ".obsidian" / "app.json";
    if (appJson.isRegularFileExists()) {
        return;
    }
    appJson.parent().makeDirs();
    // hides the frontmatter properties block in notes: a diary entry is mostly body, the header is for the machine
    AFileOutputStream(appJson) << AString(R"({"propertiesInDocument": "hidden"})");
}

AVector<Diary::Entry> Diary::read(const APath& diaryDir) {
    ALOG_TRACE(LOG_TAG) << "Diary::read: " << diaryDir;
    diaryDir.makeDirs();
    auto listing = diaryDir.listDir();
    return listing
        | ranges::views::filter([](const APath& path) {
            if (!path.isRegularFileExists()) {
                return false;
            }
            if (path.extension() != "md") {
                return false;
            }
            return true;
          })
        | ranges::view::transform([](const APath& path) {
              return Entry{ .id = path.filenameWithoutExtension(), .text = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(path))) };
          })
        | ranges::to_vector;
}

Diary::NameIndex Diary::buildNameIndex(const std::list<EntryEx>& listing) {
    NameIndex index;
    for (const auto& entry : listing) {
        const auto name = entry.fileStemOrId();
        // first wins on a duplicated name, the way the linear scan answered
        index.byExactName.emplace(name, &entry);
        index.byFoldedName.emplace(foldedNoteName(name), &entry);
    }
    return index;
}

Diary::SubjectUpdates Diary::buildSubjectUpdates(const std::list<EntryEx>& listing) {
    AVector<std::pair<std::int64_t, memory_update::Update>> dated;
    for (const auto& entry : listing) {
        for (const auto& property : entry.extraFrontmatter) {
            auto correction = memory_update::fromProperty(property);
            if (correction && entry.users.size() == 1 && entry.users.front() == correction->pageId) {
                dated.emplace_back(entry.id.toLong().valueOr(0), std::move(*correction));
            }
        }
    }
    std::stable_sort(dated.begin(), dated.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    SubjectUpdates result;
    for (auto& [date, correction] : dated) {
        result[correction.pageId] << std::move(correction);
    }
    return result;
}

const AVector<memory_update::Update>& Diary::updatesForSubject(std::int64_t pageId) const {
    static const AVector<memory_update::Update> empty;
    const auto& index = *mSubjectUpdates;
    const auto found = index.find(pageId);
    return found == index.end() ? empty : found->second;
}

AString Diary::digestTextForModel(const Digests::Digest& digest) const {
    const auto& updates = memoryUpdates().digests;
    const auto it = updates.find(digest.id);
    if (it == updates.end()) {
        return digest.text;
    }
    const auto cited = memory_updates::render(it->second);
    if (memory_updates::pending(digest, it->second)) {
        return "Digest {} awaits rebuild.\n{}"_format(digest.id, cited);
    }
    return cited.empty() ? digest.text : cited + "\n" + digest.text;
}

AString Diary::digestTitleForModel(const Digests::Digest& digest) const {
    const auto& updates = memoryUpdates().digests;
    const auto it = updates.find(digest.id);
    return it != updates.end() && memory_updates::pending(digest, it->second)
             ? AString("Awaiting rebuild") : digest.title;
}

AString Diary::entryTextForModel(const EntryEx& entry) const {
    auto text = entryTextForSearch(entry);
    if (auto recent = entryClarification(entry); !recent.empty()) {
        return recent + text;
    }
    return text;
}

AString Diary::entryClarification(const EntryEx& entry) const {
    const auto& index = *mPageClarifications;
    const auto found = index.find(entry.id);
    if (found == index.end() || memoryUpdates().entryAnchors.contains(entry.id)) {
        return {};
    }
    return found->second;
}

AString Diary::entryTextForSearch(const EntryEx& entry) const {
    const auto& direct = memoryUpdates().direct;
    const auto it = direct.find(entry.id);
    if (it == direct.end()) {
        return entry.freeformBody;
    }
    AVector<memory_update::Update> replacements;
    for (const auto& record : it->second) {
        if (!record.update.supplements) {
            replacements << record.update;
        }
    }
    return memory_updates::render(it->second) + "\n" + memory_update::apply(entry.freeformBody, replacements);
}

std::list<Diary::EntryEx> Diary::parseAndRead() {
    const auto startTime = std::chrono::high_resolution_clock::now();

    auto r = read(mInit.diaryDir);
    const auto entryCount = r.size();
    auto result = parse(std::move(r));

    const auto endTime = std::chrono::high_resolution_clock::now();
    const auto duration = std::chrono::duration_cast<std::chrono::duration<double /*, seconds */>>(endTime - startTime);
    ALOG_DEBUG(LOG_TAG) << "Loaded " << entryCount << " entry(ies), took " << "{:.2}s"_format(duration.count());
    return result;
}

void Diary::save(const Entry& entry) {
    ALOG_TRACE(LOG_TAG) << "Diary::save: " << entry.id;
    AFileOutputStream(pathTo(entry.id)) << entry.text;
}

void Diary::save(const EntryEx& entry) {
    const auto fileName = entry.fileName.empty() ? fileNameFor(entry.id, entry.freeformBody) : entry.fileName;
    ALOG_TRACE(LOG_TAG) << "Diary::save(EntryEx): " << entry.id << " -> " << fileName;
    if (entry.metadata.embedding.size() != 0) {
        // the embedding lives in the sidecar store, not in the note; the record knows the text the vector was
        // computed over, so a hand edit of the note invalidates it (EmbeddingStore::isCurrent)
        mEmbeddingStore.store(entry.id,
                              EmbeddingStore::Record {
                                .wholeText = entry.metadata.embedding,
                                .chunkEmbeddings = entry.metadata.chunkEmbeddings,
                                .inputFingerprint = EmbeddingStore::fingerprint(embeddingInput(entry.freeformBody)),
                              });
    }
    save(Entry {
        .id = fileName,
        .text = serializeEntry(entry),
    });
}

AFuture<AVector<Diary::EntryExAndRelatedness>> Diary::query(const std::valarray<double>& query, QueryOpts opts) {
    ALOG_TRACE(LOG_TAG) << "Diary::query";
    struct DiaryEntryExAndRelatednessF {
        std::list<EntryEx>::iterator entry;
        AFuture<double> relatedness;
    };

    AVector<DiaryEntryExAndRelatednessF> relatednesses;

    for (auto it = mCachedDiary->begin(); it != mCachedDiary->end(); ++it) {
        if (!opts.filter(*it)) {
            continue;
        }
        relatednesses << DiaryEntryExAndRelatednessF{
            .entry = it,
            .relatedness = entryIsRelated(query, *it, opts)
        };
    }
    for (const auto&[_, relatedness] : relatednesses) {
        co_await relatedness;
    }
    AVector<EntryExAndRelatedness> result = relatednesses | ranges::view::transform([](const auto& f) {
        return EntryExAndRelatedness{
            .entry = f.entry,
            .relatedness = *f.relatedness,
        };
    }) | ranges::to<AVector<EntryExAndRelatedness>>;
    auto maxEntryCountCappedIt = result.begin() + std::min(opts.maxEntryCount, result.size());
    ranges::partial_sort(result, maxEntryCountCappedIt, queryRanking);
    result.erase(maxEntryCountCappedIt, result.end());
    AUI_ASSERT(result.size() <= opts.maxEntryCount);
    // avoid returning results that equal to the query.
    // while (!result.empty()) {
    //     auto& [i, relevance] = result.front();
    //     if (relevance < 0.9999f) {
    //         break;
    //     }
    //     result.erase(result.begin());
    // }
    co_return result;
}

AFuture<AVector<Diary::EntryExAndRelatedness>> Diary::query(const AString& query, QueryOpts opts) {
    ALOG_TRACE(LOG_TAG) << "Diary::query(text): \"" << query << "\"";
    const auto queryEmbedding = co_await openAI()->embedding({ .config = config().embedding }, query);
    co_return co_await this->query(query, queryEmbedding, std::move(opts));
}

AFuture<AVector<Diary::EntryExAndRelatedness>> Diary::query(const AString& query,
                                                            const std::valarray<double>& queryEmbedding,
                                                            QueryOpts opts) {
    ALOG_TRACE(LOG_TAG) << "Diary::query(text + embedding): \"" << query << "\"";
    const auto queryTokens = subjectTokens(query);

    // over-fetch on the embedding pass so the lexical re-ranking below has enough candidates to
    // pick from - a semantically-close-but-unrelated entry might otherwise push out a lexically
    // exact match before we even get to re-rank.
    auto overFetchOpts = opts;
    overFetchOpts.maxEntryCount = std::max(opts.maxEntryCount * 10, opts.maxEntryCount + 32);
    auto candidates = co_await this->query(queryEmbedding, overFetchOpts);

    // misc.search_inflection lets the lexical boost match an inflected form of the query's word: read at
    // call time, the way diaryLexicalWeight below is
    const bool inflection = config().searchInflection;
    for (auto& candidate : candidates) {
        const auto overlap = lexicalOverlap(queryTokens, util::tokenize(candidate.entry->freeformBody), inflection);
        // blend: embedding similarity stays the dominant signal, lexical overlap boosts entries
        // that literally mention the query's keywords/names (e.g., "Kiriko"), and penalizes (by
        // omission of the boost) those that merely happen to be nearby in embedding space.
        candidate.relatedness += overlap * config().diaryLexicalWeight;
    }

    ranges::sort(candidates, queryRanking);
    if (candidates.size() > opts.maxEntryCount) {
        candidates.resize(opts.maxEntryCount);
    }

    // drop entries clearly below the relevance bar - avoids returning "random" unrelated memories
    // just to fill up maxEntryCount.
    // the bar quantised the same way as the order: a note whose key sits on or above the bar's key stays
    // listed, whatever the raw noise of the last embedding does to the value
    const auto barKey = util::relatednessKey(config().diaryMinRelatedness);
    while (!candidates.empty() && util::relatednessKey(candidates.last().relatedness) < barKey) {
        candidates.pop_back();
    }

    co_return candidates;
}

AFuture<double> Diary::entryIsRelated(const std::valarray<double>& context, EntryEx& entry, QueryOpts opts) {
    ALOG_TRACE(LOG_TAG) << "entryIsRelated: " << entry.id;
    if (entry.freeformBody.empty()) {
        co_return 0.0;
    }
    const auto input = embeddingInput(entry.freeformBody);
    const auto inputFingerprint = EmbeddingStore::fingerprint(input);
    if (entry.metadata.embedding.size() != context.size()) {
        if (auto stored = mEmbeddingStore.load(entry.id);
            stored && stored->wholeText.size() == context.size() &&
            EmbeddingStore::isCurrent(*stored, inputFingerprint,
                                      stored->inputFingerprint == 0 ? util::modifiedAt(pathTo(entry.fileStemOrId())) : 0)) {
            entry.metadata.chunkEmbeddings = std::move(stored->chunkEmbeddings);
            entry.metadata.embedding = std::move(stored->wholeText);
        }
    }
    if (entry.metadata.embedding.size() != context.size()) {
        // no usable stored record (missing, unreadable, or computed over an older text of the note): embed now.
        // a slot of the gate bounds the number of embedding requests in flight; it is released on every path
        // (exceptions and cancelled coroutines included) by the slot's destructor
        auto slot = co_await mEmbeddingGate->acquire();
        try {
            // rounded through float32 on receipt: the endpoint answers in doubles, the store keeps float32, and
            // the next query would read the float32 copy and score the note differently
            entry.metadata.embedding =
                EmbeddingStore::storedPrecision(co_await openAI()->embedding({ .config = config().embedding }, input));
            save(entry);
        } catch (const AException& e) {
            // the entry stays without an embedding and is retried on the next query; never fail the whole query.
            ALogger::warn(LOG_TAG) << "entryIsRelated: can't generate embedding for " << entry.id << ": " << e;
            co_return 0.0;
        }
    }
    auto task = AUI_THREADPOOL_X [&] {
        return ((util::cosine_similarity(context, entry.metadata.embedding) + 1.0) / 2.0) + entry.metadata.confidence * opts.confidenceFactor;
    };
    co_return co_await task;
}

AFuture<Diary::EmbeddingAndRelatedness> Diary::embedAndRelatedness(AString id, AString text,
                                                                   const std::valarray<double>& context,
                                                                   APath notePath) {
    ALOG_TRACE(LOG_TAG) << "embedAndRelatedness: " << id;
    const auto inputFingerprint = EmbeddingStore::fingerprint(text);
    if (auto stored = mEmbeddingStore.load(id);
        stored && stored->wholeText.size() == context.size() &&
        EmbeddingStore::isCurrent(*stored, inputFingerprint,
                                  stored->inputFingerprint == 0 ? util::modifiedAt(notePath) : 0)) {
        auto wholeText = std::move(stored->wholeText);
        auto task = AUI_THREADPOOL_X [&] {
            return EmbeddingAndRelatedness { .relatedness = (util::cosine_similarity(context, wholeText) + 1.0) / 2.0,
                                             .embedding = wholeText };
        };
        co_return co_await task;
    }
    // no usable stored record (missing, unreadable, or computed over an older text of the note): embed now.
    // a slot of the gate bounds the number of embedding requests in flight; it is released on every path
    // (exceptions and cancelled coroutines included) by the slot's destructor
    auto slot = co_await mEmbeddingGate->acquire();
    try {
        // rounded through float32 on receipt: what is scored here is also what the store writes and every
        // later query reads back
        auto embedding = EmbeddingStore::storedPrecision(
            co_await openAI()->embedding({ .config = config().embedding }, std::move(text)));
        mEmbeddingStore.store(id, embedding, inputFingerprint);
        auto task = AUI_THREADPOOL_X [&] {
            return EmbeddingAndRelatedness {
              .relatedness =
                embedding.size() == context.size() ? (util::cosine_similarity(context, embedding) + 1.0) / 2.0 : 0.0,
              .embedding = embedding,
            };
        };
        co_return co_await task;
    } catch (const AException& e) {
        // the artifact stays without an embedding and is retried on the next call; never fail the caller.
        ALogger::warn(LOG_TAG) << "embedAndRelatedness: can't generate embedding for " << id << ": " << e;
        co_return EmbeddingAndRelatedness {};
    }
}

AFuture<Diary::EmbedMissingResult> Diary::embedMissing(AVector<AString> ids) {
    ALOG_TRACE(LOG_TAG) << "embedMissing: " << ids.size() << " entries";

    // one task per entry that actually needs a request; the tasks run all at once and the shared gate bounds how
    // many embedding requests are in flight, exactly as the lazy path does
    auto embedOne = [this](std::list<EntryEx>::iterator it) -> AFuture<bool> {
        // a slot of the gate bounds the number of embedding requests in flight; it is released on every path
        // (exceptions and cancelled coroutines included) by the slot's destructor
        auto slot = co_await mEmbeddingGate->acquire();
        try {
            it->metadata.embedding = co_await openAI()->embedding({ .config = config().embedding },
                                                                   embeddingInput(it->freeformBody));
            save(*it);
            co_return true;
        } catch (const AException& e) {
            // the entry stays without an embedding and is retried on the next query; never fail the whole run.
            ALogger::warn(LOG_TAG) << "embedMissing: can't generate embedding for " << it->id << ": " << e;
            co_return false;
        }
    };

    EmbedMissingResult result;
    AVector<AFuture<bool>> tasks;
    for (const auto& id : ids) {
        const auto it = ranges::find_if(*mCachedDiary, [&](const EntryEx& entry) { return entry.id == id; });
        if (it == mCachedDiary->end()) {
            ALogger::warn(LOG_TAG) << "embedMissing: no entry with id " << id << " in the diary";
            ++result.failed;
            continue;
        }
        if (auto stored = mEmbeddingStore.load(id);
            stored && EmbeddingStore::isCurrent(*stored, EmbeddingStore::fingerprint(embeddingInput(it->freeformBody)),
                                                stored->inputFingerprint == 0
                                                  ? util::modifiedAt(pathTo(it->fileStemOrId()))
                                                  : 0)) {
            // the entry has a sidecar record that is current for its text: a request would be wasted
            ++result.embedded;
            continue;
        }
        if (it->freeformBody.empty()) {
            // mirror of entryIsRelated: an empty body is scored without an embedding request, so it is not sent to
            // the endpoint here either; such an entry is never embedded and is counted in neither counter
            continue;
        }
        tasks << embedOne(it);
    }
    if (!tasks.empty()) {
        ALogger::info(LOG_TAG) << "embedMissing: embedding " << tasks.size() << " entries without a sidecar record";
    }

    std::size_t done = 0;
    for (const auto& task : tasks) {
        if (co_await task) {
            ++result.embedded;
        } else {
            ++result.failed;
        }
        if (++done % EMBEDDING_PROGRESS_STEP == 0) {
            ALogger::info(LOG_TAG) << "embedMissing: " << done << "/" << tasks.size() << " embeddings";
        }
    }
    co_return result;
}

AOptional<EmbeddingStore::Record> Diary::currentPageRecord(const Pages::Page& page) const {
    auto stored = mEmbeddingStore.load(pageVectorKey(page.fileName));
    if (!stored) {
        return std::nullopt;
    }
    if (EmbeddingStore::isCurrent(*stored,
                                  EmbeddingStore::fingerprint(pageEmbeddingInput(page)),
                                  stored->inputFingerprint == 0
                                      ? util::modifiedAt(mPages.directory() / "{}.md"_format(page.fileName))
                                      : 0)) {
        return stored;
    }
    return std::nullopt;
}

AOptional<std::valarray<double>> Diary::pageVector(const Pages::Page& page, std::size_t dimension) const {
    if (auto record = currentPageRecord(page);
        record && record->wholeText.size() != 0 && (dimension == 0 || record->wholeText.size() == dimension)) {
        return std::move(record->wholeText);
    }
    return std::nullopt;
}

AFuture<Diary::EmbedMissingResult> Diary::warmPageVectors(std::size_t dimension) {
    if (mPageWarmupRunning->exchange(true)) {
        co_return EmbedMissingResult {};
    }
    AUI_DEFER { mPageWarmupRunning->store(false); };

    // Proxy handlers run on request threads which stop processing AUI messages when the request ends.
    // The owning event loop keeps the warm-up moving even when no requests are arriving.
    co_await mEventThread->switchTo();
    EmbedMissingResult result;
    for (const auto& page : mPages.list()) {
        if (pageVector(page, dimension)) {
            continue;   // warm: the next confirmation ranks with this vector
        }
        const auto input = pageEmbeddingInput(page);
        const auto inputFingerprint = EmbeddingStore::fingerprint(input);
        // a slot of the shared gate bounds the request (one page at a time: the next acquire happens only
        // after this one is released); it is released on every path (exceptions and cancelled coroutines
        // included) by the slot's destructor
        auto slot = co_await mEmbeddingGate->acquire();
        try {
            // rounded through float32 on receipt: what is ranked here is also what the store writes and every
            // later query reads back
            auto embedding = EmbeddingStore::storedPrecision(
                co_await openAI()->embedding({ .config = config().embedding }, input));
            if (embedding.size() == 0 || (dimension != 0 && embedding.size() != dimension)) {
                ++result.failed;
                continue;
            }
            mEmbeddingStore.store(pageVectorKey(page.fileName),
                                  EmbeddingStore::Record {
                                    .wholeText = std::move(embedding),
                                    .inputFingerprint = inputFingerprint,
                                  });
            ++result.embedded;
        } catch (const AException& e) {
            // the page stays without a vector and is retried by the next warm-up; never fail the whole run
            ALogger::warn(LOG_TAG) << "warmPageVectors: can't generate the page vector of " << page.fileName
                                   << ": " << e;
            ++result.failed;
        }
    }
    if (result.embedded != 0 || result.failed != 0) {
        ALogger::info(LOG_TAG) << "Page vectors: embedded {}, failed {}"_format(result.embedded, result.failed);
    }
    co_return result;
}

Diary::MissingEmbeddings Diary::findEmbeddingsMissing(bool scanEntries, bool scanDigests, bool scanPages) {
    ALOG_TRACE(LOG_TAG) << "findEmbeddingsMissing: entries " << scanEntries << ", digests " << scanDigests << ", pages " << scanPages;
    MissingEmbeddings result;

    if (scanEntries) {
        for (const auto& entry : *mCachedDiary) {
            ++result.scannedEntries;
            if (entry.freeformBody.empty()) {
                // an empty body is scored without an embedding request (entryIsRelated): it never needs one
                ++result.currentEntries;
                continue;
            }
            if (auto stored = mEmbeddingStore.load(entry.id);
                stored && EmbeddingStore::isCurrent(*stored,
                                                    EmbeddingStore::fingerprint(embeddingInput(entry.freeformBody)),
                                                    stored->inputFingerprint == 0
                                                      ? util::modifiedAt(pathTo(entry.fileStemOrId()))
                                                      : 0)) {
                ++result.currentEntries;
                continue;
            }
            result.entryIds << entry.id;
        }
    }

    if (scanDigests) {
        for (const auto& digest : mDigests.list()) {
            ++result.scannedDigests;
            if (auto stored = mEmbeddingStore.load(digest.id);
                stored && EmbeddingStore::isCurrent(*stored,
                                                    EmbeddingStore::fingerprint(
                                                      Digests::embeddingInput(digest.title, digest.text)),
                                                    stored->inputFingerprint == 0
                                                      ? util::modifiedAt(mDigests.directory() /
                                                                         (digest.fileName + ".md"))
                                                      : 0)) {
                ++result.currentDigests;
                continue;
            }
            result.digests << digest;
        }
    }
    if (scanPages) {
        for (const auto& page : mPages.list()) {
            ++result.scannedPages;
            if (pageVector(page, 0)) {
                ++result.currentPages;
            }
        }
    }
    return result;
}

AFuture<Diary::EmbedMissingResult> Diary::embedMissingDigests(AVector<Digests::Digest> digests) {
    ALOG_TRACE(LOG_TAG) << "embedMissingDigests: " << digests.size() << " digests";

    // the same shape as embedMissing: one task per digest, the tasks run all at once and the shared gate bounds
    // how many embedding requests are in flight
    auto embedOne = [this](Digests::Digest digest) -> AFuture<bool> {
        auto slot = co_await mEmbeddingGate->acquire();
        try {
            const auto input = Digests::embeddingInput(digest.title, digest.text);
            // the same rule the scan applied: a current record appeared since it (a concurrent run, a retry), so
            // a request would be wasted
            if (auto stored = mEmbeddingStore.load(digest.id);
                stored && EmbeddingStore::isCurrent(*stored, EmbeddingStore::fingerprint(input),
                                                    stored->inputFingerprint == 0
                                                      ? util::modifiedAt(mDigests.directory() /
                                                                         (digest.fileName + ".md"))
                                                      : 0)) {
                co_return true;
            }
            auto embedding = co_await openAI()->embedding({ .config = config().embedding }, input);
            mEmbeddingStore.store(digest.id, embedding, EmbeddingStore::fingerprint(input));
            co_return true;
        } catch (const AException& e) {
            // the digest stays without an embedding and is retried by the next run; never fail the whole run.
            ALogger::warn(LOG_TAG) << "embedMissingDigests: can't generate embedding for " << digest.id << ": " << e;
            co_return false;
        }
    };

    EmbedMissingResult result;
    AVector<AFuture<bool>> tasks;
    for (auto& digest : digests) {
        tasks << embedOne(std::move(digest));
    }
    if (!tasks.empty()) {
        ALogger::info(LOG_TAG) << "embedMissingDigests: embedding " << tasks.size()
                               << " digests without a current record";
    }

    std::size_t done = 0;
    for (const auto& task : tasks) {
        if (co_await task) {
            ++result.embedded;
        } else {
            ++result.failed;
        }
        if (++done % EMBEDDING_PROGRESS_STEP == 0) {
            ALogger::info(LOG_TAG) << "embedMissingDigests: " << done << "/" << tasks.size() << " embeddings";
        }
    }
    co_return result;
}

std::list<Diary::EntryEx> Diary::parse(AVector<Entry> diary) {
    ALOG_TRACE(LOG_TAG) << "Diary::parse";
    auto futures = diary
        | ranges::views::transform([](Entry& entry) {
            return AUI_THREADPOOL_X [&entry] {
                return parseEntry(std::move(entry));
            };
          })
        | ranges::to_vector;

    return futures
        | ranges::views::transform([](const AFuture<EntryEx>& value) { return std::exchange(*value, {}); })
        | ranges::to<std::list<EntryEx>>;
}

void Diary::unload(std::list<EntryEx>::const_iterator it) {
    ALOG_TRACE(LOG_TAG) << "Diary::unload: " << it->id;
    save(*it);
    // Unloading for plagiarism checks only removes the cached entry. Its verified corrections still apply.
    if (std::any_of(it->extraFrontmatter.begin(), it->extraFrontmatter.end(), [](const AString& property) {
            return memory_update::fromProperty(property).hasValue();
        })) {
        (void)*mSubjectUpdates;
        (void)*mMemoryUpdates;
    }
    // the indexes hold pointers into, and answer for, the cached listing: the erasure invalidates them
    mNameIndex.reset();
    mNoteLinkCounts.reset();
    mCachedDiary->erase(it);
}

AMap<AString, int> Diary::buildNoteLinkCounts(Diary& diary, const std::list<EntryEx>& listing) {
    ALOG_TRACE(LOG_TAG) << "Diary::buildNoteLinkCounts";
    AMap<AString, int> counts;
    // the entries: per-target counts of distinct entries, the same counts the page ranking has always answered from
    for (const auto& entry : listing) {
        for (const auto& target : foldedLinkTargets(entry.freeformBody)) {
            ++counts[target];
        }
    }
    // the digests: their links come pre-parsed (Digests::Digest::links, deduplicated); one digest counts once per
    // target even when it names it through two spellings
    const auto digests = diary.digests().list();
    for (const auto& digest : digests) {
        for (const auto& target : digest.links) {
            ++counts[util::foldCase(target)];
        }
        // Alex2772 (13 Dec 2026): a digest is also linked by each of its sources - a link of a digest that names
        // an entry or another digest counts in both directions - so a digest stands above the facts it
        // summarises in the search-engine ranking. One classification path (Digests::classifySources) decides
        // what each link names; a source is credited once, however many spellings cite it, and a digest does not
        // link itself.
        const auto sources = Digests::classifySources(diary, digests, digest);
        ASet<AString> creditedEntries;
        ASet<AString> creditedDigests;
        for (const auto& source : sources) {
            if (source.kind == Digests::Source::Kind::MISSING) {
                continue;   // a missing source names a note that no longer exists: nobody to credit
            }
            if (source.kind == Digests::Source::Kind::DIGEST && source.id == digest.id) {
                continue;   // a digest does not link itself
            }
            // an entry source and a digest source are credited in separate sets: an entry id and a digest id
            // may collide (a hand-written digest named in digits)
            auto& credited = source.kind == Digests::Source::Kind::ENTRY ? creditedEntries : creditedDigests;
            if (credited.insert(source.id).second) {
                ++counts[util::foldCase(digest.id)];
            }
        }
    }
    // the pages: scanned in place; a page's own note does not count for the page itself
    const auto pages = diary.pages().list();
    for (const auto& page : pages) {
        ASet<AString> ownNames;
        ownNames << util::foldCase(page.title);
        for (const auto& alias : page.aliases) {
            ownNames << util::foldCase(alias);
        }
        ownNames << util::foldCase(page.fileName);
        for (const auto& target : foldedLinkTargets(page.note)) {
            if (!ownNames.contains(target)) {
                ++counts[target];
            }
        }
    }
    return counts;
}

AString Diary::titleFromBody(AStringView body) {
    std::size_t pos = 0;
    while (pos < body.size()) {
        auto eol = body.find('\n', pos);
        auto line = util::stripCarriageReturn(body.substr(pos, std::min(eol, body.size()) - pos));
        if (!util::isBlankLine(line)) {
            // strip the leading markdown decoration and whitespace
            while (!line.empty() && (line.front() == '#' || line.front() == '*' || util::isSpaceAscii(line.front()))) {
                line.remove_prefix(1);
            }
            return AString(line);
        }
        if (eol == std::string_view::npos) {
            break;
        }
        pos = eol + 1;
    }
    return {};
}

AString Diary::embeddingInput(AStringView freeformBody) {
    // the vector describes what a reader sees: the [[…]] markup stripped, the same rule the save path and the
    // digests follow — adding links never invalidates a stored vector. The tab widening is what the embedding
    // requests have always carried.
    return util::visibleText(freeformBody).replaceAll("\t", "  ");
}

AString Diary::sanitizeFileName(AStringView name) {
    AString result;
    result.reserve(name.size());
    for (char c : name) {
        const auto uc = static_cast<unsigned char>(c);
        if (util::isSpaceAscii(c)) {
            if (!result.empty() && result.back() != ' ') {
                result += ' ';   // collapse whitespace runs into one space
            }
            continue;
        }
        if (uc < 0x20 || uc == 0x7f) {
            continue;   // control characters
        }
        if (FORBIDDEN_FILENAME_CHARS.find(c) != std::string_view::npos) {
            continue;
        }
        result += c;
    }
    // trailing dots confuse Windows-style filesystems, trailing spaces are invisible
    while (result.endsWith('.') || result.endsWith(' ')) {
        result.pop_back();
    }
    // cut to about 80 characters, without cutting a UTF-8 sequence in half
    if (result.size() > MAX_TITLE_LENGTH) {
        auto cut = MAX_TITLE_LENGTH;
        while (cut > 0 && (static_cast<unsigned char>(result[cut]) & 0xC0) == 0x80) {
            --cut;
        }
        result.resize(cut);
        while (result.endsWith('.') || result.endsWith(' ')) {
            result.pop_back();
        }
    }
    return result;
}

AString Diary::fileNameFor(AStringView id, AStringView body) {
    const auto prefix = timestampFromId(id).valueOr(sanitizeFileName(id));
    const auto title = sanitizeFileName(titleFromBody(body));
    if (title.empty()) {
        return prefix;
    }
    return prefix + ' ' + title;
}

AString Diary::serializeEntry(const EntryEx& entry) {
    AString out = "---\n";
    // Alex2772 (10 Dec 2026): block YAML only. Obsidian rewrites the legacy one-line JSON header into block YAML the
    // first time a property is edited in the Properties panel, so block YAML is the format that survives the vault.
    out += "id: {}\n"_format(quoteHeaderValue(entry.id));
    out += "score: {}\n"_format(formatScore(entry.metadata.score));
    out += "lastUsed: \"{}\"\n"_format(entry.metadata.lastUsed);
    out += "usageCount: {}\n"_format(entry.metadata.usageCount);
    if (entry.metadata.confidence != 0.f) {
        // zero is the default; a non-zero confidence came with the entry and must survive a rewrite
        out += "confidence: {}\n"_format(entry.metadata.confidence);
    }
    if (!entry.users.empty()) {
        out += "users:\n";
        for (auto id : entry.users) {
            out += "  - {}\n"_format(id);
        }
    }
    // the properties Kuni does not interpret are written back unchanged, so the user's tags and aliases survive
    for (const auto& line : entry.extraFrontmatter) {
        out += line + "\n";
    }
    out += "---\n";
    out += entry.freeformBody;
    out += "\n";
    return out;
}

AString Diary::displayName(const EntryEx& entry) {
    return "{}.md"_format(entry.fileStemOrId());
}

Diary::MigrationResult Diary::diaryMigrate(const APath& diaryDir, const AOptional<AString>& titlesJson, bool dryRun) {
    ALogger::info(LOG_TAG) << "diaryMigrate: " << diaryDir << (dryRun ? " (dry run)" : "");
    if (!dryRun) {
        ensureObsidianFriendly(diaryDir);
    }
    EmbeddingStore store(diaryDir / ".kuni" / "embeddings");

    AMap<AString, AString> titles;
    if (titlesJson) {
        // keep the parsed json alive: asObjectOpt() refers into it
        const auto json = AJson::fromString(*titlesJson);
        if (auto object = json.asObjectOpt()) {
            for (const auto& [id, title] : *object) {
                titles[id] = title.asStringOpt().valueOr("");
            }
        }
    }

    MigrationResult result;
    for (const auto& path : diaryDir.listDir()) {
        if (!path.isRegularFileExists() || path.extension() != "md") {
            continue;
        }
        const auto stem = path.filenameWithoutExtension();
        if (!isAllDigits(stem)) {
            continue;   // only `<digits>.md` files are subject to migration
        }
        const auto fileContent = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(path)));
        const auto fm = util::findFrontmatter(std::string_view(fileContent));
        if (!fm) {
            continue;   // no frontmatter: nothing to migrate
        }
        const auto firstLineEnd = fm->lines.find('\n');
        if (!util::trimAscii(fm->lines.substr(0, std::min(firstLineEnd, fm->lines.size()))).starts_with('{')) {
            continue;   // already in the new format (or a hand-written header): the command is idempotent
        }
        auto entry = parseEntry(Entry { .id = stem, .text = fileContent });

        // Leaked tool-call markup must not survive the migration. When the body changes, the legacy embedding is
        // dropped along with it: the vector was computed over the dirty text. The entry is left without a sidecar
        // record for embedMissing (called by the command) to fill right away; the first query would re-embed it
        // lazily otherwise.
        auto sanitized = util::sanitizeDiaryPiece(entry.freeformBody);
        if (sanitized.tokensRemoved > 0) {
            ALogger::info(LOG_TAG) << "diaryMigrate: cleaned " << sanitized.tokensRemoved
                                   << " leaked tool-call tokens from entry " << entry.id;
            entry.freeformBody = std::move(sanitized.text);
            entry.metadata.embedding.resize(0);
            result.cleanedEntryIds << entry.id;
        }

        const auto title = [&] {
            if (auto t = titles.find(stem); t != titles.end() && !t->second.empty()) {
                return t->second;
            }
            return entry.freeformBody;   // fileNameFor extracts the title from the first line of the "body"
        }();
        const auto newStem = fileNameFor(stem, title);
        const auto target = diaryDir / "{}.md"_format(newStem);
        auto writeMigrated = [&](const APath& destination) {
            if (entry.metadata.embedding.size() != 0) {
                // the record is born knowing its input: the migrated text (the vector itself was computed over the
                // legacy text, which a hand edit may have changed before the migration — nothing on a legacy note
                // dates the vector, so that case stays undetectable, as it always was)
                store.store(entry.id,
                            EmbeddingStore::Record {
                              .wholeText = entry.metadata.embedding,
                              .inputFingerprint = EmbeddingStore::fingerprint(embeddingInput(entry.freeformBody)),
                            });
            }
            AFileOutputStream(destination) << serializeEntry(entry);
        };
        std::cout << (dryRun ? "[dry run] " : "") << path.filename() << " -> " << target.filename() << "\n";
        if (dryRun) {
            ++result.migrated;
            continue;
        }
        if (target != path && target.isRegularFileExists()) {
            ALogger::warn(LOG_TAG) << "diaryMigrate: " << target << " already exists; converting " << path << " in place";
            writeMigrated(path);
        } else {
            writeMigrated(target);
            if (target != path) {
                path.removeFile();
            }
        }
        ++result.migrated;
    }
    const auto verb = dryRun ? "would migrate " : "migrated ";
    ALogger::info(LOG_TAG) << "diaryMigrate: " << verb << result.migrated << " entries, cleaned "
                           << result.cleanedEntryIds.size() << " of leaked tool-call markup";
    if (!dryRun) {
        // the records an older binary wrote say nothing about their input: adopt the unchanged ones without a
        // single embedding request, leave the rest for the first query
        result.stampedRecords = stampRecordsMissingFingerprint(diaryDir, store);
    }
    return result;
}

int Diary::stampRecordsMissingFingerprint(const APath& diaryDir, EmbeddingStore& store) {
    int stamped = 0;
    auto stamp = [&](AStringView id, AStringView input, const APath& noteFile) {
        auto stored = store.load(id);
        if (!stored || stored->inputFingerprint != 0) {
            return;
        }
        if (!EmbeddingStore::isCurrent(*stored, EmbeddingStore::fingerprint(input), util::modifiedAt(noteFile))) {
            // the note changed after its record was written: the hand edit may not be covered by the stored
            // vector, so the record is not adopted — the next query re-embeds the note
            ALogger::info(LOG_TAG) << "stamp: " << id
                                   << ": the note changed after its record was written; left for the next query";
            return;
        }
        stored->inputFingerprint = EmbeddingStore::fingerprint(input);
        store.store(id, *stored);
        ++stamped;
    };

    for (const auto& entry : parse(read(diaryDir))) {
        stamp(entry.id, embeddingInput(entry.freeformBody), diaryDir / (entry.fileStemOrId() + ".md"));
    }
    // the digests share the store and the lazy path; pages are never embedded
    Digests digests({ .diaryDir = diaryDir });
    for (const auto& digest : digests.list()) {
        stamp(digest.id, Digests::embeddingInput(digest.title, digest.text),
              digests.directory() / (digest.fileName + ".md"));
    }

    if (stamped > 0) {
        ALogger::info(LOG_TAG) << "stamp: " << stamped << " sidecar record(s) now know their input";
    }
    return stamped;
}
