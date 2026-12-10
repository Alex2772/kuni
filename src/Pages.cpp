//
// Pages: cards of people, chats and topics stored in the `pages` subfolder of the diary vault. See Pages.h.
//

#include "Pages.h"

#include "Diary.h"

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
 * @brief The `key: value` of a dump piece header line; nullopt when the line is not a header line.
 */
AOptional<std::pair<AString, std::string_view>> headerKeyValue(AStringView line) {
    auto colon = line.find(':');
    if (colon == AStringView::npos) {
        return std::nullopt;
    }
    // the keys are ASCII (`Page:`, `ID:`, `Aliases:`): AStringView::lowercase is fine for them
    return std::pair { line.substr(0, colon).trim().lowercase(), line.substr(colon + 1).trim() };
}

/**
 * @brief Quotes a YAML scalar when it is not safe to write as a plain scalar.
 */
AString yamlScalar(AStringView value) {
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

AOptional<Pages::Page> Pages::byId(std::int64_t id) const {
    for (const auto& page : list()) {
        if (page.id == id) {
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

    // pages are her working notes: a page with the same title or the same id replaces the old one
    for (const auto& existing : list()) {
        const bool sameTitle = existing.title == page.title;
        const bool sameId = page.id && existing.id == *page.id;
        if ((!sameTitle && !sameId) || existing.fileName == fileName) {
            continue;   // same file: the write below replaces it in place
        }
        auto staleFile = directory() / "{}.md"_format(existing.fileName);
        if (staleFile.isRegularFileExists()) {
            ALogger::info(LOG_TAG) << "page \"" << page.title << "\" replaces \"" << existing.title << "\"";
            staleFile.removeFile();
        }
    }
    AFileOutputStream(directory() / "{}.md"_format(fileName)) << serialize(page);
}

bool Pages::isPagePiece(AStringView piece) {
    auto lines = piece.split('\n');
    if (lines.empty()) {
        return false;
    }
    if (auto kv = headerKeyValue(lines.first())) {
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
    auto first = headerKeyValue(lines.first());
    if (!first || first->first != "page") {
        return std::nullopt;
    }
    if (first->second.empty()) {
        ALogger::warn(LOG_TAG) << "a page piece was rejected: empty title";
        return std::nullopt;
    }
    page.title = AString(first->second);

    // optional `ID:` and `Aliases:` header lines (in any order); the first unrecognized line starts the note
    std::size_t noteStart = 1;
    for (; noteStart < lines.size(); ++noteStart) {
        auto kv = headerKeyValue(lines[noteStart]);
        if (!kv) {
            break;
        }
        if (kv->first == "id") {
            if (kv->second.empty()) {
                continue;
            }
            if (kv->second.size() > 18) {
                ALogger::warn(LOG_TAG) << "page \"" << page.title << "\": the id is dropped (too long)";
                continue;
            }
            if (auto id = util::parseFrontmatterInt(kv->second)) {
                page.id = *id;
            } else {
                ALogger::warn(LOG_TAG) << "page \"" << page.title << "\": non-numeric id \"" << AString(kv->second)
                                       << "\" is dropped";
            }
        } else if (kv->first == "aliases") {
            for (const auto& alias : AString(kv->second).split(',')) {
                auto trimmed = alias.trim();
                if (!trimmed.empty()) {
                    page.aliases << std::move(trimmed);
                }
            }
        } else {
            break;   // the note begins here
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
    if (page.id) {
        out += "id: {}\n"_format(*page.id);
    }
    if (!page.aliases.empty()) {
        out += "aliases:\n";
        for (const auto& alias : page.aliases) {
            out += "  - {}\n"_format(yamlScalar(alias));
        }
    }
    for (const auto& line : page.extraFrontmatter) {
        out += line + "\n";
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
    std::string_view body = text;

    bool inAliasesList = false;
    if (auto fm = util::findFrontmatter(text)) {
        body = fm->body;
        std::size_t pos = 0;
        while (pos < fm->lines.size()) {
            auto eol = fm->lines.find('\n', pos);
            auto line = util::stripCarriageReturn(fm->lines.substr(pos, std::min(eol, fm->lines.size()) - pos));
            auto colon = line.find(':');
            bool consumed = false;
            if (colon != std::string_view::npos) {
                auto key = util::unquote(util::trimAscii(line.substr(0, colon)));
                auto value = util::trimAscii(line.substr(colon + 1));
                if (key != "aliases") {
                    inAliasesList = false;
                }
                if (key == "id") {
                    if (auto id = util::parseFrontmatterInt(value)) {
                        page.id = *id;
                    }
                    consumed = true;
                } else if (key == "aliases") {
                    if (!value.empty()) {
                        inAliasesList = false;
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
                }
                if (!consumed) {
                    page.extraFrontmatter << AString(line);
                }
            }
            if (eol == std::string_view::npos) {
                break;
            }
            pos = eol + 1;
        }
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
