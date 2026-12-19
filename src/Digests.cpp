//
// Digests: the digest pyramid over diary entries stored in the `digests` subfolder of the diary vault. See Digests.h.
//

#include "Digests.h"

#include "Diary.h"

#include <algorithm>
#include <sys/stat.h>

#include "AUI/Common/AByteBuffer.h"
#include "AUI/IO/AFileInputStream.h"
#include "AUI/Logging/ALogger.h"
#include "AUI/Traits/parallel.h"
#include "AUI/Util/kAUI.h"
#include "util/cosine_similarity.h"
#include "util/frontmatter.h"
#include "util/relatedness_key.h"
#include "util/visible_text.h"

static constexpr auto LOG_TAG = "Digests";

namespace {

/**
 * @brief Lowercases ASCII bytes, leaving multi-byte UTF-8 sequences untouched.
 * @details
 * Digest ids are ASCII (`digest-L1-0003`) but the file stems may carry Cyrillic titles; a per-byte
 * fold of bytes < 0x80 is always UTF-8-safe.
 */
AString foldAscii(AStringView s) {
    AString result;
    result.reserve(s.size());
    for (char c : s) {
        const auto uc = static_cast<unsigned char>(c);
        result += uc >= 'A' && uc <= 'Z' ? static_cast<char>(uc - 'A' + 'a') : c;
    }
    return result;
}

/**
 * @brief A "lowercase name" of a digest for lookup: the id or the file stem, trimmed of a `.md` suffix and folded.
 */
AString lookupKey(AStringView id) {
    auto trimmed = AString(id.trim());
    if (trimmed.endsWith(".md")) {
        trimmed = AString(AStringView(trimmed).substr(0, trimmed.length() - 3));
    }
    return foldAscii(trimmed);
}

/**
 * @brief Targets of the `[[wikilinks]]` of a text, in order of occurrence, without duplicates.
 * @details
 * `[[target|alias]]` and `[[target#heading]]` cite the same `target`.
 */
AVector<AString> wikilinkTargets(AStringView text) {
    AVector<AString> result;
    const auto bytes = text.bytes();
    for (auto pos = bytes.find("[["); pos != std::string_view::npos;) {
        const auto end = bytes.find("]]", pos + 2);
        if (end == std::string_view::npos) {
            break;
        }
        auto target = AString(bytes.substr(pos + 2, end - pos - 2));
        if (auto bar = target.find('|'); bar != AString::NPOS) {
            target = AString(AStringView(target).substr(0, bar).trim());
        }
        if (auto anchor = target.find('#'); anchor != AString::NPOS) {
            target = AString(AStringView(target).substr(0, anchor).trim());
        }
        target = target.trim();
        pos = bytes.find("[[", end + 2);
        if (target.empty() || result.contains(target)) {
            continue;
        }
        result << std::move(target);
    }
    return result;
}

/**
 * @brief Level of a hand-written digest whose name encodes none: one more than the lowest level among its source
 *        digests; 1 when it has no sources or its sources are entries.
 * @details
 * A source digest's own name carries its level (`digest-L2-0010 Лиса Хитрюга`), so no lookup is needed.
 */
int levelFromSources(const AStringVector& sources) {
    int lowest = 0;
    for (const auto& source : sources) {
        // the id of a source digest is its name up to the first space
        const auto name = AStringView(source);
        const auto space = name.find(' ');
        const auto level = Digests::levelFromId(space == AStringView::NPOS ? name : name.substr(0, space));
        if (level > 0 && (lowest == 0 || level < lowest)) {
            lowest = level;
        }
    }
    return lowest + 1;
}

/**
 * @brief Cache key of the digests folder: its modification time, nanosecond-precise where the platform provides it.
 * @details
 * A directory's mtime changes when files are added to, removed from or renamed in it, so a re-indexing by the
 * offline tool is noticed right away. The nanosecond part matters when a note lands within the same wall-clock
 * second as the previous read: the second-resolution field alone would miss the change until the TTL expires. A
 * missing folder keys as zero, exactly as APath::stat() reports it. APath::stat() is private in AUI (its public
 * fileModifyTime() is second-resolution only), so POSIX stat() is called directly here (the nanosecond field is
 * st_mtim on Linux, st_mtimespec on Apple).
 */
std::int64_t digestsDirMtimeKey(const APath& dir) {
#if AUI_PLATFORM_WIN
    return static_cast<std::int64_t>(APathView(dir).fileModifyTime());
#else
    struct stat s = {};
    if (::stat(dir.toStdString().c_str(), &s) != 0) {
        return 0;
    }
#if defined(__APPLE__)
    const auto& mtime = s.st_mtimespec;
#else
    const auto& mtime = s.st_mtim;
#endif
    return static_cast<std::int64_t>(mtime.tv_sec) * 1'000'000'000 + static_cast<std::int64_t>(mtime.tv_nsec);
#endif
}

/**
 * @brief The diary entry a digest link cites: by note name (tolerantly, the way Obsidian resolves links), then by
 *        bare legacy id for digits-shaped links.
 * @return pointer into the cached listing, valid while `diary` is alive; null when no entry is cited.
 */
const Diary::EntryEx* entryForLink(const Diary& diary, AStringView link) {
    if (const auto* entry = diary.entryByNoteName(link)) {
        return entry;
    }
    if (!Digests::isAllDigits(link)) {
        return nullptr;
    }
    // a bare id cites a legacy-named entry; the note name of a migrated one is different
    for (const auto& entry : diary.list()) {
        if (entry.id == link) {
            return &entry;
        }
    }
    return nullptr;
}

/**
 * @brief The digest a link cites, answered from a prebuilt lookup index ({@link buildDigestLookup}).
 */
const Digests::Digest* digestForLink(const AMap<AString, const Digests::Digest*>& byKey, AStringView link) {
    const auto it = byKey.find(lookupKey(link));
    return it == byKey.end() ? nullptr : it->second;
}

/**
 * @brief A lookup index over a digest listing: a link resolves to the first digest of the listing that claims it
 *        through its id or its file name — the same precedence {@link Digests::findIn} answers with, in O(1).
 */
AMap<AString, const Digests::Digest*> buildDigestLookup(const AVector<Digests::Digest>& digests) {
    AMap<AString, const Digests::Digest*> byKey;
    for (const auto& digest : digests) {
        byKey.emplace(lookupKey(digest.id), &digest);
        byKey.emplace(lookupKey(digest.fileName), &digest);
    }
    return byKey;
}

/**
 * @brief Classifies the sources of one digest against the diary and a prebuilt digest lookup index.
 * @details
 * The one classification path {@link Digests::classifySources} answers through: a link to an entry or a digest is
 * a source, a dangling link that has the shape of a note name is a missing source, anything else is an entity
 * link of the text and no source at all.
 */
AVector<Digests::Source> classifyDigestSources(const Diary& diary,
                                               const AMap<AString, const Digests::Digest*>& byKey,
                                               const Digests::Digest& digest) {
    AVector<Digests::Source> result;
    result.reserve(digest.links.size());
    for (const auto& link : digest.links) {
        if (const auto* entry = entryForLink(diary, link)) {
            result << Digests::Source { .link = link,
                                        .kind = Digests::Source::Kind::ENTRY,
                                        .id = entry->id,
                                        .noteName = entry->fileStemOrId(),
                                        .title = Diary::titleFromBody(entry->freeformBody) };
            continue;
        }
        if (const auto* sourceDigest = digestForLink(byKey, link)) {
            result << Digests::Source { .link = link,
                                        .kind = Digests::Source::Kind::DIGEST,
                                        .id = sourceDigest->id,
                                        .noteName = sourceDigest->fileName,
                                        .level = sourceDigest->level,
                                        .title = sourceDigest->title };
            continue;
        }
        if (Digests::shapedLikeEntry(link) || Digests::shapedLikeDigest(link)) {
            // a dangling link in the shape of a note name: it pointed at a note that no longer exists; anything
            // else names an entity of the text and is no source at all
            result << Digests::Source { .link = link,
                                        .kind = Digests::Source::Kind::MISSING,
                                        .noteName = link };
        }
    }
    return result;
}

}   // namespace

AString Digests::embeddingInput(AStringView title, AStringView text) {
    // the vector describes what a reader sees: the [[…]] markup stripped, the same rule the Python builder embeds
    // by. The trimming makes the form canonical for parsed notes and for the builder's in-memory copies alike.
    AString result = util::visibleText(util::trimAscii(title));
    result += "\n";
    result += util::visibleText(util::trimAscii(text));
    return result;
}

bool Digests::isSourcesHeading(AStringView line) {
    if (line.empty() || line.front() != '#') {
        return false;
    }
    auto heading = line;
    while (!heading.empty() && (heading.front() == '#' || util::isSpaceAscii(heading.front()))) {
        heading.remove_prefix(1);
    }
    return foldAscii(heading).trim() == "sources";
}

AVector<Digests::Source> Digests::classifySources(const Diary& diary, const AVector<Digest>& digests,
                                                  const Digest& digest) {
    return diary.digests().classifiedSources(diary, digests, digest);
}

AVector<Digests::Source> Digests::classifiedSources(const Diary& diary, const AVector<Digest>& digests,
                                                    const Digest& digest) const {
    std::unique_lock lock(mCache->mutex);
    refreshListingLocked();
    if (!mCache->sourcesBuilt) {
        buildSourcesLocked(diary);
    }
    if (auto it = mCache->sources.find(digest.id); it != mCache->sources.end() && it->second.links == digest.links) {
        return it->second.sources;
    }
    // a digest outside the listing (a hand-built one, a test fixture): classified against the caller's listing
    return classifyDigestSources(diary, buildDigestLookup(digests), digest);
}

void Digests::buildSourcesLocked(const Diary& diary) const {
    const auto byKey = buildDigestLookup(mCache->listing);
    for (const auto& digest : mCache->listing) {
        mCache->sources[digest.id] = ClassifiedSources {
          .links = digest.links,
          .sources = classifyDigestSources(diary, byKey, digest),
        };
    }
    mCache->sourcesBuilt = true;
}

AVector<Digests::Digest> Digests::list() const {
    std::unique_lock lock(mCache->mutex);
    refreshListingLocked();
    return mCache->listing;
}

void Digests::refreshListingLocked() const {
    const auto mtimeKey = digestsDirMtimeKey(directory());
    if (mCache->listingLoaded && mtimeKey == mCache->listingMtimeKey &&
        std::chrono::steady_clock::now() - mCache->listingLoadedAt < CACHE_TTL) {
        return;
    }
    mCache->listing = readListing();
    // the classified sources answer for the listing they were resolved over: dropped with it
    mCache->sources.clear();
    mCache->sourcesBuilt = false;
    mCache->listingMtimeKey = mtimeKey;
    mCache->listingLoadedAt = std::chrono::steady_clock::now();
    mCache->listingLoaded = true;
#ifdef AUI_TESTS_MODULE
    ++mCache->listingReads;
#endif
}

AVector<Digests::Digest> Digests::readListing() const {
    AVector<Digest> result;
    if (!directory().isDirectoryExists()) {
        return result;
    }
    for (const auto& path : directory().listDir()) {
        if (!path.isRegularFileExists() || path.extension() != "md") {
            continue;
        }
        auto text = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(path)));
        auto digest = parseFile(path.filenameWithoutExtension(), text);
        if (!digest) {
            continue;   // not a digest; the reason is already logged
        }
        result << std::move(*digest);
    }
    std::sort(result.begin(), result.end(), [](const Digest& a, const Digest& b) {
        if (a.level != b.level) {
            return a.level < b.level;
        }
        return a.id < b.id;
    });
    return result;
}

AOptional<Digests::Digest> Digests::find(AStringView id) const {
    return findIn(list(), id);
}

AOptional<Digests::Digest> Digests::findIn(const AVector<Digest>& digests, AStringView id) {
    const auto requested = lookupKey(id);
    if (requested.empty()) {
        return std::nullopt;
    }
    for (const auto& digest : digests) {
        if (lookupKey(digest.id) == requested || lookupKey(digest.fileName) == requested) {
            return digest;
        }
    }
    return std::nullopt;
}

AFuture<AVector<Digests::DigestAndRelatedness>> Digests::related(Diary& diary, const std::valarray<double>& queryVector,
                                                                 std::size_t maxCount) const {
    struct Scored {
        Digest digest;
        AFuture<double> relatedness;
    };
    AVector<Scored> scored;
    for (auto& digest : list()) {
        // the embedding text is the note content as a reader sees it: the [[…]] markup stripped (embeddingInput,
        // the same rule the Python builder embeds by), the heading line followed by the digest text; the future is
        // created before the digest is moved into Scored, so its eager start reads the intact digest
        auto relatedness = relatednessOf(diary, digest.id, embeddingInput(digest.title, digest.text), queryVector,
                                         directory() / (digest.fileName + ".md"));
        scored << Scored { .digest = std::move(digest), .relatedness = std::move(relatedness) };
    }
    AVector<DigestAndRelatedness> result;
    result.reserve(scored.size());
    for (auto& s : scored) {
        co_await s.relatedness;
        result << DigestAndRelatedness { .digest = std::move(s.digest), .relatedness = *s.relatedness };
    }
    auto maxCountCappedIt = result.begin() + std::min(maxCount, result.size());
    std::partial_sort(result.begin(), maxCountCappedIt, result.end(), [](const DigestAndRelatedness& a, const DigestAndRelatedness& b) {
        // the same quantised key the entry order uses (util/relatedness_key.h): the endpoint is not
        // bit-reproducible and a re-embed moves the value at about 1e-7, which must not swap two digests
        // that print equal
        const auto aRank = util::relatednessKey(a.relatedness);
        const auto bRank = util::relatednessKey(b.relatedness);
        if (aRank != bRank) {
            return aRank > bRank;
        }
        // exact ties fall to the digest id, deterministically, instead of whichever way the
        // directory happened to be read
        return a.digest.id > b.digest.id;
    });
    result.erase(maxCountCappedIt, result.end());
    co_return result;
}

AOptional<std::valarray<double>> Digests::cachedEmbedding(AStringView id, std::size_t dimension,
                                                           std::uint64_t inputFingerprint) const {
    std::unique_lock lock(mCache->mutex);
    if (auto it = mCache->embeddings.find(AString(id));
        it != mCache->embeddings.end() && it->second.vector.size() == dimension &&
        it->second.fingerprint == inputFingerprint) {
        return it->second.vector;   // copied out under the mutex, used without it
    }
    return std::nullopt;
}

void Digests::cacheEmbedding(AStringView id, std::valarray<double> embedding, std::uint64_t inputFingerprint) const {
    std::unique_lock lock(mCache->mutex);
    mCache->embeddings[AString(id)] = CachedEmbedding { .vector = std::move(embedding),
                                                        .fingerprint = inputFingerprint };
}

AFuture<double> Digests::relatednessOf(Diary& diary, AString id, AString embeddingText,
                                       const std::valarray<double>& queryVector, APath notePath) const {
    const auto inputFingerprint = EmbeddingStore::fingerprint(embeddingText);
    if (auto cached = cachedEmbedding(id, queryVector.size(), inputFingerprint)) {
        auto task = AUI_THREADPOOL_X [&queryVector, vector = std::move(*cached)] {
            return (util::cosine_similarity(queryVector, vector) + 1.0) / 2.0;
        };
        co_return co_await task;
    }
    auto result = co_await diary.embedAndRelatedness(id, std::move(embeddingText), queryVector, std::move(notePath));
    if (result.embedding.size() != 0) {
        // the freshly obtained vector is remembered together with the input it was computed over, so the next
        // search needs neither the sidecar store nor the embedding endpoint for this digest; storedPrecision
        // keeps the cache in the float32 precision the sidecar and every later query read
        cacheEmbedding(id, EmbeddingStore::storedPrecision(std::move(result.embedding)), inputFingerprint);
    }
    co_return result.relatedness;
}

AOptional<Digests::Digest> Digests::parseFile(AString fileStem, AStringView text) {
    // Alex2772 (10 Dec 2026): a digest cites its sources as [[wikilinks]] under "## Sources", not as ids in a
    // frontmatter: the diary is read as an Obsidian vault, and the model should meet links in one form everywhere.
    // A frontmatter added by hand in Obsidian is skipped: only the body is interpreted, nothing is read from it.
    // the digest id is the file stem up to the first space; the title falls back to the rest of the stem. Both are
    // copied out before the stem is moved into the digest: a moved-from stem dangles the view for short
    // (small-buffer) names.
    auto stem = AStringView(fileStem);
    const auto spacePos = stem.find(' ');
    Digest digest;
    digest.id = AString(spacePos == std::string_view::npos ? stem : stem.substr(0, spacePos));
    const auto stemTitle =
        AString(util::trimAscii(spacePos == std::string_view::npos ? std::string_view {} : stem.substr(spacePos + 1)));
    digest.fileName = std::move(fileStem);
    if (digest.id.empty()) {
        ALogger::warn(LOG_TAG) << "a note with an empty digest id is skipped";
        return std::nullopt;
    }

    // the body splits at the "## Sources" heading: everything before it is title + text, the wikilinks of the
    // section are the sources; without the heading the whole body is the text
    AStringView textPart;
    AStringView sourcesSection;
    const auto body = [&]() -> AStringView {
        if (auto fm = util::findFrontmatter(text)) {
            return AStringView(fm->body);
        }
        return text;
    }();
    bool sourcesFound = false;
    {
        std::size_t pos = 0;
        while (pos < body.size()) {
            auto eol = body.find('\n', pos);
            auto line = util::stripCarriageReturn(body.substr(pos, std::min(eol, body.size()) - pos));
            if (isSourcesHeading(line)) {
                textPart = body.substr(0, pos);
                sourcesSection = eol == AStringView::NPOS ? AStringView {} : body.substr(eol + 1);
                sourcesFound = true;
                break;
            }
            if (eol == std::string_view::npos) {
                break;
            }
            pos = eol + 1;
        }
    }
    if (!sourcesFound) {
        textPart = body;
    }

    // every [[link]] of the body is a candidate (what each names — a source, a missing note or an entity link —
    // is decided by Digests::classifySources against the listings); the `## Sources` section is only a convention
    // of the offline builder for the human reader, the parser does not depend on it
    digest.links = wikilinkTargets(textPart);
    for (const auto& target : wikilinkTargets(sourcesSection)) {
        if (!digest.links.contains(target)) {
            digest.links << target;
        }
    }
    digest.level = Digests::levelFromId(digest.id);
    if (digest.level == 0) {
        digest.level = levelFromSources(digest.links);
    }

    // the first non-blank line of the text part is the `# <title>` heading; the rest is the digest text, verbatim
    std::size_t bodyPos = 0;
    for (;;) {
        if (bodyPos >= textPart.size()) {
            break;
        }
        auto eol = textPart.find('\n', bodyPos);
        auto line = util::stripCarriageReturn(textPart.substr(bodyPos, std::min(eol, textPart.size()) - bodyPos));
        if (!util::isBlankLine(line)) {
            if (line.starts_with('#')) {
                auto heading = line;
                while (!heading.empty() &&
                       (heading.front() == '#' || heading.front() == '*' || util::isSpaceAscii(heading.front()))) {
                    heading.remove_prefix(1);
                }
                // the title is the visible text: the builder may write the heading as `# [[Куни]] …`, the link
                // markup is not part of the title (the same rule as pyramid_build.strip_links)
                digest.title = util::visibleText(util::trimAscii(heading));
                const auto textBegin = eol == std::string_view::npos ? textPart.size() : eol + 1;
                digest.text = AString(util::trimAscii(textPart.substr(textBegin)));
            } else {
                // a hand-written digest without a heading: the whole text part is the text
                digest.text = AString(util::trimAscii(textPart));
            }
            break;
        }
        if (eol == std::string_view::npos) {
            break;
        }
        bodyPos = eol + 1;
    }
    if (digest.title.empty()) {
        digest.title = util::visibleText(stemTitle);
    }
    if (digest.title.empty()) {
        digest.title = digest.id;
    }
    return digest;
}
