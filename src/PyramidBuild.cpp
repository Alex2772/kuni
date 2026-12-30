//
// PyramidBuild: the binary builds the digest pyramid itself (the former external Python builder). One request to
// the diary LLM endpoint per cluster, the answer parsed and its [[markup]] guarded, the note written next to its
// sidecar embedding. See PyramidBuild.h.
//

#include "PageResolver.h"
#include "PyramidBuild.h"

#include "Digests.h"
#include "Diary.h"
#include "EmbeddingStore.h"
#include "PyramidFailedCache.h"
#include "config.h"
#include "prompts.h"
#include "tools/page_common.h"
#include "util/file_mtime.h"
#include "util/frontmatter.h"
#include "util/publish_file.h"
#include "util/visible_text.h"
#include "util/tokenize.h"
#include "util/stop_words.h"

#include <AUI/Common/AByteBuffer.h>
#include <AUI/IO/AFileInputStream.h>
#include <AUI/IO/AFileOutputStream.h>
#include <AUI/Logging/ALogger.h>
#include <AUI/Util/kAUI.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <numeric>
#include <random>
#include <string_view>

static constexpr auto LOG_TAG = "PyramidBuild";

extern std::default_random_engine gRandomEngine;   // defined in AppBase.cpp

namespace pyramid {

namespace {

// the same constants the Python builder used
constexpr int MAX_ATTEMPTS = 3;         // temperature-0 attempts before a digest is given up on
constexpr std::size_t PER_SOURCE_CAP = 2500;   // codepoints of one source in the prompt
constexpr std::size_t PROMPT_CAP = 11000;      // total codepoints of the sources in the prompt
constexpr std::size_t BODY_CAP = 1200;         // digest body cap: "at most about 1200 characters"
constexpr std::size_t TITLE_CAP = 80;
constexpr std::size_t GLOSSARY_CAP = 6000;     // codepoints of the pages block in the prompt
constexpr std::size_t GLOSSARY_ALIASES_SHOWN = 5;

/**
 * @brief Codepoints of a UTF-8 string (the unit the Python builder capped its texts in).
 */
std::size_t codepointLength(std::string_view s) {
    std::size_t count = 0;
    for (const auto c : s) {
        count += (static_cast<unsigned char>(c) & 0xC0) != 0x80;   // a continuation byte never starts a codepoint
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
 * @brief A "lowercase name" for the loose "is this heading the Sources section" check (digest ids are ASCII).
 */
AString foldAscii(AStringView s) {
    AString result;
    result.reserve(s.size());
    for (const auto c : s.bytes()) {
        const auto uc = static_cast<unsigned char>(c);
        result += uc >= 'A' && uc <= 'Z' ? static_cast<char>(uc - 'A' + 'a') : c;
    }
    return result;
}

bool isSourcesHeadingLine(AStringView line) {
    if (line.empty() || line.front() != '#') {
        return false;
    }
    auto heading = line;
    while (!heading.empty() && (heading.front() == '#' || util::isSpaceAscii(heading.front()))) {
        heading.remove_prefix(1);
    }
    return foldAscii(heading).trim() == "sources";
}

// ---------------------------------------------------------------- [[wikilink]] markup

struct LinkMatch {
    std::size_t end = 0;      // one past the closing ]]
    std::string_view target;  // the part before the vertical bar
    std::string_view alias;   // the visible part, when the vertical bar is there
    bool hasAlias = false;
};

/**
 * @brief The [[target]] or [[target|alias]] match at exactly `start` (the LINK regex of the Python builder).
 */
AOptional<LinkMatch> matchLinkAt(std::string_view line, std::size_t start) {
    if (start + 2 > line.size() || line.substr(start, 2) != "[[") {
        return std::nullopt;
    }
    std::size_t i = start + 2;
    while (i < line.size() && line[i] != ']' && line[i] != '|') {
        ++i;
    }
    if (i == start + 2) {   // no target characters at all
        return std::nullopt;
    }
    LinkMatch match;
    match.target = line.substr(start + 2, i - start - 2);
    if (i < line.size() && line[i] == '|') {
        std::size_t j = i + 1;
        while (j < line.size() && line[j] != ']') {
            ++j;
        }
        if (j + 1 >= line.size() || line[j + 1] != ']') {
            return std::nullopt;
        }
        match.hasAlias = true;
        match.alias = line.substr(i + 1, j - i - 1);
        match.end = j + 2;
    } else {
        if (i + 1 >= line.size() || line[i + 1] != ']') {
            return std::nullopt;
        }
        match.end = i + 2;
    }
    return match;
}

/**
 * @brief A matched link is valid: no [[ inside, target and visible part non-blank.
 */
bool isValidLink(const LinkMatch& match) {
    const auto blank = [](std::string_view s) {
        for (const auto c : s) {
            if (!util::isSpaceAscii(c)) {
                return false;
            }
        }
        return true;
    };
    return !blank(match.target) && !(match.hasAlias && blank(match.alias)) &&
           match.target.find("[[") == std::string_view::npos && match.alias.find("[[") == std::string_view::npos;
}

/**
 * @brief End (exclusive) of the broken fragment that starts at line[start] == '[[': through the last ']' with no
 *       '[' between it and the '[[' (the rest of the line when there is no ']' at all).
 */
std::size_t brokenEnd(std::string_view line, std::size_t start) {
    std::size_t end = line.size();
    std::size_t pos = start + 2;
    for (;;) {
        const auto close = line.find(']', pos);
        if (close == std::string_view::npos) {
            break;
        }
        if (line.substr(start + 2, close - start - 2).find('[') == std::string_view::npos) {
            end = close + 1;
        }
        pos = close + 1;
    }
    return end;
}

/**
 * @brief The broken fragments of a text's [[…]] markup, empty when every link parses: every [[ must have its ]]
 *       on the same line, no [[ inside a link, target and visible part non-blank.
 * @details
 * The gate every digest answer passes before it is kept: a model that drops the closing brackets ([[Zion],
 * [[z1fiRka]Anya]) must never reach a note, and temperature 0 would reproduce the breakage, which is why the one
 * retry heats to 0.1.
 */
AVector<AString> brokenLinks(AStringView text) {
    AVector<AString> problems;
    for (const auto& line : text.split('\n')) {
        const auto bytes = AStringView(line).bytes();
        std::size_t pos = 0;
        for (;;) {
            const auto start = bytes.find("[[", pos);
            if (start == std::string_view::npos) {
                break;
            }
            const auto match = matchLinkAt(bytes, start);
            if (match && isValidLink(*match)) {
                pos = match->end;
            } else {
                problems << AString(bytes.substr(start, brokenEnd(bytes, start) - start));
                pos = start + 2;
            }
        }
    }
    return problems;
}

/**
 * @brief How many `[[…]]` links a text carries (any target).
 */
std::size_t countWikilinks(AStringView text) {
    std::size_t count = 0;
    for (auto pos = text.bytes().find("[["); pos != std::string_view::npos;
         pos = text.bytes().find("[[", pos + 2)) {
        ++count;
    }
    return count;
}

bool isOneToken(std::string_view s) {
    if (s.empty()) {
        return false;
    }
    for (const auto c : s) {
        if (util::isSpaceAscii(c) || c == '[' || c == ']' || c == '|') {
            return false;
        }
    }
    return true;
}

/**
 * @brief The conservative mechanical repair of broken markup: '[[name]' with a one-token name becomes '[[name]]' —
 *       unambiguous; anything else broken loses its brackets and pipes and keeps its words in order as plain text
 *       ('[[z1fiRka]Anya]' -> 'z1fiRka Anya'): a lost link is better than a wrong one. Clean text passes through
 *       unchanged; the result always validates.
 */
AString repairLinks(AStringView text) {
    if (brokenLinks(text).empty()) {
        return AString(text);
    }
    AStringVector lines;
    for (const auto& line : text.split('\n')) {
        const auto bytes = AStringView(line).bytes();
        AString repaired;
        std::size_t pos = 0;
        for (;;) {
            const auto start = bytes.find("[[", pos);
            if (start == std::string_view::npos) {
                repaired += AString(bytes.substr(pos));
                break;
            }
            const auto match = matchLinkAt(bytes, start);
            if (match && isValidLink(*match)) {
                repaired += AString(bytes.substr(pos, match->end - pos));
                pos = match->end;
                continue;
            }
            const auto end = brokenEnd(bytes, start);
            repaired += AString(bytes.substr(pos, start - pos));
            auto inner = bytes.substr(start + 2, end - start - 2);
            while (!inner.empty() && inner.back() == ']') {
                inner.remove_suffix(1);
            }
            if (isOneToken(inner)) {
                repaired += "[[{}]]"_format(AString(inner));
            } else {
                AString plain;
                bool pendingSpace = false;
                for (const auto c : inner) {
                    if (c == '[' || c == ']' || c == '|') {
                        pendingSpace = true;   // the brackets go, their place collapses into one space
                        continue;
                    }
                    if (util::isSpaceAscii(c)) {
                        pendingSpace = true;
                        continue;
                    }
                    if (pendingSpace && !plain.empty()) {
                        plain += ' ';
                    }
                    pendingSpace = false;
                    plain += c;
                }
                repaired += plain;
            }
            pos = end;
        }
        lines << std::move(repaired);
    }
    return lines.join("\n");
}

AString withoutBrackets(AStringView text) {
    AString result;
    for (const auto c : text.bytes()) {
        if (c != '[' && c != ']') {
            result += c;
        }
    }
    return result;
}

// ---------------------------------------------------------------- the answer of one digest

struct DigestAnswer {
    AString title;
    AString body;
};

bool isBulletLine(std::string_view line) {
    std::size_t i = 0;
    while (i < line.size() && util::isSpaceAscii(line[i])) {
        ++i;
    }
    if (i >= line.size()) {
        return false;
    }
    if (line[i] == '-' || line[i] == '*') {
        ++i;
    } else if (i + 3 <= line.size() && line.substr(i, 3) == "\xE2\x80\xA2") {
        i += 3;   // the bullet character
    } else if (line[i] >= '0' && line[i] <= '9') {
        while (i < line.size() && line[i] >= '0' && line[i] <= '9') {
            ++i;
        }
        if (i >= line.size() || (line[i] != '.' && line[i] != ')')) {
            return false;
        }
        ++i;
    } else {
        return false;
    }
    return i < line.size() && util::isSpaceAscii(line[i]);
}

AString collapseWhitespace(AStringView s) {
    AString result;
    bool pendingSpace = false;
    for (const auto c : s.bytes()) {
        if (util::isSpaceAscii(c)) {
            pendingSpace = true;
            continue;
        }
        if (pendingSpace && !result.empty()) {
            result += ' ';
        }
        pendingSpace = false;
        result += c;
    }
    return result;
}

/**
 * @brief -> (title, body) or nullopt. Title from the first heading (or a short first line), body = bullets.
 * @details
 * The links are left as the model wrote them: they are normalized against the pages (and every bare page name is
 * linked) only after the markup guard has blessed the text.
 */
AOptional<DigestAnswer> parseAnswer(AStringView raw) {
    // a view into `raw` (alive in the caller), copied at once: AStringView::trim() only trims spaces and would
    // otherwise leave us a view into a temporary
    auto text = AString(util::trimAscii(AStringView(raw)));
    if (text.startsWith("```")) {
        auto rest = AStringView(text).substr(3);
        for (const auto* language : { "markdown", "md" }) {
            if (rest.startsWith(language)) {
                rest.remove_prefix(std::strlen(language));
                break;
            }
        }
        while (!rest.empty() && util::isSpaceAscii(rest.front())) {
            rest.remove_prefix(1);
        }
        text = AString(rest);
    }
    if (text.endsWith("```")) {
        auto rest = AStringView(text);
        while (!rest.empty() && util::isSpaceAscii(rest.back())) {
            rest.remove_suffix(1);
        }
        if (rest.endsWith("```")) {
            rest.remove_suffix(3);
            while (!rest.empty() && util::isSpaceAscii(rest.back())) {
                rest.remove_suffix(1);
            }
        }
        text = AString(rest);
    }

    AStringVector lines;
    for (const auto& line : text.split('\n')) {
        if (!util::isBlankLine(line)) {
            auto stripped = AStringView(line);
            while (!stripped.empty() && util::isSpaceAscii(stripped.back())) {
                stripped.remove_suffix(1);
            }
            lines << AString(stripped);
        }
    }
    if (lines.empty()) {
        return std::nullopt;
    }

    std::size_t current = 0;
    AString title;
    if (lines.first().startsWith('#')) {
        auto heading = AStringView(lines.first());
        while (!heading.empty() && heading.front() == '#') {
            heading.remove_prefix(1);
        }
        title = AString(util::trimAscii(heading));
        current = 1;
    }
    auto collectBullets = [&](std::size_t from) {
        AVector<AStringView> bullets;
        for (std::size_t i = from; i < lines.size(); ++i) {
            if (isBulletLine(lines[i])) {
                bullets << AStringView(lines[i]);
            }
        }
        return bullets;
    };
    auto bullets = collectBullets(current);
    if (title.empty() && lines.size() > 1 && bullets.empty() && codepointLength(lines.first()) <= TITLE_CAP) {
        title = AString(util::trimAscii(AStringView(lines.first())));   // a title without the '#'
        current = 1;
        bullets = collectBullets(current);
    }
    if (title.empty() || bullets.size() < 2) {
        return std::nullopt;
    }

    AStringVector bodyLines;   // keep whole bullets, cap the length
    std::size_t total = 0;
    for (const auto& bullet : bullets) {
        const auto length = codepointLength(bullet) + 1;
        if (total + length > BODY_CAP) {
            break;
        }
        bodyLines << AString(bullet);
        total += length;
    }
    title = collapseWhitespace(util::visibleText(title));
    title = AString(util::trimAscii(AStringView(truncateCodepoints(title, TITLE_CAP))));
    return DigestAnswer { .title = std::move(title), .body = bodyLines.join("\n") };
}

/**
 * @brief True when the answer's first non-blank line is a heading: what {@link parseAnswer} takes the title from.
 */
bool hasHeadingLine(AStringView raw) {
    for (const auto& line : raw.split('\n')) {
        if (util::isBlankLine(line)) {
            continue;
        }
        return util::trimAscii(AStringView(line)).starts_with('#');
    }
    return false;
}

// The heading fallback (see buildOne): a substantive answer is at least this many visible codepoints; a body
// shorter than the body floor carries the whole answer instead (the title sentence stays in it, a lost digest
// reads worse than a duplicated sentence).
constexpr std::size_t FALLBACK_MIN_ANSWER_CP = 80;
constexpr std::size_t FALLBACK_MIN_BODY_CP = 40;

/**
 * @brief The conservative digest for an answer that never grew a heading: the title is the answer's first
 *       sentence trimmed to a heading length, the body is the text after it (or the whole answer when almost
 *       nothing is left).
 * @details
 * The measured failures were prose paragraphs of 144–210 codepoints about one-line near-identical sources — real
 * content, correctly refusing to invent bullets. An answer below {@link FALLBACK_MIN_ANSWER_CP} is a stub and
 * never gets here (the caller checks); "just a restatement of a title" fails the same bar.
 */
AOptional<DigestAnswer> conservativeAnswer(AStringView raw) {
    const auto text = util::trimAscii(raw);
    std::size_t sentenceEnd = AString::NPOS;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto c = text[i];
        if (c == '.' || c == '!' || c == '?' || c == '\n') {
            sentenceEnd = i;
            break;
        }
    }
    if (sentenceEnd == AString::NPOS) {
        return std::nullopt;   // one sentence only: there is nothing to put under the title
    }
    auto title = collapseWhitespace(util::visibleText(text.substr(0, sentenceEnd)));
    while (!title.empty() && (title.back() == '.' || title.back() == '!' || title.back() == '?')) {
        title.pop_back();
    }
    title = AString(util::trimAscii(AStringView(truncateCodepoints(title, TITLE_CAP))));
    if (title.empty()) {
        return std::nullopt;
    }
    const auto rest = util::trimAscii(AStringView(text).substr(sentenceEnd + 1));
    const auto body =
      codepointLength(util::visibleText(rest)) >= FALLBACK_MIN_BODY_CP ? AString(rest) : AString(text);
    return DigestAnswer { .title = std::move(title),
                          .body = AString(truncateCodepoints(body, BODY_CAP)) };
}

// ---------------------------------------------------------------- the prompts

// Prefer pages mentioned in the sources. The same glossary budget also covers disambiguation hints.
AString pagesBlock(const AVector<Pages::Page>& pages, const PageResolver& resolver, AStringView sourcesText,
                   std::size_t budget) {
    if (pages.empty()) {
        return {};
    }
    const auto folded = Diary::foldedNoteName(sourcesText);
    const auto mentioned = [&](AStringView name) {
        return !name.empty() && page_tools::mentionsWholeName(folded.bytes(), Diary::foldedNoteName(name).bytes());
    };
    AVector<std::size_t> ordered;
    for (std::size_t i = 0; i < pages.size(); ++i) {
        if (!resolver.ambiguous(pages[i].title)) {
            ordered << i;
        }
    }
    std::stable_partition(ordered.begin(), ordered.end(), [&](std::size_t index) {
        const auto& page = pages[index];
        return mentioned(page.title) || std::ranges::any_of(page.aliases, mentioned);
    });
    AString block =
      "Страницы, которые уже есть (название страницы — другие имена). Для них ставь в ссылке точно название страницы:";
    std::size_t total = codepointLength(block);
    for (const auto index : ordered) {
        const auto& page = pages[index];
        AString line = "- {}"_format(page.title);
        AStringVector aliases;
        for (const auto& alias : page.aliases) {
            const auto owner = resolver.resolve(alias);
            if (owner && *owner == index) {
                aliases << alias;
                if (aliases.size() == GLOSSARY_ALIASES_SHOWN) {
                    break;
                }
            }
        }
        if (!aliases.empty()) {
            line = "- {} — {}"_format(page.title, aliases.join(", "));
        }
        const auto length = codepointLength(line);
        if (total + length + 1 > budget) {
            break;
        }
        block += '\n';
        block += line;
        total += length + 1;
    }
    return block;
}

/**
 * @brief The system prompt of a digest: the level picks the prompt file, the glossary of pages is inserted before
 *       the answer format (the link rules send the model to that list for exact titles).
 */
AString systemPromptFor(int level, const AString& block, std::size_t sourceCount) {
    const auto& base = level <= 1 ? prompts().pyramidBuild : prompts().pyramidBuildHigher;
    AString result = base;
    if (!block.empty()) {
        auto anchorPos = base.bytes().find("\n\nOutput format:");
        if (anchorPos == std::string_view::npos) {
            anchorPos = base.bytes().find("\n\nФормат ответа:");
        }
        if (anchorPos != std::string_view::npos) {
            result = base.substr(0, anchorPos);
            result += "\n\n";
            result += block;
            result += base.substr(anchorPos);
        }
        // the prompt file lost the anchor: no glossary, the same as in the Python builder
    }
    if (sourceCount == 1) {
        // a lone source is a digest of one entry (the nightly build digests a leftover alone); the format block
        // above asks for 5-10 bullets, which one entry cannot give, and the parser keeps a note only with at
        // least two
        result +=
          "\n\nFor a single source, use a heading for its topic and 2–4 short bullets covering its concrete facts.";
    }
    return result;
}

/**
 * @brief Date of an entry id (unix seconds, UTC) for the "### источник" header; empty for a digest id.
 */
AString sourceDate(AStringView id) {
    if (!Digests::isAllDigits(id)) {
        return {};
    }
    const auto seconds = AString(id).toLong();
    if (!seconds.hasValue()) {
        return {};
    }
    const std::chrono::sys_seconds moment { std::chrono::seconds { *seconds } };
    const auto day = std::chrono::year_month_day { std::chrono::floor<std::chrono::days>(moment) };
    return "{}-{:02d}-{:02d}"_format(int(day.year()), unsigned(day.month()), unsigned(day.day()));
}

AString digestIdFor(int level, int n) { return "digest-L{}-{:04}"_format(level, n); }

/**
 * @brief Today's UTC date, the give-up cache's last-failed stamp.
 */
AString utcToday() {
    const auto day = std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now());
    const std::chrono::year_month_day ymd { day };
    return "{}-{:02d}-{:02d}"_format(int(ymd.year()), unsigned(ymd.month()), unsigned(ymd.day()));
}

// ---------------------------------------------------------------- the sources of one digest

struct Item {
    /**
     * @brief Identity the level below is tracked by: an entry id (level 1) or a digest id (higher levels).
     */
    AString id;

    /**
     * @brief The note name the digest's `## Sources` section cites this source by.
     */
    AString noteName;

    /**
     * @brief The text fed to the model: an entry body, or a digest text without its Sources section.
     */
    AString body;
};

/**
 * @brief The user message: one "### источник <id> (<date>)" header per source, bodies capped per source and in
 *       total so a 12-member cluster still fits the context. A source that does not fit is truncated, never
 *       dropped: every source of the cluster walks into the prompt and into the note's `## Sources` section.
 */
AString buildPrompt(const AVector<Item>& sources) {
    const auto per = std::min<std::size_t>(
      PER_SOURCE_CAP, std::max<std::size_t>(1200, PROMPT_CAP / std::max<std::size_t>(sources.size(), 1)));
    AString prompt;
    AMap<AString, AString> seenDigests;
    std::size_t total = 0;
    for (const auto& source : sources) {
        if (source.id.startsWith("digest-")) {
            const auto [it, first] = seenDigests.try_emplace(source.body, source.id);
            if (!first) {
                prompt += "\n\n### источник {}\nДублирует {}."_format(source.id, it->second);
                continue;
            }
        }
        auto body = truncateCodepoints(util::trimAscii(AStringView(source.body)), per);
        if (total + codepointLength(body) > PROMPT_CAP) {
            body = truncateCodepoints(body, std::max<std::size_t>(400, PROMPT_CAP - total));
        }
        total += codepointLength(body);
        if (!prompt.empty()) {
            prompt += "\n\n";
        }
        const auto date = sourceDate(source.id);
        prompt += "### источник {}{}\n{}"_format(source.id, date.empty() ? "" : " ({})"_format(date), body);
    }
    return prompt;
}

bool isForbiddenInName(char c) {
    constexpr std::string_view FORBIDDEN = "#/\\:*?\"<>|#^[]\n\r\t";
    return FORBIDDEN.find(c) != std::string_view::npos;
}

/**
 * @brief The visible part of a digest file name: the title with the file-name-hostile characters collapsed into
 *       spaces ("без названия" when nothing survives).
 */
AString cleanFilename(AStringView title) {
    AString name;
    bool pendingSpace = false;
    for (const auto c : title.bytes()) {
        if (isForbiddenInName(c) || util::isSpaceAscii(c)) {
            pendingSpace = true;
            continue;
        }
        if (pendingSpace && !name.empty()) {
            name += ' ';
        }
        pendingSpace = false;
        name += c;
    }
    name = AString(util::trimAscii(AStringView(truncateCodepoints(name, TITLE_CAP))));
    return name.empty() ? "без названия" : name;
}

/**
 * @brief The note in the format the reader expects (src/Digests.h): `# <title>`, the text, then `## Sources` with
 *       one `[[<note name>]]` per source; a source without a note becomes a plain line, because a dangling
 *       wikilink in Obsidian creates a note when clicked.
 */
AString digestMarkdown(AStringView title, AStringView body, const AVector<Item>& sources,
                       const AMap<AString, AString>& noteNames) {
    AString out = "# {}\n\n{}\n\n## Sources\n"_format(title, body);
    for (const auto& source : sources) {
        if (auto it = noteNames.find(source.id); it != noteNames.end()) {
            out += "- [[{}]]\n"_format(it->second);
        } else {
            out += "- записи {} больше нет\n"_format(source.id);
        }
    }
    return out;
}

// ---------------------------------------------------------------- the shared state of a run

class Budget {
public:
    explicit Budget(double limitSeconds) : mLimit(limitSeconds) {}

    /**
     * @brief True when the summed request time reached the budget (an unlimited budget is never exhausted).
     */
    [[nodiscard]]
    bool exhausted() const {
        std::unique_lock lock(mMutex);
        return mLimit > 0 && mSpent >= mLimit;
    }

    void add(double seconds) {
        std::unique_lock lock(mMutex);
        mSpent += seconds;
    }

private:
    mutable std::mutex mMutex;
    double mLimit;
    double mSpent = 0.0;
};

/**
 * @brief A digest note left in the output folder by a previous run.
 */
struct ResumedNote {
    AString id;
    AString fileName;
    int level = 0;
    int n = 0;
    AString title;
    AString text;

    /**
     * @brief The wikilink targets of the `## Sources` section, as written.
     */
    AStringVector sources;

    /**
     * @brief Every `[[wikilink]]` of the note, wherever it sits — the reader counts each one that names an entry
     *       or a digest as a source, and so does the nightly build's coverage check.
     */
    AStringVector links;
};

struct DigestRow {
    AString id;
    AString fileName;
    AString title;
    AString text;
};

struct Ctx {
    Diary& diary;
    IOpenAIChat& openAI;

    /**
     * @brief The chat endpoint of this run: the override with the configured bearer key, else the config
     *       ({@link effectiveLlm}).
     */
    EndpointAndModel llm;
    APath digestsDir;
    EmbeddingStore& store;
    const AVector<Pages::Page>& pages;
    Budget& budget;
    AMap<AString, AString>& noteNames;   // id -> note name of what a digest's Sources section can cite
    AMap<AString, DigestRow>& allDigests;   // every digest the output folder holds, this run's included
    memory_updates::Index memoryUpdates;
    AMap<int, AStringVector> writtenDigests;
};

// ---------------------------------------------------------------- model access

struct ChatResult {
    AString content;
    double seconds = 0.0;

    /**
     * @brief The request never produced an answer (timeout, connection, HTTP error): a transport failure, as
     *       opposed to an answer that came back and was rejected.
     */
    bool threw = false;
};

/**
 * @brief One request to the diary endpoint. A first attempt keeps temperature 0 (reproducible builds); the one
 *       retry after a broken answer heats to 0.1, which the same model answers differently. A failed or timed out
 *       request is retried like an unparseable answer, and its time counts toward the budget all the same.
 */
AFuture<ChatResult> chatOnce(Ctx& ctx, AString systemPrompt, AString userPrompt, float temperature) {
    const auto started = std::chrono::steady_clock::now();
    ChatResult result;
    try {
        IOpenAIChat::Params params {
          .systemPrompt = std::move(systemPrompt),
          .maxOutputTokens = 800,
          .config = ctx.llm,
          .reasoningEffort = "off",   // serialized as reasoning_effort: none, the value the Python builder sent
          .temperature = temperature,
        };
        IOpenAIChat::Session messages;
        messages << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER,
                                           .content = std::move(userPrompt) };
        auto response = co_await ctx.openAI.chat(std::move(params), std::move(messages));
        result.content = response.choices.at(0).message.content;
    } catch (const AException& e) {
        result.threw = true;
        ALogger::warn(LOG_TAG) << "chat request failed: " << e.getMessage();
    }
    result.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    ctx.budget.add(result.seconds);
    co_return result;
}

AFuture<std::valarray<double>> embedText(Ctx& ctx, AString text) {
    try {
        co_return co_await ctx.openAI.embedding(IOpenAIChat::Params { .config = config().embedding },
                                                std::move(text));
    } catch (const AException& e) {
        ALogger::warn(LOG_TAG) << "embedding failed: " << e.getMessage();
        co_return std::valarray<double> {};
    }
}

std::valarray<double> normalized(std::valarray<double> vector) {
    const auto norm = std::sqrt((vector * vector).sum());
    if (norm > 0) {
        vector /= norm;
    }
    return vector;
}

// ---------------------------------------------------------------- one digest

struct DigestOutcome {
    bool ok = false;
    bool budgetStopped = false;

    /**
     * @brief Requests spent on the digest, the heated retry included; 0 when the budget stop landed before it.
     */
    int attempts = 0;

    /**
     * @brief The kept text came from the heated retry (0/1) — temperature 0 kept reproducing the breakage.
     */
    int linksRetried = 0;

    /**
     * @brief Links the model wrote (after the normalization against the pages).
     */
    int linksModel = 0;

    /**
     * @brief Links the code added over the model's (every bare occurrence of an existing page's title).
     */
    int linksCode = 0;

    /**
     * @brief Broken fragments the mechanical repair fixed; 0 when the markup was clean or the retry saved it.
     */
    int linksRepaired = 0;

    /**
     * @brief The kept text came through the heading fallback with a conservative title (0/1): the model never
     *       wrote a heading, the heated retry did not parse either, and the answer was substantive enough to
     *       take with the first sentence as the title. A stub stays a content failure.
     */
    int titleFallback = 0;

    double seconds = 0.0;

    /**
     * @brief Why the digest failed: `transport` (the endpoint gave no answer) or `format` (an answer came back
     *       and was rejected); empty when built or budget-stopped.
     */
    AString failReason;

    AString id;
    AString fileName;
    AString title;
    AString body;
    AVector<memory_updates::Record> updates;
    bool rebuilt = false;
};

/**
 * @brief Builds one digest over one cluster: the prompt, the request(s), the link guard, the embedding, the note.
 */
AFuture<DigestOutcome> buildOne(Ctx& ctx, int level, int n, const AVector<Item>& sources,
                               AOptional<Digests::Digest> existing = {}) {
    DigestOutcome outcome;
    outcome.id = existing ? existing->id : digestIdFor(level, n);
    outcome.rebuilt = existing.hasValue();

    if (existing) {
        if (auto it = ctx.memoryUpdates.digests.find(existing->id); it != ctx.memoryUpdates.digests.end()) {
            outcome.updates = it->second;
        }
    }
    for (const auto& source : sources) {
        if (auto it = ctx.memoryUpdates.direct.find(source.id); it != ctx.memoryUpdates.direct.end()) {
            memory_updates::merge(outcome.updates, it->second);
        }
        if (auto it = ctx.memoryUpdates.digests.find(source.id); it != ctx.memoryUpdates.digests.end()) {
            memory_updates::merge(outcome.updates, it->second);
        }
    }
    AVector<memory_update::Update> replacements;
    auto userPrompt = buildPrompt(sources);
    if (!outcome.updates.empty()) {
        for (const auto& record : outcome.updates) {
            if (!record.update.supplements) {
                replacements << record.update;
            }
        }
        userPrompt = "## Verified memory updates\n" + memory_updates::render(outcome.updates) + "\n" +
                     memory_update::apply(userPrompt, replacements);
    }
    const PageResolver resolver(ctx.pages);
    userPrompt = resolver.check(userPrompt).text;
    // A namesake's preview may repeat the very claim this rebuild is replacing.
    const auto hints = page_tools::ambiguityHints(ctx.diary.pages(), ctx.pages, resolver, userPrompt,
                                                  replacements.empty());
    const auto glossary = pagesBlock(ctx.pages, resolver, userPrompt, GLOSSARY_CAP - codepointLength(hints));
    auto systemPrompt = systemPromptFor(level, glossary, sources.size());
    userPrompt += hints;
    if (!outcome.updates.empty()) {
        systemPrompt += "\nVerified memory updates take precedence for current claims. Keep the chronology of "
                        "the earlier events and include their verified updates.";
    }

    AOptional<DigestAnswer> kept;
    int attempts = 0;
    bool lastThrew = false;   // the last request gave no answer: the endpoint, not the answer, is the problem
    AString lastRaw;          // the last answer, for the heading fallback below
    for (;;) {
        if (ctx.budget.exhausted()) {
            if (attempts == 0) {
                outcome.attempts = attempts;
                outcome.budgetStopped = true;   // nothing spent: the budget stop lands before this digest
                co_return outcome;
            }
            break;
        }
        auto raw = co_await chatOnce(ctx, systemPrompt, userPrompt, 0.f);
        outcome.seconds += raw.seconds;
        ++attempts;
        lastThrew = raw.threw;
        lastRaw = raw.content;
        auto parsed = parseAnswer(raw.content);
        if (!parsed.hasValue()) {
            if (attempts < MAX_ATTEMPTS) {
                continue;
            }
            break;
        }
        const auto checked = resolver.check(parsed->body);
        if (!checked.conflicts.empty() && attempts < MAX_ATTEMPTS && !ctx.budget.exhausted()) {
            userPrompt += "\nAmbiguous or contradictory links in your answer: {}. Use a verified destination "
                          "or plain text for these mentions."_format(checked.conflicts.join(", "));
            kept = std::move(*parsed);
            ++outcome.linksRetried;
            continue;
        }
        if (brokenLinks(raw.content).empty()) {
            kept = std::move(*parsed);
            break;
        }
        // Broken markup: temperature 0 would reproduce it, so the one retry heats to 0.1. Still broken, or no
        // budget for the retry: the mechanical repair — a lost link is better than a wrong one.
        kept = std::move(*parsed);
        if (!ctx.budget.exhausted()) {
            auto retry = co_await chatOnce(ctx, systemPrompt, userPrompt, 0.1f);
            outcome.seconds += retry.seconds;
            ++attempts;
            auto retried = parseAnswer(retry.content);
            if (retried.hasValue()) {
                kept = std::move(*retried);
                if (brokenLinks(retry.content).empty()) {
                    outcome.linksRetried = 1;
                    break;
                }
            }
        }
        break;
    }

    if (!kept.hasValue()) {
        // The heading fallback: before the digest is given up, an answer with real content about the sources but
        // no `# title` line gets one more attempt at temperature 0.1 — the same heat the broken-link path uses —
        // with the format instruction made explicit. An answer that comes back still heading-less but
        // substantive is taken with a conservative title. A stub never gets this far: the bar below is the one
        // the measured failures passed (144–210 codepoints of prose) and the stubs failed (18–40).
        // Alex2772 (12 Dec 2026)
        constexpr std::string_view FORMAT_REMINDER =
          "\n\nФормат ответа строго обязателен: самая первая строка — заголовок «# <тема дайджеста>», под ней не "
          "меньше двух строк-пунктов, каждая начинается с «- ». Ответ без заголовка или с меньшим числом пунктов "
          "не будет сохранён.";
        if (!ctx.budget.exhausted() && !lastThrew && !hasHeadingLine(lastRaw) &&
            codepointLength(util::visibleText(lastRaw)) >= FALLBACK_MIN_ANSWER_CP) {
            auto retry = co_await chatOnce(ctx, systemPrompt + AString(FORMAT_REMINDER), userPrompt, 0.1f);
            outcome.seconds += retry.seconds;
            ++attempts;
            auto retried = parseAnswer(retry.content);
            if (retried.hasValue()) {
                kept = std::move(*retried);
            } else if (!retry.threw && !hasHeadingLine(retry.content) &&
                       codepointLength(util::visibleText(retry.content)) >= FALLBACK_MIN_ANSWER_CP) {
                kept = conservativeAnswer(retry.content);
                if (kept.hasValue()) {
                    outcome.titleFallback = 1;
                }
            }
        }
    }
    if (!kept.hasValue()) {
        outcome.attempts = attempts;
        outcome.failReason = lastThrew ? "transport" : "format";
        ALogger::warn(LOG_TAG)
          << "L{} {:04} failed after {} attempts ({:.1f}s, {})"_format(level, n, attempts, outcome.seconds,
                                                                       outcome.failReason);
        co_return outcome;
    }

    AString title = std::move(kept->title);
    AString body = std::move(kept->body);
    if (!replacements.empty()) {
        title = memory_update::apply(title, replacements);
        body = memory_update::apply(body, replacements);
    }
    AString markedUp = title;
    markedUp += "\n";
    markedUp += body;
    if (const auto broken = brokenLinks(markedUp); !broken.empty()) {
        auto repairedTitle = repairLinks(title);
        auto repairedBody = repairLinks(body);
        AString repaired = repairedTitle;
        repaired += "\n";
        repaired += repairedBody;
        if (!brokenLinks(repaired).empty()) {   // repair_links output validates by construction; belt and braces
            repairedTitle = withoutBrackets(repairedTitle);
            repairedBody = withoutBrackets(repairedBody);
        }
        title = std::move(repairedTitle);
        body = std::move(repairedBody);
        outcome.linksRepaired = static_cast<int>(broken.size());
    }

    // the links of the text: what the model wrote is normalized against the pages, and then code links every
    // occurrence of an existing page's title the model left bare (aliases behind misc.linkify_page_aliases) — the
    // links must not depend on the model alone. The text is applied to the body only: the title line and the
    // `## Sources` section stay as they are.
    body = resolver.check(body).text;
    const auto modelLinks = countWikilinks(title) + countWikilinks(body);
    body = page_tools::linkifyPageTitles(body, ctx.pages, config().linkifyPageAliases);
    outcome.linksModel = static_cast<int>(modelLinks);
    outcome.linksCode =
      static_cast<int>(countWikilinks(title) + countWikilinks(body)) - static_cast<int>(modelLinks);

    // the vector is computed from what a reader sees: the [[…]] markup stripped. The record is born knowing its
    // input — the canonical form the digest reader reconstructs from the note (Digests::embeddingInput), so a hand
    // edit of the digest invalidates the vector, and a re-run that keeps the note reuses it.
    AString embeddingText = Digests::embeddingInput(title, body);
    const auto inputFingerprint = EmbeddingStore::fingerprint(embeddingText);
    auto embedding = co_await embedText(ctx, std::move(embeddingText));
    if (embedding.size() > 0) {
        ctx.store.store(outcome.id,
                        EmbeddingStore::Record { .wholeText = normalized(std::move(embedding)),
                                                 .inputFingerprint = inputFingerprint });
    } else {
        ALogger::warn(LOG_TAG) << "{}: embedding failed; will retry at the level transition"_format(outcome.id);
    }

    outcome.fileName = existing ? existing->fileName : "{} {}"_format(outcome.id, cleanFilename(title));
    ctx.digestsDir.makeDirs();
    const auto path = ctx.digestsDir / (outcome.fileName + ".md");
    AString markdown;
    if (!outcome.updates.empty()) {
        AStringVector ids;
        for (const auto& record : outcome.updates) {
            ids << record.id;
        }
        markdown = "---\nmemory_updates: \"{}\"\n---\n"_format(ids.join(" "));
    }
    markdown += digestMarkdown(title, body, sources, ctx.noteNames);
    util::publishFile(path, markdown);
    outcome.title = std::move(title);
    outcome.body = std::move(body);
    outcome.ok = true;
    outcome.attempts = attempts;
    co_return outcome;
}

/**
 * @brief Registers a built digest among the notes of the output folder: the rows a higher level summarises, and
 *       the note name its future readers can cite it by.
 */
void registerDigest(Ctx& ctx, int level, const DigestOutcome& outcome) {
    ctx.allDigests[outcome.id] = DigestRow { .id = outcome.id,
                                             .fileName = outcome.fileName,
                                             .title = outcome.title,
                                             .text = outcome.body };
    ctx.noteNames[outcome.id] = outcome.fileName;
    ctx.writtenDigests[level] << outcome.fileName;
    if (!outcome.updates.empty()) {
        ctx.memoryUpdates.digests[outcome.id] = outcome.updates;
    }
}

/**
 * @brief The `pyramid.digest` line of one completed digest, exactly as the full build writes it: the link counters
 *       of a built one, the attempts of a failed one; a budget-stopped one is not journaled at all.
 */
void journalDigest(const maintenance_log::Session& session, int level, const DigestOutcome& outcome) {
    if (outcome.ok) {
        maintenance_log::log(session, "pyramid.digest",
                             { .level = level,
                               .id = outcome.id,
                               .outcome = outcome.rebuilt ? "rebuilt" : "built",
                               .attempts = outcome.attempts,
                               .linksRetried = outcome.linksRetried,
                               .linksModel = outcome.linksModel,
                               .linksCode = outcome.linksCode,
                               .linksRepaired = outcome.linksRepaired,
                               .titleFallback = outcome.titleFallback,
                               .seconds = outcome.seconds });
    } else if (!outcome.budgetStopped) {
        maintenance_log::log(session, "pyramid.digest",
                             { .level = level,
                               .id = outcome.id,
                               .outcome = "failed",
                               .attempts = outcome.attempts,
                               .reason = outcome.failReason,
                               .seconds = outcome.seconds });
    }
}

// ---------------------------------------------------------------- notes left by previous runs

AOptional<int> digestNumberFromId(AStringView id) {
    constexpr std::string_view PREFIX = "digest-L";
    if (!id.starts_with(PREFIX)) {
        return std::nullopt;
    }
    const auto dash = id.find('-', PREFIX.size());
    if (dash == std::string_view::npos || dash + 1 >= id.size()) {
        return std::nullopt;
    }
    return AString(id.substr(dash + 1)).toUInt().map([](auto v) { return static_cast<int>(v); });
}

/**
 * @brief The targets of a line's `[[target]]` / `[[target|alias]]` / `[[target#heading]]` links, appended in order.
 */
void collectLinkTargets(AStringView line, AStringVector& into) {
    for (auto p = line.find("[["); p != std::string_view::npos; p = line.find("[[", p + 2)) {
        const auto end = line.find("]]", p + 2);
        if (end == std::string_view::npos) {
            break;
        }
        auto target = line.substr(p + 2, end - p - 2);
        if (auto bar = target.find('|'); bar != std::string_view::npos) {
            target = target.substr(0, bar);
        }
        if (auto anchor = target.find('#'); anchor != std::string_view::npos) {
            target = target.substr(0, anchor);
        }
        const auto trimmed = util::trimAscii(target);
        if (!trimmed.empty()) {
            into << AString(trimmed);
        }
    }
}

/**
 * @brief Parses a digest note the way this builder (and the reader) wrote it: `# <title>`, the text, `## Sources`
 *       with one wikilink per source; a frontmatter added by hand is skipped.
 */
ResumedNote parseOwnNote(AString id, AStringView content) {
    ResumedNote note;
    note.id = std::move(id);
    auto body = AStringView(content);
    if (auto frontmatter = util::findFrontmatter(content)) {
        body = frontmatter->body;
    }
    bool headingSeen = false;
    bool inSources = false;
    AStringVector textLines;
    std::size_t pos = 0;
    for (;;) {
        const auto eol = body.find('\n', pos);
        const auto line = util::stripCarriageReturn(body.substr(pos, std::min(eol, body.size()) - pos));
        collectLinkTargets(line, note.links);
        if (!headingSeen) {
            if (!line.empty() && line.front() == '#') {
                auto heading = line;
                while (!heading.empty() && (heading.front() == '#' || util::isSpaceAscii(heading.front()))) {
                    heading.remove_prefix(1);
                }
                note.title = AString(util::trimAscii(heading));
                headingSeen = true;
            }
        } else if (isSourcesHeadingLine(line)) {
            inSources = true;
        } else if (inSources) {
            collectLinkTargets(line, note.sources);
        } else {
            textLines << AString(line);
        }
        if (eol == std::string_view::npos) {
            break;
        }
        pos = eol + 1;
    }
    note.text = AString(util::trimAscii(textLines.join("\n")));
    return note;
}

/**
 * @brief Digest notes already in the output folder: an interrupted run continues with them (kept, not rebuilt).
 */
AVector<ResumedNote> scanResumedNotes(const APath& digestsDir) {
    AVector<ResumedNote> result;
    if (!digestsDir.isDirectoryExists()) {
        return result;
    }
    for (const auto& path : digestsDir.listDir()) {
        if (!path.isRegularFileExists() || path.extension() != "md") {
            continue;
        }
        const AString stem = path.filenameWithoutExtension();
        const auto space = stem.find(' ');
        const auto id =
          AString(space == AString::NPOS ? std::string_view(stem) : std::string_view(stem).substr(0, space));
        const auto level = Digests::levelFromId(id);
        const auto n = digestNumberFromId(id);
        if (level <= 0 || !n.hasValue()) {
            continue;   // not a note of this pyramid
        }
        auto text = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(path)));
        auto note = parseOwnNote(id, text);
        note.fileName = stem;
        note.level = level;
        note.n = *n;
        result << std::move(note);
    }
    std::sort(result.begin(), result.end(), [](const ResumedNote& a, const ResumedNote& b) {
        if (a.level != b.level) {
            return a.level < b.level;
        }
        return a.n < b.n;
    });
    return result;
}

/**
 * @brief The id a source link of a resumed note names: an entry by note name, a digest by its name prefix;
 *       an unresolved link stays itself (the comparison then fails, as it should).
 */
AString resolveSourceId(Diary& diary, AStringView link) {
    if (Digests::shapedLikeDigest(link)) {
        const auto space = link.find(' ');
        return AString(space == std::string_view::npos ? link : link.substr(0, space));
    }
    if (const auto* entry = diary.entryByNoteName(link)) {
        return entry->id;
    }
    return AString(link);
}

/**
 * @brief The resumed notes of one level must name exactly the members the fresh clustering gives them.
 * @details
 * The guard the Python builder had with the ids_hash of its clusters cache: clustering is deterministic, so an
 * existing note matches its cluster when and only when the diary has not changed since the note was written. A
 * mismatch means the entry set moved under a half-built pyramid, and a rebuild would silently duplicate ids with
 * different content.
 */
void verifyResumedLevel(Diary& diary, int level, const AVector<AVector<std::size_t>>& clusters,
                        const AVector<Item>& items, const AVector<ResumedNote>& resumed) {
    for (const auto& note : resumed) {
        if (note.level != level) {
            continue;
        }
        if (note.n <= 0 || static_cast<std::size_t>(note.n) > clusters.size()) {
            throw AException(
              "{}: the fresh clustering made {} clusters, the note does not fit anymore (the diary changed since "
              "the previous run). A running instance builds incrementally during sleep and leaves digests a full "
              "build cannot match: a full rebuild goes into a fresh output folder (--digests-dir)"_format(
                note.id, clusters.size()));
        }
        AVector<AString> actual;
        for (const auto& link : note.sources) {
            actual << resolveSourceId(diary, link);
        }
        AVector<AString> expected;
        for (const auto i : clusters[static_cast<std::size_t>(note.n) - 1]) {
            expected << items[i].id;
        }
        std::sort(actual.begin(), actual.end());
        std::sort(expected.begin(), expected.end());
        if (actual != expected) {
            throw AException("{}: its sources do not match the fresh clustering (the diary changed since the "
                             "previous run). A running instance builds incrementally during sleep and leaves "
                             "digests a full build cannot match: a full rebuild goes into a fresh output folder "
                             "(--digests-dir)"_format(note.id));
        }
    }
}

// ---------------------------------------------------------------- the build loop

void appendNormalizedVector(pyramid_cluster::VectorMatrix& matrix, const std::valarray<double>& vector) {
    const auto base = matrix.cells.size();
    matrix.cells.resize(base + vector.size(), 0.0f);
    const auto norm = std::sqrt((vector * vector).sum());
    for (std::size_t i = 0; i < vector.size(); ++i) {
        matrix.cells[base + i] = static_cast<float>(norm > 0 ? vector[i] / norm : vector[i]);
    }
}

// ---------------------------------------------------------------- the nightly build

/**
 * @brief One entry the builder can cluster: identity, the note name the Sources section cites it by, the body and
 *       the stored sidecar embedding. In id order, oldest first — the nightly build's "most recent" seed is the
 *       last one.
 */
struct EntryRow {
    AString id;
    AString noteName;
    AString body;
    std::valarray<double> vector;
};

/**
 * @brief What {@link loadEmbeddedEntries} found: the entries that can cluster tonight, and the two reasons the
 *       rest are not among them.
 */
struct LoadedEntries {
    AVector<EntryRow> entries;   ///< id order, oldest first.
    int skipped = 0;   ///< no stored embedding, or a stale one: an embedding could fix it (the app embeds lazily).
    int empty = 0;     ///< a header-only note: the store deliberately holds no record, and no embedding could.
};

/**
 * @brief The entries with a stored sidecar embedding, in id order. The builder never embeds entries.
 * @details
 * A record that does not describe the note's current text (a hand edit since the vector was computed) is as good
 * as absent: the builder never embeds entries, so the entry is skipped this run and re-embedded lazily by the
 * first query. An empty body is not a skip of that kind: the store deliberately holds no record for it
 * ({@link Diary::embedMissing} and {@link Diary::findEmbeddingsMissing} never embed an empty body), and no
 * embedding could fix it — counted in `empty`, so that `skipped` means only what an embedding could fix.
 */
LoadedEntries loadEmbeddedEntries(Diary& diary, const EmbeddingStore& store) {
    LoadedEntries result;
    for (const auto& entry : diary.list()) {
        if (entry.freeformBody.empty()) {
            ++result.empty;
            continue;
        }
        auto stored = store.load(entry.id);
        if (!stored || stored->wholeText.size() == 0 ||
            !EmbeddingStore::isCurrent(*stored,
                                       EmbeddingStore::fingerprint(Diary::embeddingInput(entry.freeformBody)),
                                       stored->inputFingerprint == 0
                                         ? util::modifiedAt(diary.directory() / (entry.fileStemOrId() + ".md"))
                                         : 0)) {
            ++result.skipped;
            continue;
        }
        result.entries << EntryRow {
            .id = entry.id,
            .noteName = entry.fileStemOrId(),
            .body = AString(util::trimAscii(AStringView(entry.freeformBody))),
            .vector = std::move(stored->wholeText)
        };
    }
    std::sort(result.entries.begin(), result.entries.end(), [](const EntryRow& a, const EntryRow& b) {
        if (Digests::isAllDigits(a.id) && Digests::isAllDigits(b.id)) {
            const auto left = AString(a.id).toLong().valueOr(0);
            const auto right = AString(b.id).toLong().valueOr(0);
            if (left != right) {
                return left < right;
            }
        }
        return a.id < b.id;
    });
    return result;
}

/**
 * @brief The stored sidecar vector of a digest, when it is current for the note's text; an empty vector otherwise.
 * @details
 * The same staleness rule everywhere ({@link EmbeddingStore::isCurrent}): a record that was computed over an older
 * text of the digest (a hand edit since the builder wrote it) is as good as absent.
 */
std::valarray<double> loadCurrentDigestVector(Ctx& ctx, const DigestRow& row) {
    auto stored = ctx.store.load(row.id);
    if (!stored || stored->wholeText.size() == 0 ||
        !EmbeddingStore::isCurrent(*stored,
                                   EmbeddingStore::fingerprint(Digests::embeddingInput(row.title, row.text)),
                                   stored->inputFingerprint == 0
                                     ? util::modifiedAt(ctx.digestsDir / (row.fileName + ".md"))
                                     : 0)) {
        return {};
    }
    return std::move(stored->wholeText);
}

/**
 * @brief Every entry of the vault as a name a digest's Sources section can cite, not only the ones a run clusters.
 */
AMap<AString, AString> entryNoteNames(Diary& diary) {
    AMap<AString, AString> noteNames;
    for (const auto& entry : diary.list()) {
        noteNames[entry.id] = entry.fileStemOrId();
    }
    return noteNames;
}

/**
 * @brief Appends a unit-normalized vector to the clustering matrix, unless its dimension differs from what is
 *       already there (a mixed store — an old embedding model beside a new one — cannot be clustered tonight).
 * @return false when the vector was left out.
 */
bool appendVectorForClustering(pyramid_cluster::VectorMatrix& matrix, const std::valarray<double>& vector) {
    if (vector.size() == 0 || (matrix.dimension != 0 && vector.size() != matrix.dimension)) {
        return false;
    }
    if (matrix.dimension == 0) {
        matrix.dimension = vector.size();
    }
    appendNormalizedVector(matrix, vector);
    return true;
}

/**
 * @brief The ids (entries and digests alike) that the notes of `level` name — every wikilink counts, the reader's
 *       rule. A digest built tonight can only be named by a higher level, never the other way round, so the
 *       coverage of what exists comes from the notes of previous runs alone.
 */
ASet<AString> namedIds(Diary& diary, const AVector<ResumedNote>& resumed, int level) {
    ASet<AString> ids;
    for (const auto& note : resumed) {
        if (note.level != level) {
            continue;
        }
        for (const auto& link : note.links) {
            ids.insert(resolveSourceId(diary, link));
        }
    }
    return ids;
}

/**
 * @brief The digests of one level, in number order — what a roll-up of the level below consumes.
 */
AVector<DigestRow> digestsOfLevel(const AMap<AString, DigestRow>& allDigests, int level) {
    AVector<DigestRow> rows;
    for (const auto& [id, row] : allDigests) {
        if (Digests::levelFromId(id) == level) {
            rows << row;
        }
    }
    std::sort(rows.begin(), rows.end(), [](const DigestRow& a, const DigestRow& b) {
        const auto na = digestNumberFromId(a.id).valueOr(0);
        const auto nb = digestNumberFromId(b.id).valueOr(0);
        return na < nb;
    });
    return rows;
}

/**
 * @brief The next free digest number of a level: numbering continues after the highest existing number, so an
 *       existing digest file is never touched.
 */
int nextDigestNumber(const AMap<AString, DigestRow>& allDigests, int level) {
    int max = 0;
    for (const auto& [id, row] : allDigests) {
        if (Digests::levelFromId(id) == level) {
            max = std::max(max, digestNumberFromId(id).valueOr(0));
        }
    }
    return max + 1;
}

/**
 * @brief The roll-up state of one pyramid level: the uncovered digests (no digest of the level above names them),
 *       whether a level above exists at all, and whether a roll-up is due — an intermediate level rolls up as
 *       soon as `target` uncovered digests have accumulated, the top level only past `topNotes`.
 */
struct RollUp {
    AVector<DigestRow> uncovered;
    bool aboveExists = false;
    bool due = false;
};

RollUp rollUpDueFor(Diary& diary, const AVector<ResumedNote>& resumed, const AMap<AString, DigestRow>& allDigests,
                    int level, int target, int topNotes, const ASet<AString>& pendingUpdates) {
    RollUp rollUp;
    rollUp.aboveExists = !digestsOfLevel(allDigests, level + 1).empty();
    const auto covered = namedIds(diary, resumed, level + 1);
    for (const auto& row : digestsOfLevel(allDigests, level)) {
        if (!covered.contains(row.id) && !pendingUpdates.contains(row.id)) {
            rollUp.uncovered << row;
        }
    }
    const auto count = static_cast<int>(rollUp.uncovered.size());
    rollUp.due = rollUp.aboveExists ? count >= target : count > topNotes;
    return rollUp;
}

/**
 * @brief The shared counters of one incremental run, the abort and the limit included.
 */
struct IncrementalRun {
    Ctx& ctx;
    const BuildOptions& options;
    const maintenance_log::Session& session;
    pyramid_failed::State& failedState;   // the give-up cache: loaded at the start, saved before the run returns
    int built = 0;                  // digests built by the whole run so far
    int failed = 0;
    int failedTransport = 0;        // of the failed: the endpoint gave no answer
    int failedFormat = 0;           // of the failed: an answer came back and was rejected

    /**
     * @brief Completed digests in a row whose requests got no answer, run-wide: the guard
     *       {@link BuildOptions::abortAfter} was meant for. Any answer that came back — kept or rejected —
     *       proves the endpoint alive and resets the count.
     */
    int consecutiveTransportFailures = 0;
};

/**
 * @brief One cluster of a level waiting for its digest: the number the note will carry, the members, and the
 *       give-up cache key of the membership.
 */
struct ClusterTodo {
    int n = 0;
    AVector<Item> members;

    /**
     * @brief The give-up cache has written this cluster off: it is journaled and counted, no request goes out.
     */
    bool givenUp = false;

    AString failKey;
};

/**
 * @brief Writes the give-up cache back. A cache that cannot be written costs the counters — the next nights
 *       retry the clusters again — never the run itself.
 */
void saveGiveUpState(const IncrementalRun& run) {
    if (run.options.dryRun) {
        return;   // a dry run makes no outcomes: nothing to write back
    }
    try {
        pyramid_failed::save(run.options.diaryDir, run.failedState);
    } catch (const AException& e) {
        ALogger::warn(LOG_TAG) << "cannot write the give-up state: " << e.getMessage();
    }
}

/**
 * @brief The give-up cache decision for one cluster: written off after {@link pyramid_failed::GIVE_UP_AFTER}
 *       nights with a content failure, unless this run retries the given-up ones.
 */
bool givenUpByCache(const pyramid_failed::State& failedState, const AString& failKey, bool retryGivenUp) {
    if (retryGivenUp) {
        return false;
    }
    auto it = failedState.clusters.find(failKey);
    return it != failedState.clusters.end() && it->second.fails >= pyramid_failed::GIVE_UP_AFTER;
}

/**
 * @brief What one level's batches left behind.
 */
struct BatchOutcome {
    /**
     * @brief Empty: the whole cluster list was built. `limit` / `aborted` / `budget`: the run must stop launching.
     */
    AString stoppedBy;

    int built = 0;
    int failed = 0;
    int givenUp = 0;
};

AFuture<int> rebuildUpdatedDigests(IncrementalRun& run, const AVector<Digests::Digest>& listing,
                                  ASet<AString>& pending) {
    int highestBuilt = 0;
    for (const auto& digest : listing) {
        if (!pending.contains(digest.id)) {
            continue;
        }
        if (run.ctx.budget.exhausted() || (run.options.limit > 0 && run.built >= run.options.limit) ||
            (run.options.abortAfter > 0 && run.consecutiveTransportFailures >= run.options.abortAfter)) {
            break;
        }
        const auto sources = Digests::classifySources(run.ctx.diary, listing, digest);
        AVector<Item> items;
        for (const auto& source : sources) {
            if (source.kind == Digests::Source::Kind::ENTRY) {
                if (const auto* entry = run.ctx.diary.entryByNoteName(source.noteName)) {
                    items << Item { .id = source.id, .noteName = source.noteName, .body = entry->freeformBody };
                }
            } else if (source.kind == Digests::Source::Kind::DIGEST && !pending.contains(source.id)) {
                if (auto row = run.ctx.allDigests.find(source.id); row != run.ctx.allDigests.end()) {
                    items << Item { .id = source.id, .noteName = source.noteName, .body = row->second.text };
                }
            }
        }
        if (items.empty() || items.size() != sources.size()) {
            maintenance_log::log(run.session, "pyramid.digest", { .level = digest.level,
                .id = digest.id, .outcome = "pending", .reason = "source-unavailable" });
            continue;
        }
        const auto outcome = co_await buildOne(run.ctx, digest.level, 0, items, digest);
        journalDigest(run.session, digest.level, outcome);
        if (outcome.budgetStopped) {
            break;
        }
        if (!outcome.ok) {
            if (outcome.failReason == "transport") {
                ++run.failedTransport;
                ++run.consecutiveTransportFailures;
            } else {
                ++run.failedFormat;
                run.consecutiveTransportFailures = 0;
            }
            ++run.failed;
            continue;
        }
        run.consecutiveTransportFailures = 0;
        ++run.built;
        highestBuilt = digest.level;
        registerDigest(run.ctx, digest.level, outcome);
        pending.erase(digest.id);
        // A caller may read between rebuilds. The file and its incorporated update ids are published together.
        run.ctx.diary.invalidateDigestViews();
    }
    co_return highestBuilt;
}

/**
 * @brief Builds the given clusters of one level in batches of `misc.pyramid_build_streams`: the clusters were
 *       selected up front, then `streams` of them go out together, and the next batch starts only after the whole
 *       previous one is done — the completed outcomes stay in order, which the abort guard counts by.
 */
AFuture<BatchOutcome> buildClusterBatches(IncrementalRun& run, int level, AVector<ClusterTodo> todo) {
    BatchOutcome outcome;
    const auto& options = run.options;
    const auto streams = std::clamp<std::size_t>(config().pyramidBuildStreams, 1, 16);
    const auto abortTriggered = [&] {
        return options.abortAfter > 0 && run.consecutiveTransportFailures >= options.abortAfter;
    };
    for (const auto& cluster : todo) {
        if (!cluster.givenUp) {
            continue;
        }
        ++outcome.givenUp;   // the run-wide count is already kept by the todo preparation
        const auto id = digestIdFor(level, cluster.n);
        auto it = run.failedState.clusters.find(cluster.failKey);
        const auto fails = it == run.failedState.clusters.end() ? 0 : it->second.fails;
        ALogger::info(LOG_TAG) << "L{} {:04} given up after {} failed night(s): {}"_format(level, cluster.n, fails,
                                                                                           id);
        maintenance_log::log(run.session, "pyramid.digest",
                             { .level = level, .id = id, .outcome = "given_up", .attempts = 0 });
    }
    std::size_t next = 0;
    while (next < todo.size()) {
        if (abortTriggered()) {
            outcome.stoppedBy = "aborted";
            break;
        }
        if (options.limit > 0 && run.built >= options.limit) {
            outcome.stoppedBy = "limit";
            break;
        }
        if (run.ctx.budget.exhausted()) {
            outcome.stoppedBy = "budget";
            break;
        }
        struct InFlight {
            AFuture<DigestOutcome> future;
            int n;
            AString failKey;
        };
        AVector<InFlight> batch;
        int batchBuilt = 0;
        while (batch.size() < streams && next < todo.size() && !abortTriggered() &&
               !run.ctx.budget.exhausted() && (options.limit <= 0 || run.built + batchBuilt < options.limit)) {
            if (todo[next].givenUp) {
                ++next;   // journaled above; no request goes out
                continue;
            }
            batch << InFlight { .future = buildOne(run.ctx, level, todo[next].n, std::move(todo[next].members)),
                                .n = todo[next].n,
                                .failKey = todo[next].failKey };
            ++next;
        }
        for (const auto& flight : batch) {
            auto digest = co_await flight.future;
            AString flags;
            if (digest.linksRetried) {
                flags += " links-retried";
            }
            if (digest.linksRepaired) {
                flags += " links-repaired";
            }
            if (digest.ok) {
                run.consecutiveTransportFailures = 0;
                ++run.built;
                ++batchBuilt;
                ++outcome.built;
                run.failedState.clusters.erase(flight.failKey);   // a success clears the give-up counter
                registerDigest(run.ctx, level, digest);
                ALogger::info(LOG_TAG) << "L{} {:04} done {} ({:.1f}s){}"_format(
                  level, flight.n, digest.id, digest.seconds, flags);
            } else if (!digest.budgetStopped) {
                if (digest.failReason == "transport") {
                    ++run.consecutiveTransportFailures;
                    ++run.failedTransport;
                } else {
                    // an answer came back and was rejected: the endpoint is alive, the guard above does not
                    // care, and the cluster earns a failed night in the give-up cache
                    run.consecutiveTransportFailures = 0;
                    ++run.failedFormat;
                    auto& record = run.failedState.clusters[flight.failKey];
                    record.fails += 1;
                    record.lastFailed = utcToday();
                }
                ++run.failed;
                ++outcome.failed;
                ALogger::warn(LOG_TAG) << "L{} {:04} failed {} ({})"_format(level, flight.n, digest.id,
                                                                            digest.failReason);
            }
            journalDigest(run.session, level, digest);
        }
    }
    co_return outcome;
}

}   // namespace

EndpointAndModel effectiveLlm(const BuildOptions& options) {
    // the override replaces the endpoint and the model of this run only; the bearer key of the configured diary
    // endpoint stays, or the overridden endpoint would lose its authorization. The config is never written.
    // Alex2772 (11 Dec 2026)
    return options.llmOverride.map([](EndpointAndModel m) {
                 m.endpoint.bearerKey = config().llmDiary.endpoint.bearerKey;
                 return m;
             })
             .valueOr(config().llmDiary);
}

std::size_t pickSeedIndex(std::size_t count, std::default_random_engine& random) {
    if (count <= 1) {
        return 0;
    }
    // the items arrive in id order, oldest first: the last one is the most recent (the rule of the retired
    // Diary::sleepingConsolidation: the most recent entry with probability 0.8, a random one otherwise)
    if (std::uniform_real_distribution<>(0.0, 1.0)(random) < MOST_RECENT_SEED_PROBABILITY) {
        return count - 1;
    }
    return std::uniform_int_distribution<std::size_t>(0, count - 1)(random);
}

// Compute document frequency only over the uncovered batch. Repeated participants lose
// their influence, while a shared rare term or note distinguishes close neighbours.
class TopicSignals {
public:
    explicit TopicSignals(const AVector<AStringView>& texts) {
        for (auto text : texts) {
            ASet<AString> terms;
            for (const auto& word : util::tokenize(text)) {
                if (word.size() >= 3 && !util::STOP_WORDS.contains(word) &&
                    !Digests::isAllDigits(word)) {
                    terms << word;
                }
            }
            for (const auto& link : Diary::foldedLinkTargets(text)) {
                terms << "[[" + link;
            }
            for (const auto& term : terms) {
                ++mFrequency[term];
            }
            mTerms << std::move(terms);
        }
    }

    float similarity(std::size_t a, std::size_t b, float cosine) const {
        if (cosine < MIN_NIGHTLY_PAIR_COSINE || mTerms.size() < 2 * MIN_NIGHTLY_SOURCES) {
            return cosine;
        }
        const auto& left = mTerms[a];
        const auto& right = mTerms[b];
        float support = 0.f;
        for (const auto& term : left) {
            if (right.contains(term)) {
                const auto frequency = mFrequency.at(term);
                const auto idf = std::log(static_cast<float>(mTerms.size()) / frequency);
                support += term.startsWith("[[") ? 2.f * idf : idf;
            }
        }
        // Keep the original hard cosine floor. Weak semantic neighbours need some
        // corroboration. A strong paraphrase can still qualify with no shared words.
        constexpr float MAX_ADJUSTMENT = 0.06f;
        return cosine + MAX_ADJUSTMENT * std::clamp(support - 1.f, -1.f, 1.f);
    }

private:
    AVector<ASet<AString>> mTerms;
    AMap<AString, std::size_t> mFrequency;
};

AVector<AVector<std::size_t>> coherentClusters(const pyramid_cluster::VectorMatrix& vectors,
                                              const SeedPicker& picksSeed, int target,
                                              const AVector<AStringView>& texts) {
    AVector<AVector<std::size_t>> clusters;
    if (target < MIN_NIGHTLY_SOURCES) {
        return clusters;
    }
    const auto count = vectors.rowCount();
    if (!texts.empty() && texts.size() != count) {
        throw AException("One topic text is required per embedding");
    }
    const TopicSignals topics(texts);
    const auto cosine = [&](std::size_t a, std::size_t b) {
        const auto row = vectors.row(a);
        return topics.similarity(a, b, std::inner_product(row.begin(), row.end(), vectors.row(b).begin(), 0.f));
    };
    AVector<bool> taken(count, false);
    AVector<std::size_t> remaining(count);
    std::iota(remaining.begin(), remaining.end(), std::size_t { 0 });
    while (remaining.size() >= MIN_NIGHTLY_SOURCES) {
        const auto seed = remaining[picksSeed(remaining.size())];
        AVector<std::pair<float, std::size_t>> ranked;
        ranked.reserve(remaining.size() - 1);
        for (const auto pos : remaining) {
            if (pos == seed) {
                continue;
            }
            const auto similarity = cosine(seed, pos);
            if (similarity >= MIN_NIGHTLY_PAIR_COSINE) {
                ranked << std::make_pair(similarity, pos);
            }
        }
        std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
            return a.first != b.first ? a.first > b.first : a.second < b.second;
        });
        AVector<std::size_t> cluster { seed };
        for (const auto& neighbour : ranked) {
            if (cluster.size() == static_cast<std::size_t>(target)) {
                break;
            }
            const auto candidate = neighbour.second;
            if (std::all_of(cluster.begin() + 1, cluster.end(), [&](std::size_t member) {
                    return cosine(member, candidate) >= MIN_NIGHTLY_PAIR_COSINE;
                })) {
                cluster << candidate;
            }
        }
        // A seed without a group is deferred. Its provisional neighbours can seed or join another group.
        taken[seed] = true;
        if (cluster.size() >= MIN_NIGHTLY_SOURCES) {
            for (const auto member : cluster) {
                taken[member] = true;
            }
            clusters << std::move(cluster);
        }
        std::erase_if(remaining, [&](std::size_t pos) { return taken[pos]; });
    }
    return clusters;
}

AFuture<BuildResult> buildIncremental(BuildOptions options, Diary& diary) {
    // the same guard the full build has: a run without a client must be refused, not die on the first digest
    if (!options.openAI) {
        throw AException("pyramid-build: no LLM client");
    }
    BuildResult result;
    const auto startedAt = std::chrono::steady_clock::now();
    // the run journals through the session it was given; a bare call still leaves its trace
    const maintenance_log::Session fallbackSession { .trigger = "pyramid-build" };
    const auto& session = options.session ? *options.session : fallbackSession;
    APath digestsDir = options.digestsDir.empty() ? options.diaryDir / "digests" : APath(options.digestsDir);
    EmbeddingStore store(options.diaryDir / ".kuni" / "embeddings");
    const auto pages = diary.pages().list();

    const auto loaded = loadEmbeddedEntries(diary, store);
    result.entriesSkipped = loaded.skipped;
    result.entriesEmpty = loaded.empty;
    auto entries = std::move(loaded.entries);
    auto noteNames = entryNoteNames(diary);

    auto resumed = scanResumedNotes(digestsDir);
    AMap<AString, DigestRow> allDigests;
    for (auto& note : resumed) {
        allDigests[note.id] = DigestRow { .id = note.id,
                                          .fileName = note.fileName,
                                          .title = note.title,
                                          .text = note.text };
        noteNames[note.id] = note.fileName;
    }

    Budget budget(options.budgetSeconds);
    Ctx ctx { .diary = diary,
              .openAI = *options.openAI,
              .llm = effectiveLlm(options),
              .digestsDir = digestsDir,
              .store = store,
              .pages = pages,
              .budget = budget,
              .noteNames = noteNames,
              .allDigests = allDigests,
              .memoryUpdates = digestsDir == diary.directory() / "digests" ? diary.memoryUpdates()
                              : memory_updates::Index { .direct = diary.memoryUpdates().entryAnchors } };
    auto failedState = pyramid_failed::load(options.diaryDir);
    IncrementalRun run { .ctx = ctx,
                         .options = options,
                         .session = session,
                         .failedState = failedState };
    auto revisionListing = ctx.memoryUpdates.digests.empty() ? AVector<Digests::Digest>() : diary.digests().list();
    std::stable_sort(revisionListing.begin(), revisionListing.end(),
                     [](const auto& a, const auto& b) { return a.level < b.level; });
    ASet<AString> pendingUpdates;
    for (const auto& digest : revisionListing) {
        if (auto it = ctx.memoryUpdates.digests.find(digest.id);
            it != ctx.memoryUpdates.digests.end() && memory_updates::pending(digest, it->second)) {
            pendingUpdates << digest.id;
        }
    }

    ALogger::info(LOG_TAG)
        << "incremental build: entries {} (skipped {} without a stored embedding, {} empty); digests kept from "
           "previous runs: {}; pages {}"_format(
               entries.size(), result.entriesSkipped, result.entriesEmpty, resumed.size(), pages.size());

    // -------- level 1: the entries no level-1 digest names as a source
    const auto coveredEntries = namedIds(diary, resumed, 1);
    AVector<EntryRow> uncoveredEntries;
    for (const auto& entry : entries) {
        if (!coveredEntries.contains(entry.id)) {
            uncoveredEntries << entry;
        }
    }
    result.entriesUsed = static_cast<int>(uncoveredEntries.size());

    pyramid_cluster::VectorMatrix matrix;
    AVector<EntryRow> clusterable;
    for (const auto& entry : uncoveredEntries) {
        if (appendVectorForClustering(matrix, entry.vector)) {
            clusterable << entry;
        } else {
            ALogger::warn(LOG_TAG) << "{}: the stored embedding does not fit tonight's matrix; skipped"_format(
              entry.id);
        }
    }

    // the selection is O(n^2 over the uncovered set) in the worst case (a first night with a large backlog): it
    // runs on the thread pool, and only the digests are built from the coroutine, exactly as build() builds them —
    // the chat requests go through the same client on the same thread its curl multi runs on
    auto selectionTask = AUI_THREADPOOL_X [&] {
        AVector<AStringView> texts;
        for (const auto& row : clusterable) {
            texts << AStringView(row.body);
        }
        return coherentClusters(matrix, [](std::size_t count) { return pickSeedIndex(count, gRandomEngine); },
                                options.target, texts);
    };
    const auto clusters = co_await selectionTask;

    AVector<ClusterTodo> todo;
    todo.reserve(clusters.size());
    int n = nextDigestNumber(allDigests, 1);
    for (const auto& cluster : clusters) {
        AVector<Item> members;
        AStringVector memberIds;
        members.reserve(cluster.size());
        for (const auto i : cluster) {
            const auto& entry = clusterable[i];
            members << Item { .id = entry.id, .noteName = entry.noteName, .body = entry.body };
            memberIds << entry.id;
        }
        const auto failKey = pyramid_failed::clusterKey(std::move(memberIds));
        const auto givenUp = givenUpByCache(failedState, failKey, options.retryGivenUp);
        if (givenUp) {
            ++result.givenUp;
        }
        todo << ClusterTodo { .n = n++, .members = std::move(members), .givenUp = givenUp, .failKey = failKey };
    }

    maintenance_log::log(
        session,
        "pyramid.plan",
        { .givenUp = result.givenUp,
          .entriesUsed = result.entriesUsed,
          .entriesSkipped = result.entriesSkipped,
          .entriesEmpty = result.entriesEmpty,
          .clusters = static_cast<int>(clusters.size()) });
    const auto plannedSources =
      std::accumulate(clusters.begin(), clusters.end(), std::size_t { 0 },
                      [](std::size_t count, const auto& cluster) { return count + cluster.size(); });
    ALogger::info(LOG_TAG)
      << "level 1: {} uncovered entries -> {} coherent digest groups ({} sources, {} waiting for a group, "
         "{} given up)"_format(result.entriesUsed, clusters.size(), plannedSources, clusterable.size() - plannedSources,
                              result.givenUp);

    // how a dry run reports the climb: per level the uncovered digests and whether a roll-up is due
    const auto dueReport = [&] {
        result.estimatedClusters = static_cast<int>(clusters.size());
        for (int n = 1; !digestsOfLevel(allDigests, n).empty(); ++n) {
            const auto rollUp = rollUpDueFor(diary, resumed, allDigests, n, options.target, options.topNotes, pendingUpdates);
            result.dueByLevel << IncrementalLevelDue { .level = n,
                                                       .uncovered = static_cast<int>(rollUp.uncovered.size()),
                                                       .rollUpDue = rollUp.due,
                                                       .top = !rollUp.aboveExists };
            ALogger::info(LOG_TAG)
              << "level {}: {} uncovered digest(s), {}"_format(
                n, rollUp.uncovered.size(),
                rollUp.due ? rollUp.aboveExists ? "roll-up due (intermediate)" : "roll-up due (top)"
                           : "no roll-up due");
        }
    };
    if (options.dryRun) {
        result.pendingUpdates = static_cast<int>(pendingUpdates.size());
        dueReport();
        co_return result;
    }

    // how the run reports a stop: the flags of the BuildResult and the stopped_by of the journal
    const auto stoppedByOf = [&] -> AString {
        if (result.budgetStopped) {
            return "budget";
        }
        if (result.abortedAfterFailures > 0) {
            return "aborted";
        }
        if (result.limitReached) {
            return "limit";
        }
        if (!pendingUpdates.empty()) {
            return "updates-pending";
        }
        return "complete";
    };

    // -------- level 1, built
    int highestBuilt = co_await rebuildUpdatedDigests(run, revisionListing, pendingUpdates);
    result.built = run.built;
    result.failed = run.failed;
    {
        auto batch = co_await buildClusterBatches(run, 1, std::move(todo));
        result.built += batch.built;
        result.failed += batch.failed;
        if (batch.built > 0) {
            highestBuilt = std::max(highestBuilt, 1);
        }
        maintenance_log::log(session, "pyramid.level_done", { .level = 1,
                                                              .built = batch.built,
                                                              .failed = batch.failed,
                                                              .givenUp = batch.givenUp,
                                                              .kept = 0,
                                                              .digests = static_cast<int>(
                                                                digestsOfLevel(allDigests, 1).size()) });
        if (!batch.stoppedBy.empty()) {
            if (batch.stoppedBy == "budget") {
                result.budgetStopped = true;
            } else if (batch.stoppedBy == "aborted") {
                result.abortedAfterFailures = run.consecutiveTransportFailures;
            } else if (batch.stoppedBy == "limit") {
                result.limitReached = true;
            }
            result.failedTransport = run.failedTransport;
            result.failedFormat = run.failedFormat;
            saveGiveUpState(run);
            const auto stoppedBy = stoppedByOf();
            ALogger::info(LOG_TAG) << "STOP at level 1: {} built, {} failed ({})"_format(
              result.built, result.failed, stoppedBy);
            maintenance_log::log(
                session,
                "pyramid.done",
                { .built = result.built,
                  .failed = result.failed,
                  .failedTransport = result.failedTransport,
                  .failedFormat = result.failedFormat,
              .pendingUpdates = pendingUpdates.empty() ? AOptional<int>() : static_cast<int>(pendingUpdates.size()),
                  .givenUp = result.givenUp,
                  .kept = 0,
                  .levels = highestBuilt,
                  .entriesUsed = result.entriesUsed,
                  .entriesSkipped = result.entriesSkipped,
                  .entriesEmpty = result.entriesEmpty,
                  .stoppedBy = stoppedBy,
                  .seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - startedAt).count() });
            result.levels = highestBuilt;
            result.pendingUpdates = static_cast<int>(pendingUpdates.size());
            diary.invalidateDigestViews();
            result.writtenDigests = std::move(ctx.writtenDigests);
            co_return result;
        }
    }

    // -------- the climb: assess every existing level, including those above levels whose sources are waiting.
    for (int n = 1;; ++n) {
        const auto rollUp = rollUpDueFor(diary, resumed, allDigests, n, options.target, options.topNotes, pendingUpdates);
        if (!rollUp.due) {
            if (!rollUp.aboveExists) {
                break;
            }
            continue;
        }
        const auto buildLevel = n + 1;
        ALogger::info(LOG_TAG)
          << "level {}: {} uncovered digest(s), considering roll-up to L{} ({})"_format(
            n, rollUp.uncovered.size(), buildLevel,
            rollUp.aboveExists ? "intermediate" : "top");

        // the vectors of the uncovered digests: the sidecar the builder wrote, or one embedding request for a
        // note without one, the same as build() does at its level transition; a digest that cannot be embedded
        // right now is skipped — it stays uncovered and is retried by the next sleep
        pyramid_cluster::VectorMatrix levelMatrix;
        AVector<DigestRow> clusterableRows;
        for (const auto& row : rollUp.uncovered) {
            std::valarray<double> vector = loadCurrentDigestVector(ctx, row);
            if (vector.size() == 0) {
                AString text = Digests::embeddingInput(row.title, row.text);
                vector = co_await embedText(ctx, std::move(text));
                if (vector.size() == 0) {
                    ALogger::warn(LOG_TAG) << "{}: no embedding; skipped from tonight's roll-up"_format(row.id);
                    continue;
                }
                ctx.store.store(row.id,
                                EmbeddingStore::Record {
                                  .wholeText = normalized(std::move(vector)),
                                  .inputFingerprint =
                                    EmbeddingStore::fingerprint(Digests::embeddingInput(row.title, row.text)),
                                });
            }
            if (appendVectorForClustering(levelMatrix, vector)) {
                clusterableRows << row;
            } else {
                ALogger::warn(LOG_TAG) << "{}: the stored embedding does not fit tonight's matrix; skipped"_format(
                  row.id);
            }
        }

        auto levelTask = AUI_THREADPOOL_X [&] {
            AVector<AStringView> texts;
            for (const auto& row : clusterableRows) {
                texts << AStringView(row.text);
            }
            return coherentClusters(levelMatrix,
                                    [](std::size_t count) { return pickSeedIndex(count, gRandomEngine); },
                                    options.target, texts);
        };
        const auto levelClusters = co_await levelTask;

        // the due rule walks the computed clusters: build only while the still-uncovered count stays past the
        // threshold (an intermediate level rolls up while at least TARGET have accumulated, the top level only
        // while more than topNotes sit uncovered)
        AVector<ClusterTodo> levelTodo;
        int remaining = static_cast<int>(clusterableRows.size());
        const auto threshold = rollUp.aboveExists ? options.target : options.topNotes + 1;
        int levelN = nextDigestNumber(allDigests, buildLevel);
        for (const auto& cluster : levelClusters) {
            if (remaining < threshold) {
                break;
            }
            AVector<Item> members;
            AStringVector memberIds;
            for (const auto i : cluster) {
                const auto& row = clusterableRows[i];
                members << Item { .id = row.id, .noteName = row.fileName, .body = row.text };
                memberIds << row.id;
            }
            const auto failKey = pyramid_failed::clusterKey(std::move(memberIds));
            const auto givenUp = givenUpByCache(failedState, failKey, options.retryGivenUp);
            if (givenUp) {
                ++result.givenUp;
            }
            levelTodo << ClusterTodo { .n = levelN++,
                                       .members = std::move(members),
                                       .givenUp = givenUp,
                                       .failKey = failKey };
            remaining -= static_cast<int>(cluster.size());
        }

        ALogger::info(LOG_TAG) << "level {}: {} coherent roll-up groups selected ({} sources waiting)"_format(
          n, levelTodo.size(), remaining);
        auto batch = co_await buildClusterBatches(run, buildLevel, std::move(levelTodo));
        result.built += batch.built;
        result.failed += batch.failed;
        if (batch.built > 0) {
            highestBuilt = buildLevel;
        }
        maintenance_log::log(session, "pyramid.level_done", { .level = buildLevel,
                                                              .built = batch.built,
                                                              .failed = batch.failed,
                                                              .givenUp = batch.givenUp,
                                                              .kept = 0,
                                                              .digests = static_cast<int>(
                                                                digestsOfLevel(allDigests, buildLevel).size()) });
        if (!batch.stoppedBy.empty()) {
            if (batch.stoppedBy == "budget") {
                result.budgetStopped = true;
            } else if (batch.stoppedBy == "aborted") {
                result.abortedAfterFailures = run.consecutiveTransportFailures;
            } else if (batch.stoppedBy == "limit") {
                result.limitReached = true;
            }
            break;
        }
    }

    result.levels = highestBuilt;
    result.pendingUpdates = static_cast<int>(pendingUpdates.size());
    result.failedTransport = run.failedTransport;
    result.failedFormat = run.failedFormat;
    saveGiveUpState(run);
    const auto wallSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - startedAt).count();
    const auto stoppedBy = stoppedByOf();
    maintenance_log::log(
        session,
        "pyramid.done",
        { .built = result.built,
          .failed = result.failed,
          .failedTransport = result.failedTransport,
          .failedFormat = result.failedFormat,
          .pendingUpdates = pendingUpdates.empty() ? AOptional<int>() : result.pendingUpdates,
          .givenUp = result.givenUp,
          .kept = 0,
          .levels = result.levels,
          .entriesUsed = result.entriesUsed,
          .entriesSkipped = result.entriesSkipped,
          .entriesEmpty = result.entriesEmpty,
          .stoppedBy = stoppedBy,
          .seconds = wallSeconds });
    ALogger::info(LOG_TAG) << "incremental build finished in {:.1f}s: {} built, {} failed ({})"_format(
      wallSeconds, result.built, result.failed, stoppedBy);
    diary.invalidateDigestViews();
    result.writtenDigests = std::move(ctx.writtenDigests);
    co_return result;
}

AFuture<BuildResult> build(BuildOptions options, Diary& diary) {
    // Alex2772 (11 Dec 2026): the CLI regression — pyramidBuildCmd passed no client and the first digest died on
    // a null reference, while dry runs never reached it. Refuse before anything happens instead.
    if (!options.openAI) {
        throw AException("pyramid-build: no LLM client");
    }
    BuildResult result;
    const auto startedAt = std::chrono::steady_clock::now();
    // the run journals through the session it was given; a bare build() call still leaves its trace
    const maintenance_log::Session fallbackSession { .trigger = "pyramid-build" };
    const auto& session = options.session ? *options.session : fallbackSession;
    APath digestsDir = options.digestsDir.empty() ? options.diaryDir / "digests" : APath(options.digestsDir);
    EmbeddingStore store(options.diaryDir / ".kuni" / "embeddings");
    const auto pages = diary.pages().list();

    // the entries: only those with a stored embedding take part (the builder never embeds entries)
    const auto loaded = loadEmbeddedEntries(diary, store);
    result.entriesSkipped = loaded.skipped;
    result.entriesEmpty = loaded.empty;
    auto entries = std::move(loaded.entries);
    result.entriesUsed = static_cast<int>(entries.size());
    // every entry of the vault is a name a digest can cite, not only the ones this run clustered
    auto noteNames = entryNoteNames(diary);

    auto resumed = scanResumedNotes(digestsDir);
    AMap<AString, DigestRow> allDigests;
    for (auto& note : resumed) {
        allDigests[note.id] = DigestRow { .id = note.id,
                                          .fileName = note.fileName,
                                          .title = note.title,
                                          .text = note.text };
        noteNames[note.id] = note.fileName;
    }

    Budget budget(options.budgetSeconds);
    Ctx ctx { .diary = diary,
              .openAI = *options.openAI,
              .llm = effectiveLlm(options),
              .digestsDir = digestsDir,
              .store = store,
              .pages = pages,
              .budget = budget,
              .noteNames = noteNames,
              .allDigests = allDigests,
              .memoryUpdates = { .direct = diary.memoryUpdates().entryAnchors } };

    ALogger::info(LOG_TAG) << "entries {} (skipped {} without a stored embedding, {} empty); digests kept from previous runs: {}; pages {}"_format(
        result.entriesUsed, result.entriesSkipped, result.entriesEmpty, resumed.size(), pages.size());

    if (options.dryRun) {
        // clustering only: higher levels need the digests' own embeddings, which only a real run produces
        pyramid_cluster::VectorMatrix vectors { .dimension = entries.empty() ? 0 : entries.first().vector.size() };
        for (const auto& entry : entries) {
            appendNormalizedVector(vectors, entry.vector);
        }
        const auto clusters = pyramid_cluster::clusterVectors(vectors, options.seed, options.target);
        result.levels = 1;
        ALogger::info(LOG_TAG) << "dry run, level 1: {} entries -> {} clusters | {}"_format(
          entries.size(), clusters.size(), pyramid_cluster::sizeReport(clusters));
        maintenance_log::log(
            session,
            "pyramid.plan",
            { .entriesUsed = result.entriesUsed,
              .entriesSkipped = result.entriesSkipped,
              .entriesEmpty = result.entriesEmpty,
              .clusters = static_cast<int>(clusters.size()) });
        co_return result;
    }

    AVector<Item> items;
    pyramid_cluster::VectorMatrix vectors;
    bool levelInputsReady = false;

    int level = 1;
    int builtThisRun = 0;
    int failedTransport = 0;
    int failedFormat = 0;
    // completed digests in a row whose requests got no answer, run-wide: the guard was meant for a dead
    // endpoint, and any answer that came back — kept or rejected — proves it alive and resets the count. A
    // rejected answer is the give-up cache's business, not the abort guard's.
    int consecutiveTransportFailures = 0;
    const auto abortTriggered = [&] {
        return options.abortAfter > 0 && consecutiveTransportFailures >= options.abortAfter;
    };
    for (;;) {
        if (!levelInputsReady) {
            vectors = pyramid_cluster::VectorMatrix {
              .dimension = entries.empty() ? 0 : entries.first().vector.size() };
            for (const auto& entry : entries) {
                items << Item { .id = entry.id, .noteName = entry.noteName, .body = entry.body };
                appendNormalizedVector(vectors, entry.vector);
            }
            levelInputsReady = true;
        }
        const auto clusters = pyramid_cluster::clusterVectors(vectors, options.seed, options.target);
        result.levels = level;
        ALogger::info(LOG_TAG) << "level {}: {} items -> {} clusters | {}"_format(
          level, items.size(), clusters.size(), pyramid_cluster::sizeReport(clusters));
        if (level == 1) {
            maintenance_log::log(
                session,
                "pyramid.plan",
                { .entriesUsed = result.entriesUsed,
                  .entriesSkipped = result.entriesSkipped,
                  .entriesEmpty = result.entriesEmpty,
                  .clusters = static_cast<int>(clusters.size()) });
        }
        int builtLevel = 0;
        int failedLevel = 0;

        verifyResumedLevel(diary, level, clusters, items, resumed);

        int keptHere = 0;
        struct Todo {
            int n;
            AVector<Item> resolved;
        };
        AVector<Todo> todo;
        for (std::size_t idx = 0; idx < clusters.size(); ++idx) {
            const auto id = digestIdFor(level, static_cast<int>(idx) + 1);
            if (allDigests.contains(id)) {
                ++keptHere;
                continue;
            }
            // the sources of this digest, in cluster order
            AVector<Item> members;
            for (const auto i : clusters[idx]) {
                members << items[i];
            }
            todo << Todo { .n = static_cast<int>(idx) + 1, .resolved = std::move(members) };
        }
        result.kept += keptHere;
        if (options.limit > 0) {
            const auto allowed = std::max(0, options.limit - builtThisRun);
            if (static_cast<int>(todo.size()) > allowed) {
                todo.erase(todo.begin() + allowed, todo.end());
            }
        }
        const auto total = static_cast<int>(todo.size());
        int done = 0;

        // one request at a time by default (misc.pyramid_build_streams): launch while slots are free, wait on
        // the oldest
        const auto streams =
          std::clamp<std::size_t>(config().pyramidBuildStreams, 1, 16);
        struct InFlight {
            AFuture<DigestOutcome> future;
            int n;
        };
        AVector<InFlight> inFlight;
        std::size_t next = 0;
        while (next < todo.size() || !inFlight.empty()) {
            while (inFlight.size() < streams && next < todo.size() && !budget.exhausted() && !abortTriggered()) {
                inFlight << InFlight { .future = buildOne(ctx, level, todo[next].n, todo[next].resolved),
                                       .n = todo[next].n };
                ++next;
            }
            if (inFlight.empty()) {
                break;   // the budget ran dry or the abort threshold was hit with nothing in flight
            }
            auto outcome = co_await inFlight.first().future;
            const auto n = inFlight.first().n;
            inFlight.erase(inFlight.begin());
            ++done;
            AString flags;
            if (outcome.linksRetried) {
                flags += " links-retried";
            }
            if (outcome.linksRepaired) {
                flags += " links-repaired";
            }
            if (outcome.ok) {
                consecutiveTransportFailures = 0;
                ++builtThisRun;
                ++builtLevel;
                ++result.built;
                registerDigest(ctx, level, outcome);
                ALogger::info(LOG_TAG) << "L{} {}/{} done {} ({:.1f}s, {}cp){}"_format(
                  level, done, total, outcome.id, outcome.seconds,
                  codepointLength(outcome.title) + codepointLength(outcome.body), flags);
            } else if (!outcome.budgetStopped) {
                if (outcome.failReason == "transport") {
                    ++consecutiveTransportFailures;
                    ++failedTransport;
                } else {
                    consecutiveTransportFailures = 0;
                    ++failedFormat;
                }
                ++failedLevel;
                ++result.failed;
                ALogger::warn(LOG_TAG) << "L{} {}/{} failed {} ({})"_format(level, done, total, outcome.id,
                                                                            outcome.failReason);
            }
            journalDigest(session, level, outcome);
        }
        if (next < todo.size() && budget.exhausted()) {
            result.budgetStopped = true;
        }
        const auto aborted = abortTriggered();

        // the rows of this level, in number order: what a higher level summarises
        AVector<DigestRow> levelRows;
        for (std::size_t idx = 0; idx < clusters.size(); ++idx) {
            if (auto it = allDigests.find(digestIdFor(level, static_cast<int>(idx) + 1)); it != allDigests.end()) {
                levelRows << it->second;
            }
        }
        maintenance_log::log(session, "pyramid.level_done", { .level = level,
                                                              .built = builtLevel,
                                                              .failed = failedLevel,
                                                              .kept = keptHere,
                                                              .digests = static_cast<int>(levelRows.size()) });

        if (result.budgetStopped || aborted || (options.limit > 0 && builtThisRun >= options.limit)) {
            result.limitReached = !result.budgetStopped && !aborted;
            result.abortedAfterFailures = aborted ? consecutiveTransportFailures : 0;
            ALogger::info(LOG_TAG) << "STOP at level {}: {}/{} digests done | {}"_format(
              level, levelRows.size(), clusters.size(),
              result.budgetStopped ? "budget exhausted"
                                   : aborted ? "{} requests in a row got no answer (--abort-after)"_format(
                                                 consecutiveTransportFailures)
                                             : "limit reached");
            break;
        }
        if (static_cast<int>(levelRows.size()) <= options.topNotes) {
            ALogger::info(LOG_TAG) << "TOP level {}: {} digests <= {}; pyramid complete ({} digests in the "
                                   "folder)"_format(level, levelRows.size(), options.topNotes, allDigests.size());
            break;
        }

        // the next level is built over this one's digests: their text goes into the prompts, their sidecar
        // embeddings into the clustering
        AVector<std::valarray<double>> nextVectors;
        for (const auto& row : levelRows) {
            std::valarray<double> vector = loadCurrentDigestVector(ctx, row);
            if (vector.size() == 0) {
                AString text = Digests::embeddingInput(row.title, row.text);
                ALogger::info(LOG_TAG) << "{}: no sidecar from the previous run, embedding now"_format(row.id);
                vector = co_await embedText(ctx, std::move(text));
                if (vector.size() == 0) {
                    throw AException("{}: no embedding; cannot cluster the next level"_format(row.id));
                }
                ctx.store.store(row.id,
                                EmbeddingStore::Record {
                                  .wholeText = normalized(vector),
                                  .inputFingerprint =
                                    EmbeddingStore::fingerprint(Digests::embeddingInput(row.title, row.text)),
                                });
            }
            nextVectors << std::move(vector);
        }
        vectors = pyramid_cluster::VectorMatrix { .dimension = nextVectors.empty() ? 0 : nextVectors.first().size() };
        items.clear();
        for (std::size_t i = 0; i < levelRows.size(); ++i) {
            items << Item { .id = levelRows[i].id, .noteName = levelRows[i].fileName, .body = levelRows[i].text };
            appendNormalizedVector(vectors, nextVectors[i]);
        }
        level += 1;
    }

    const auto wallSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - startedAt).count();
    result.failedTransport = failedTransport;
    result.failedFormat = failedFormat;
    const auto stoppedBy = [&] -> const char* {
        if (result.budgetStopped) {
            return "budget";
        }
        if (result.abortedAfterFailures > 0) {
            return "aborted";
        }
        if (result.limitReached) {
            return "limit";
        }
        return "complete";
    }();
    maintenance_log::log(
        session,
        "pyramid.done",
        { .built = result.built,
          .failed = result.failed,
          .failedTransport = result.failedTransport,
          .failedFormat = result.failedFormat,
          .kept = result.kept,
          .levels = result.levels,
          .entriesUsed = result.entriesUsed,
          .entriesSkipped = result.entriesSkipped,
          .entriesEmpty = result.entriesEmpty,
          .stoppedBy = AString(stoppedBy),
          .seconds = wallSeconds });
    ALogger::info(LOG_TAG) << "pyramid build finished in {:.1f}s: {} built, {} kept, {} failed"_format(
      wallSeconds, result.built, result.kept, result.failed);
    result.writtenDigests = std::move(ctx.writtenDigests);
    co_return result;
}

}   // namespace pyramid
