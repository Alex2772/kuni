#include "Diary.h"

#include "AppBase.h"

#include <array>
#include <cstdint>
#include <random>
#include <range/v3/action/sort.hpp>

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
#include "util/fold_case.h"
#include "util/frontmatter.h"

#include <range/v3/all.hpp>

#include "OpenAITools.h"
#include "prompts.h"
#include "AUI/Traits/parallel.h"

using namespace std::chrono_literals;

static constexpr auto LOG_TAG = "Diary";

namespace {

/**
 * @brief Splits text into a set of lowercase word tokens for lexical matching.
 * @details
 * A "word" is a maximal run of alphanumeric bytes (ASCII letters/digits, or any UTF-8
 * continuation/multi-byte sequence, which covers Cyrillic and other non-ASCII alphabets since
 * those bytes are always > 0x7F and thus not touched as delimiters). Everything else (spaces,
 * punctuation, quotes, etc.) is treated as a separator. Tokens shorter than 2 bytes are dropped
 * as they carry little discriminative power (and are noisy for CJK-less languages).
 */
ASet<AString> tokenize(AStringView text) {
    ASet<AString> tokens;
    const auto lower = text.lowercase();
    const auto& bytes = lower.bytes();
    size_t tokenStart = AString::NPOS;
    auto flush = [&](size_t end) {
        if (tokenStart == AString::NPOS) {
            return;
        }
        if (end - tokenStart >= 2) {
            tokens << AString(bytes.substr(tokenStart, end - tokenStart));
        }
        tokenStart = AString::NPOS;
    };
    for (size_t i = 0; i < bytes.size(); ++i) {
        const auto c = static_cast<unsigned char>(bytes[i]);
        const bool isWordByte = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 0x80;
        if (isWordByte) {
            if (tokenStart == AString::NPOS) {
                tokenStart = i;
            }
        } else {
            flush(i);
        }
    }
    flush(bytes.size());
    return tokens;
}

/**
 * @brief Computes a normalized lexical overlap score in [0, 1] between query and entry tokens.
 * @details
 * Uses Jaccard-like overlap biased towards the query: the fraction of query tokens that are
 * also present in the entry. This rewards entries that literally mention the keywords/names the
 * user asked about (e.g., "kiriko", "overwatch"), regardless of how the embedding model happened
 * to place them in vector space.
 */
double lexicalOverlap(const ASet<AString>& queryTokens, const ASet<AString>& entryTokens) {
    if (queryTokens.empty()) {
        return 0.0;
    }
    size_t matches = 0;
    for (const auto& token : queryTokens) {
        if (entryTokens.contains(token)) {
            ++matches;
        }
    }
    return double(matches) / double(queryTokens.size());
}

/**
 * @brief Query words that name no subject.
 * @details
 * A question consists of them mostly ("кто такая Лиса?"), and an entry that merely happens to contain "кто" and
 * "такая" must not be boosted over an entry about the subject. Compared by `subjectTokens` case-folded: the
 * tokenizer lowercases ASCII only, so "Кто" at the start of a question would otherwise slip through.
 */
const ASet<AString> QUERY_STOP_WORDS = {
  "кто",     "чего", "чем",  "кого", "кому", "кем",  "что",  "как",  "какой", "какая", "какое", "какие", "где", "куда",
  "когда",   "почему", "зачем", "это", "этот", "эта", "эти", "про", "он",  "она",  "они",  "оно",  "мы",   "ты",  "вы",
  "мой",     "моя",  "наш",  "наша", "ваш",  "ваша", "этим", "тем",  "том",  "this",  "that",  "these", "those", "what",
  "who",     "whom", "whose", "which", "where", "when", "why", "how", "about", "the",  "a",   "an",   "is",   "are",
  "was",     "were", "do",   "does",  "did",  "my",   "our",  "your", "так",  "такой", "такая", "такое", "такие",
};

/**
 * @brief The words of a query that name something: its tokens without the stop words.
 */
ASet<AString> subjectTokens(AStringView query) {
    const auto all = tokenize(query);
    ASet<AString> subjects;
    for (const auto& token : all) {
        if (!QUERY_STOP_WORDS.contains(util::foldCase(token))) {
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
 * (13 digits: a millisecond timestamp or a Telegram message id). They are legacy all the same: a new-format name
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
  , mPages({ .diaryDir = mInit.diaryDir })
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
        // the embedding lives in the sidecar store, not in the note
        mEmbeddingStore.store(entry.id,
                              EmbeddingStore::Record {
                                .wholeText = entry.metadata.embedding,
                                .chunkEmbeddings = entry.metadata.chunkEmbeddings,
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
    ranges::partial_sort(result, maxEntryCountCappedIt, [](const auto& a, const auto& b) { return a.relatedness > b.relatedness; });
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

    for (auto& candidate : candidates) {
        const auto overlap = lexicalOverlap(queryTokens, tokenize(candidate.entry->freeformBody));
        // blend: embedding similarity stays the dominant signal, lexical overlap boosts entries
        // that literally mention the query's keywords/names (e.g., "Kiriko"), and penalizes (by
        // omission of the boost) those that merely happen to be nearby in embedding space.
        candidate.relatedness += overlap * config().diaryLexicalWeight;
    }

    ranges::sort(candidates, [](const auto& a, const auto& b) { return a.relatedness > b.relatedness; });
    if (candidates.size() > opts.maxEntryCount) {
        candidates.resize(opts.maxEntryCount);
    }

    // drop entries clearly below the relevance bar - avoids returning "random" unrelated memories
    // just to fill up maxEntryCount.
    while (!candidates.empty() && candidates.last().relatedness < config().diaryMinRelatedness) {
        candidates.pop_back();
    }

    co_return candidates;
}

AFuture<double> Diary::entryIsRelated(const std::valarray<double>& context, EntryEx& entry, QueryOpts opts) {
    ALOG_TRACE(LOG_TAG) << "entryIsRelated: " << entry.id;
    if (entry.freeformBody.empty()) {
        co_return 0.0;
    }
    if (entry.metadata.embedding.size() != context.size()) {
        if (auto stored = mEmbeddingStore.load(entry.id); stored && stored->wholeText.size() == context.size()) {
            entry.metadata.chunkEmbeddings = std::move(stored->chunkEmbeddings);
            entry.metadata.embedding = std::move(stored->wholeText);
        }
    }
    if (entry.metadata.embedding.size() != context.size()) {
        // a slot of the gate bounds the number of embedding requests in flight; it is released on every path
        // (exceptions and cancelled coroutines included) by the slot's destructor
        auto slot = co_await mEmbeddingGate->acquire();
        try {
            entry.metadata.embedding = co_await openAI()->embedding({ .config = config().embedding },
                entry.freeformBody.replaceAll("\t", "  "));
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
                                                                   const std::valarray<double>& context) {
    ALOG_TRACE(LOG_TAG) << "embedAndRelatedness: " << id;
    if (auto stored = mEmbeddingStore.load(id); stored && stored->wholeText.size() == context.size()) {
        auto wholeText = std::move(stored->wholeText);
        auto task = AUI_THREADPOOL_X [&] {
            return EmbeddingAndRelatedness { .relatedness = (util::cosine_similarity(context, wholeText) + 1.0) / 2.0,
                                             .embedding = wholeText };
        };
        co_return co_await task;
    }
    // a slot of the gate bounds the number of embedding requests in flight; it is released on every path
    // (exceptions and cancelled coroutines included) by the slot's destructor
    auto slot = co_await mEmbeddingGate->acquire();
    try {
        auto embedding = co_await openAI()->embedding({ .config = config().embedding }, std::move(text));
        mEmbeddingStore.store(id, embedding);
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
                it->freeformBody.replaceAll("\t", "  "));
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
        if (mEmbeddingStore.load(id)) {
            // the entry has a sidecar record already: a request would be wasted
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
    // the index holds pointers into the cached listing: the erasure invalidates it
    mNameIndex.reset();
    mCachedDiary->erase(it);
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
                store.store(entry.id, entry.metadata.embedding);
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
    return result;
}

struct SleepingConsolidationMeta {
    float confidence;
};

AJSON_FIELDS(SleepingConsolidationMeta, AJSON_FIELDS_ENTRY(confidence))

AFuture<> Diary::sleepingConsolidation() {
    ALOG_TRACE(LOG_TAG) << "sleepingConsolidation";
    // emulates human sleeping behavior against diary.

    static std::default_random_engine re(std::time(nullptr));
    // reload();
    for (;;) {
        mCachedDiary = parse(read(mInit.diaryDir))
            | ranges::to_vector
            | ranges::action::sort([](const EntryEx& a, const EntryEx& b) {
                return a.id > b.id; // recent first, old last
            })
            | ranges::to<std::list<EntryEx>>;
        // the index held pointers into the old listing
        mNameIndex.reset();

        auto id = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        const auto count = mCachedDiary->size();
        const auto sleepStartTime = std::chrono::steady_clock::now();
        while (!mCachedDiary->empty()) { // we'll remove considered diary entries from mCachedDiary and save them to disk.
            if (std::chrono::steady_clock::now() - sleepStartTime >= Config::SLEEP_MAX_TIME) {
                // we reached sleep max time.
                // how many memory pieces did we cover? this depends on LLM's processing speed.
                // both cloud deepseek-chat and (qwen3.5:9b on a RTX4090) can process about 500 Kuni's diary entries per
                // hour.
                // anyway, we don't need to process all entries, neither human brain does.
                // this also means our algorithm does not require memory decay (i.e., deleting old unrelevant entries).
                // Kuni will remember everything, but they would not spend LLMs processing power on reflecting about
                // same shit everytime.
                // there's a small chance Kuni will remember old stuff, see below.
                goto reachedMaxSleepTime;
            }

            auto target = [&] {
                // during your sleep its likely you see the past couple of days. however, have you encountered
                // some random shit from 2 years ago were you screwed up on a party? the random condition emulates exactly
                // this
                if (std::uniform_real_distribution<>(0.0, 1.0)(re) < 0.8) [[likely]] {
                    // likely branch.
                    // we will pick up the most recent target.
                    // also, LLM really likes to write new entries that mostly duplicate contents of those that were loaded
                    // into its context via RAG from context's embedding; AFAIK new details or reflections were added.
                    // maybe it's not a bad thing; considering the fact that below we will find related entries as well
                    // and mix them together.
                    auto entry = mCachedDiary->begin();
                    auto asValue = std::move(*entry);
                    mNameIndex.reset();   // the index held pointers into the cached listing
                    mCachedDiary->erase(entry);
                    return asValue;
                }
                // unlikely branch.
                // pick a random target.
                // in perspective, this gives more shuffled chunks, so each sleep consolidation slightly different chunks
                // are compared.
                // this gives uniform distribution of information and merging/splitting behavior.
                auto idx = re() % mCachedDiary->size();
                auto entry = mCachedDiary->begin();
                while (idx--) {
                    entry++;
                }
                auto asValue = std::move(*entry);
                mNameIndex.reset();   // the index held pointers into the cached listing
                mCachedDiary->erase(entry);
                return asValue;
            }();
            if (target.metadata.embedding.size() == 0) {
                target.metadata.embedding = co_await openAI()->embedding({ .config = config().embedding }, target.freeformBody);
            }
            tryAgain:
            AVector<EntryExAndRelatedness> results;
            try {
                results = co_await query(target.metadata.embedding, {.confidenceFactor = 0.f /* we need just embedding relatedness */});
            } catch (const AException& e) {
                ALogger::err("Diary") << "sleepingConsolidation can't query " << e;
                goto tryAgain;
            }

            AStringVector ids;
            AStringVector fileNamesToRemove;

            ids << target.id;
            fileNamesToRemove << target.fileStemOrId();

            auto body = [&] {
                AString body;
                for (const auto&[i, entry] : results | ranges::view::enumerate) {
                    if (body.length() > config().diaryTokenCountTrigger && i >= 2) {
                        break;
                    }
                    if (!body.empty()) {
                        body += "\n\n---\n\n";
                    }
                    body += AJson::toString(aui::to_json(SleepingConsolidationMeta{
                        .confidence = entry.entry->metadata.confidence,
                    }));
                    body += entry.entry->freeformBody;
                    body += "\n";
                    ids << entry.entry->id;
                    if (entry.entry->metadata.confidence < 0.9999999f) {
                        fileNamesToRemove << entry.entry->fileStemOrId();
                    }
                    mNameIndex.reset();   // the index held pointers into the cached listing
                    mCachedDiary->erase(entry.entry);
                }
                return body;
            }();
            ALogger::info("Diary") << "[" << (count - mCachedDiary->size()) << "/" << count << "] sleepingConsolidation: " << ids;
            ALOG_DEBUG("Diary") << "Prompt: " << body;

            naxyi:
            IOpenAIChat::Response response;
            try {
                response = co_await openAI()->chat({
                .systemPrompt = prompts().sleepConsolidator,
                .config = config().llmDiary,
            }, { { .role = IOpenAIChat::Message::Role::USER, .content = body }});
            } catch (const AException& e) {
                ALogger::err("Diary") << "sleepingConsolidation can't chat " << e;
                goto naxyi;
            }

            try {
                ALOG_DEBUG("Diary") << "Response: " << response.choices.at(0).message.content;
                for (const auto& entry : response.choices.at(0).message.content.split("\n---")) {
                    if (entry.length() < 10) {
                        continue; // unknown shit
                    }
                    auto metadata = aui::from_json<SleepingConsolidationMeta>(AJson::fromString(entry));
                    auto freeformBody = AStringView(AStringView(entry).bytes().substr(entry.bytes().find("}") + 1));
                    freeformBody = freeformBody.trim('\n');

                    if (metadata.confidence < -0.99999f) {
                        // drop.
                        continue;
                    }

                    // IMPORTANT CONSIDERATION: we'll delete old entries, replacing them with the newer ones. this will
                    // effectively update their ids, thus, during next sleep, they will appear again closer to the beginning
                    // of the processing queue.
                    // this algorithm encourages to keep in mind the most recent events and reflect on them specifically.
                    save(EntryEx{
                        .id = "{}"_format(id++),
                        .metadata = {
                            .confidence = glm::clamp(metadata.confidence, -0.99f, 0.99f),
                        },
                        .freeformBody = std::move(freeformBody),
                    });
                }
            } catch (const AException& e) {
                ALogger::err("Diary") << "sleepingConsolidation can't parse " << e;
                goto naxyi;
            }

	    // since we have written refined diary entries, we don't need
	    // old ones.
	    for (const auto& fileStem : fileNamesToRemove) {
		auto file = pathTo(fileStem);
		if (file.isRegularFileExists()) {
		    file.removeFile();
		}
	    }
        }
    }
    reachedMaxSleepTime:
    reload();
}
