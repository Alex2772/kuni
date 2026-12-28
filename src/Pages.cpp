//
// Pages: cards stored in the `pages` subfolder of the diary vault. See Pages.h.
//

#include "Pages.h"

#include "Diary.h"
#include "util/publish_file.h"

#include <algorithm>

#include "AUI/Common/AByteBuffer.h"
#include "AUI/IO/AFileInputStream.h"
#include "AUI/IO/AFileOutputStream.h"
#include "AUI/Logging/ALogger.h"
#include "AUI/Util/kAUI.h"
#include "util/frontmatter.h"

static constexpr auto LOG_TAG = "Pages";

namespace {

/**
 * @brief The `key: value` of a dump piece header line; nullopt when the line is not such a line.
 * @details
 * The key must be an ASCII word (`[A-Za-z_][A-Za-z0-9_-]*`), matched case-insensitively; the value is the rest of
 * the line, trimmed, as written. A note line that does not have such a key (a Cyrillic word, a sentence) breaks
 * the property block here, at the only place the block can end.
 */
AOptional<std::pair<AString, std::string_view>> headerKeyValue(AStringView line) {
    auto colon = line.find(':');
    if (colon == AStringView::npos) {
        return std::nullopt;
    }
    const auto key = line.substr(0, colon).trim();
    if (key.empty()) {
        return std::nullopt;
    }
    if (key.front() != '_' && key.front() != '-' &&
        !(key.front() >= 'A' && key.front() <= 'Z') && !(key.front() >= 'a' && key.front() <= 'z')) {
        return std::nullopt;
    }
    for (char c : key.substr(1)) {
        const bool word = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
                          c == '-';
        if (!word) {
            return std::nullopt;
        }
    }
    // the keys are ASCII (`Page:`, `ID:`, `Aliases:`): AStringView::lowercase is fine for them
    return std::pair { key.trim().lowercase(), line.substr(colon + 1).trim() };
}

AOptional<std::pair<AString, std::string_view>> pageHeader(AStringView line) {
    line = line.trim();
    if (line.size() >= 4 && line.startsWith("**") && line.endsWith("**")) {
        line = line.substr(2, line.size() - 4);
    }
    return headerKeyValue(line);
}

/**
 * @brief Quotes a YAML scalar when it is not safe to write as a plain scalar.
 */
AString yamlScalar(AStringView value) {
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
        return AString(value);   // already a quoted YAML scalar, as a hand in Obsidian wrote it: as is
    }
    auto isPlainChar = [](char c) {
        const auto uc = static_cast<unsigned char>(c);
        if (uc >= 0x80) {
            return true;   // a byte of a multi-byte UTF-8 sequence (Cyrillic, etc)
        }
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '_' ||
               c == '-' || c == '.' || c == '@' || c == '+' || c == '/' || c == '(' || c == ')';
    };
    bool plain = !value.empty() && value.front() != '-' && !value.endsWith(':') && !value.contains(": ") &&
                 !value.contains(" #");
    if (plain) {
        for (char c : value) {
            if (!isPlainChar(c)) {
                plain = false;
                break;
            }
        }
    }
    if (plain) {
        return AString(value);
    }
    AString quoted = "\"";
    for (char c : value) {
        quoted += c;
        if (c == '"') {
            quoted += c;   // YAML escapes a quote by doubling it
        }
    }
    return quoted + "\"";
}

/**
 * @brief The property value of a comma-separated list, as it is written on disk: a flow list, each item safe.
 * @details
 * A piece may write `listeners: Лиса, Белка`; on disk it becomes `listeners: [Лиса, Белка]` — the same list to
 * Obsidian, one line, boring YAML.
 */
AString flowListValue(AStringView value) {
    AStringVector items;
    for (const auto& item : AString(value).split(',')) {
        auto trimmed = item.trim();
        if (!trimmed.empty()) {
            items << yamlScalar(trimmed);
        }
    }
    return "[{}]"_format(items.join(", "));
}

/**
 * @brief True when the property value reads as a list already on disk: a flow list, as written or as a previous
 *       save rendered it.
 */
bool isFlowList(AStringView value) { return value.starts_with('[') && value.ends_with(']'); }

bool isListValue(AStringView value) { return value.contains(',') || isFlowList(value); }

}   // namespace

AVector<Pages::Page> Pages::list() const {
    AVector<Page> result;
    if (!directory().isDirectoryExists()) {
        return result;
    }
    for (const auto& path : directory().listDir()) {
        if (!path.isRegularFileExists() || path.extension() != "md") {
            continue;
        }
        auto text = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(path)));
        result << parseFile(path.filenameWithoutExtension(), text);
    }
    std::sort(result.begin(), result.end(), [](const Page& a, const Page& b) { return a.title < b.title; });
    return result;
}

AOptional<AString> Pages::Page::property(AStringView key) const {
    const auto foldedKey = AString(key).lowercase();
    for (auto it = properties.rbegin(); it != properties.rend(); ++it) {
        if (it->key.lowercase() == foldedKey) {
            return it->value;
        }
    }
    return std::nullopt;
}

AOptional<std::int64_t> Pages::Page::id() const {
    if (auto value = property("id")) {
        return util::parseFrontmatterInt(*value);
    }
    return std::nullopt;
}

AOptional<Pages::Page> Pages::byId(std::int64_t id) const {
    for (const auto& page : list()) {
        if (page.id() == id) {
            return page;
        }
    }
    return std::nullopt;
}

void Pages::save(const Page& page) const {
    const auto fileName = Diary::sanitizeFileName(page.title);
    if (fileName.empty()) {
        ALogger::warn(LOG_TAG) << "can't save a page: the title contains no usable characters";
        return;
    }
    directory().makeDirs();

    Page toWrite = page;
    for (const auto& existing : list()) {
        const bool sameTitle = existing.title == toWrite.title;
        const bool sameId = toWrite.id() && existing.id() == *toWrite.id();
        if (sameTitle || sameId) {
            // a replacement merges the properties: what the piece does not mention keeps its old value, a
            // property the piece mentions replaces its old value, an empty value removes it
            AVector<Property> merged = existing.properties;
            for (const auto& property : toWrite.properties) {
                const auto foldedKey = property.key.lowercase();
                merged.erase(std::remove_if(merged.begin(), merged.end(),
                                            [&](const Property& old) { return old.key.lowercase() == foldedKey; }),
                             merged.end());
                if (!property.value.empty()) {
                    merged << property;
                }
            }
            toWrite.properties = std::move(merged);
            break;   // one page is replaced: the first match by title or key, as findPage resolves
        }
    }

    // pages are her working notes: a page with the same title or the same key replaces the old one
    for (const auto& existing : list()) {
        const bool sameTitle = existing.title == toWrite.title;
        const bool sameId = toWrite.id() && existing.id() == *toWrite.id();
        if ((!sameTitle && !sameId) || existing.fileName == fileName) {
            continue;   // same file: the write below replaces it in place
        }
        auto staleFile = directory() / "{}.md"_format(existing.fileName);
        if (staleFile.isRegularFileExists()) {
            ALogger::info(LOG_TAG) << "page \"" << toWrite.title << "\" replaces \"" << existing.title << "\"";
            staleFile.removeFile();
        }
    }
    AFileOutputStream(directory() / "{}.md"_format(fileName)) << serialize(toWrite);
    if (mOnSaved) {
        mOnSaved();
    }
}

void Pages::create(const Page& page) const {
    if (bodySize(page.note) > MAX_BODY_CODEPOINTS) {
        throw AException("Page body exceeds {} characters"_format(MAX_BODY_CODEPOINTS));
    }
    directory().makeDirs();
    util::publishFile(directory() / (Diary::sanitizeFileName(page.title) + ".md"), serialize(page), false);
    if (mOnSaved) {
        mOnSaved();
    }
}

std::size_t Pages::bodySize(AStringView body) {
    return std::ranges::count_if(body.bytes(), [](unsigned char ch) { return (ch & 0xC0) != 0x80; });
}

AString Pages::stripWriteHeaders(AStringView text, bool keepFirst) {
    const auto lines = text.split('\n');
    AStringVector kept;
    char fence = '\0';
    bool stripped = false;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const auto line = lines[i].trim();
        if (line.startsWith("```") || line.startsWith("~~~")) {
            if (!fence) {
                fence = line.front();
            } else if (fence == line.front()) {
                fence = '\0';
            }
        }
        if (!fence && (!keepFirst || i != 0) && i + 1 < lines.size()) {
            const auto page = pageHeader(line);
            const auto mode = pageHeader(lines[i + 1]);
            const auto operation = mode && mode->first == "mode" ? AString(mode->second).lowercase() : AString {};
            if (page && page->first == "page" && !page->second.empty() &&
                (operation == "append" || operation == "full-overwrite" || operation == "create")) {
                stripped = true;
                ++i;
                while (i + 1 < lines.size()) {
                    const auto field = pageHeader(lines[i + 1]);
                    if (!field || (field->first != "id" && field->first != "revision" && field->first != "aliases")) {
                        break;
                    }
                    ++i;
                }
                continue;
            }
        }
        kept << AString(lines[i]);
    }
    return stripped ? kept.join("\n") : AString(text);
}

Pages::WriteBodyResult Pages::writeBody(const Page& current, AStringView body, bool append) const {
    const auto path = directory() / (current.fileName + ".md");
    if (!path.isRegularFileExists()) {
        return WriteBodyResult::STALE;
    }
    const auto raw = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(path)));
    if (current.revision != "{:016x}"_format(EmbeddingStore::fingerprint(raw))) {
        return WriteBodyResult::STALE;
    }
    const auto addition = AString(body.trim());
    if (addition.empty()) {
        return WriteBodyResult::UNCHANGED;
    }
    AString result;
    if (append) {
        const auto paragraphs = "\n\n" + AString(current.note.trim()) + "\n\n";
        if (paragraphs.contains("\n\n" + addition + "\n\n")) {
            return WriteBodyResult::UNCHANGED;
        }
        if (bodySize(current.note.trim()) + 2 + bodySize(addition) > MAX_BODY_CODEPOINTS) {
            return WriteBodyResult::TOO_LARGE;
        }
        result = raw;
        result += AStringView(raw).ends_with("\n\n") ? "" : raw.endsWith('\n') ? "\n" : "\n\n";
    } else {
        if (current.note.trim() == addition) {
            return WriteBodyResult::UNCHANGED;
        }
        if (bodySize(addition) > MAX_BODY_CODEPOINTS) {
            return WriteBodyResult::TOO_LARGE;
        }
        auto rawBody = AStringView(raw).bytes();
        if (auto fm = util::findFrontmatter(rawBody)) {
            rawBody = fm->body;
        }
        const auto first = rawBody.find_first_not_of(" \t\n\r");
        const bool hasHeading = first != std::string_view::npos && rawBody[first] == '#';
        auto beforeNote = rawBody.data() - raw.data();
        if (hasHeading) {
            const auto headingEnd = rawBody.find('\n', first);
            beforeNote += headingEnd == std::string_view::npos ? rawBody.size() : headingEnd + 1;
        }
        result = AString(AStringView(raw).substr(0, beforeNote));
        if (!result.empty() && !result.endsWith('\n')) {
            result += '\n';
        }
        if (!hasHeading) {
            result += "# {}\n"_format(current.title);
        }
    }
    util::publishFile(path, result + addition + "\n");
    if (mOnSaved) {
        mOnSaved();
    }
    return WriteBodyResult::WRITTEN;
}

bool Pages::isPagePiece(AStringView piece) {
    auto lines = piece.split('\n');
    if (lines.empty()) {
        return false;
    }
    if (auto kv = pageHeader(lines.first())) {
        return kv->first == "page";
    }
    return false;
}

AOptional<Pages::Page> Pages::fromPiece(AStringView piece) {
    Page page;
    auto lines = piece.split('\n');
    if (lines.empty()) {
        return std::nullopt;
    }

    // `Page: <title>` is required on the very first line
    auto first = pageHeader(lines.first());
    if (!first || first->first != "page") {
        return std::nullopt;
    }
    if (first->second.empty()) {
        ALogger::warn(LOG_TAG) << "a page piece was rejected: empty title";
        return std::nullopt;
    }
    page.title = AString(first->second);

    // the property block: any number of `key: value` lines right after the `Page:` line; the first line that is
    // not such a line starts the note, so a note line that merely looks like a property stays in the note
    std::size_t noteStart = 1;
    for (; noteStart < lines.size(); ++noteStart) {
        auto kv = headerKeyValue(lines[noteStart]);
        if (!kv) {
            break;
        }
        const auto value = AString(kv->second);
        if (kv->first == "id") {
            page.properties.erase(std::remove_if(page.properties.begin(), page.properties.end(),
                                                 [](const Property& p) { return p.key == "id"; }),
                                  page.properties.end());
            page.properties << Property { .key = "id", .value = value };
        } else if (kv->first == "aliases") {
            for (const auto& alias : value.split(',')) {
                auto trimmed = alias.trim();
                if (!trimmed.empty()) {
                    page.aliases << std::move(trimmed);
                }
            }
        } else {
            page.properties.erase(std::remove_if(page.properties.begin(), page.properties.end(),
                                                 [&](const Property& p) { return p.key.lowercase() == kv->first; }),
                                  page.properties.end());
            page.properties << Property { .key = AString(kv->first), .value = value };
        }
    }

    // the rest of the piece is the note, stored verbatim
    AString note;
    for (; noteStart < lines.size(); ++noteStart) {
        if (!note.empty()) {
            note += '\n';
        }
        note += lines[noteStart];
    }
    page.note = std::move(note);
    return page;
}

AString Pages::serialize(const Page& page) {
    AString out = "---\n";
    for (const auto& property : page.properties) {
        if (property.value.empty()) {
            continue;   // an empty value removes the property: nothing is written
        }
        if (isListValue(property.value)) {
            // an already-flow value is written as is (idempotent); a piece's comma list becomes the flow form
            out += "{}: {}\n"_format(property.key,
                                     isFlowList(property.value) ? property.value : flowListValue(property.value));
        } else {
            out += "{}: {}\n"_format(property.key, yamlScalar(property.value));
        }
    }
    if (!page.aliases.empty()) {
        out += "aliases:\n";
        for (const auto& alias : page.aliases) {
            out += "  - {}\n"_format(yamlScalar(alias));
        }
    }
    out += "---\n";
    out += "# {}\n"_format(page.title);
    if (!page.note.empty()) {
        out += page.note;
        if (!out.endsWith('\n')) {
            out += "\n";
        }
    }
    return out;
}

Pages::Page Pages::parseFile(AString fileStem, AStringView text) {
    Page page;
    page.fileName = std::move(fileStem);
    page.revision = "{:016x}"_format(EmbeddingStore::fingerprint(text));
    std::string_view body = text;

    if (auto fm = util::findFrontmatter(text)) {
        body = fm->body;
        std::size_t pos = 0;
        bool inAliasesList = false;   // block items of `aliases:` feed the interpreted alias list
        AString pendingListKey;       // a custom `key:` line whose items follow as `  - item` lines
        AStringVector pendingListItems;
        auto flushPendingList = [&]() {
            if (pendingListKey.empty()) {
                return;
            }
            // // Alex2772 (12 Dec 2026): a hand-edited block list survives as the same list of items, rewritten
            // in the flow form — the same property to Obsidian, which collapses lists to the flow form itself.
            AString flow;
            for (const auto& item : pendingListItems) {
                if (!flow.empty()) {
                    flow += ", ";
                }
                flow += yamlScalar(item);
            }
            page.properties.erase(std::remove_if(page.properties.begin(), page.properties.end(),
                                                 [&](const Property& p) {
                                                     return p.key.lowercase() == pendingListKey.lowercase();
                                                 }),
                                  page.properties.end());
            page.properties << Property { .key = pendingListKey, .value = "[{}]"_format(flow) };
            pendingListKey = {};
            pendingListItems = {};
        };
        while (pos < fm->lines.size()) {
            auto eol = fm->lines.find('\n', pos);
            auto line = util::stripCarriageReturn(fm->lines.substr(pos, std::min(eol, fm->lines.size()) - pos));
            auto colon = line.find(':');
            bool consumed = false;
            if (colon != std::string_view::npos) {
                auto key = util::unquote(util::trimAscii(line.substr(0, colon)));
                auto value = util::trimAscii(line.substr(colon + 1));
                if (!key.empty() && key.front() != '-') {   // `- x: y` is a list item, not a property line
                    // a new key ends whatever block list was being consumed
                    inAliasesList = false;
                    flushPendingList();
                    if (key == "id") {
                        page.properties.erase(std::remove_if(page.properties.begin(), page.properties.end(),
                                                             [](const Property& p) { return p.key == "id"; }),
                                              page.properties.end());
                        page.properties << Property { .key = "id", .value = AString(value) };
                        consumed = true;
                    } else if (key == "aliases") {
                        if (!value.empty()) {
                            // flow form: `aliases: [a, b]` or a single value (Obsidian may collapse the list)
                            auto flow = value;
                            if (flow.front() == '[' && flow.back() == ']') {
                                flow = flow.substr(1, flow.size() - 2);
                            }
                            for (const auto& item : AString(flow).split(',')) {
                                auto alias = AString(util::unquote(util::trimAscii(std::string_view(item.bytes()))));
                                if (!alias.empty()) {
                                    page.aliases << std::move(alias);
                                }
                            }
                        } else {
                            // block form: the items (`  - name`) are consumed on the following lines
                            inAliasesList = true;
                        }
                        consumed = true;
                    } else if (value.empty()) {
                        // possibly a custom block list; the items are consumed on the following lines
                        pendingListKey = AString(key);
                        pendingListItems = {};
                        consumed = true;
                    } else {
                        page.properties.erase(std::remove_if(page.properties.begin(), page.properties.end(),
                                                             [&](const Property& p) {
                                                                 return p.key.lowercase() == AString(key).lowercase();
                                                             }),
                                              page.properties.end());
                        page.properties << Property { .key = AString(key), .value = AString(value) };
                        consumed = true;
                    }
                }
            }
            if (!consumed) {
                if (inAliasesList) {
                    if (auto item = util::blockListItem(line)) {
                        auto alias = AString(util::unquote(util::trimAscii(*item)));
                        if (!alias.empty()) {
                            page.aliases << std::move(alias);
                            consumed = true;
                        }
                    }
                    if (!consumed) {
                        inAliasesList = false;
                    }
                } else if (!pendingListKey.empty()) {
                    if (auto item = util::blockListItem(line)) {
                        pendingListItems << AString(util::unquote(util::trimAscii(*item)));
                        consumed = true;
                    } else {
                        flushPendingList();
                    }
                }
                if (!consumed) {
                    // not a property line: the diary stores nothing for it (a mangled hand edit; Obsidian does
                    // not produce those)
                    ALogger::warn(LOG_TAG) << "page \"" << page.fileName << "\": a frontmatter line is not a "
                                           << "property and is not kept: " << line;
                }
            }
            if (eol == std::string_view::npos) {
                break;
            }
            pos = eol + 1;
        }
        flushPendingList();
    }

    // the first non-blank line of the body is the `# <title>` heading; the rest is the note
    std::size_t pos = 0;
    for (;;) {
        if (pos >= body.size()) {
            break;
        }
        auto eol = body.find('\n', pos);
        auto line = util::stripCarriageReturn(body.substr(pos, std::min(eol, body.size()) - pos));
        if (!util::isBlankLine(line)) {
            if (line.starts_with('#')) {
                // strip the leading markdown decoration, as Diary::titleFromBody does
                while (!line.empty() &&
                       (line.front() == '#' || line.front() == '*' || util::isSpaceAscii(line.front()))) {
                    line.remove_prefix(1);
                }
                page.title = AString(util::trimAscii(line));
                const auto noteBegin = eol == std::string_view::npos ? body.size() : eol + 1;
                page.note = AString(body.substr(noteBegin)).trim('\n');
            } else {
                // a hand-written page without a heading: the file stem is the title, the whole body is the note
                page.title = page.fileName;
                page.note = AString(body).trim('\n');
            }
            break;
        }
        if (eol == std::string_view::npos) {
            break;
        }
        pos = eol + 1;
    }
    if (page.title.empty()) {
        page.title = page.fileName;
    }
    return page;
}
