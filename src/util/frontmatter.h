#pragma once

#include <AUI/Common/AOptional.h>
#include <AUI/Common/AString.h>

#include <cstdint>

/**
 * @brief Shared low-level helpers of the tolerant block-YAML frontmatter reader.
 * @details
 * Used by both Diary (entry notes) and Pages (page notes): both live in the same Obsidian vault and
 * must survive the same rewrites (Obsidian quotes scalars arbitrarily, reorders keys, switches
 * between block and flow style).
 */
namespace util {

inline bool isSpaceAscii(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }

inline std::string_view trimAscii(std::string_view s) {
    while (!s.empty() && isSpaceAscii(s.front())) {
        s.remove_prefix(1);
    }
    while (!s.empty() && isSpaceAscii(s.back())) {
        s.remove_suffix(1);
    }
    return s;
}

inline std::string_view stripCarriageReturn(std::string_view line) {
    if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
    }
    return line;
}

inline bool isBlankLine(std::string_view line) {
    for (char c : line) {
        if (!isSpaceAscii(c)) {
            return false;
        }
    }
    return true;
}

/**
 * @brief Strips one pair of surrounding quotes (single or double), as Obsidian quotes scalars arbitrarily.
 */
inline std::string_view unquote(std::string_view s) {
    if (s.size() >= 2 && (s.front() == '"' || s.front() == '\'') && s.back() == s.front()) {
        return s.substr(1, s.size() - 2);
    }
    return s;
}

/**
 * @brief Parses one item of a frontmatter list: a numeric Telegram id.
 * @details
 * Accepts plain integers (block and flow form) and quoted scalars, as Obsidian quotes values
 * arbitrarily. Anything else is dropped.
 */
inline AOptional<std::int64_t> parseFrontmatterInt(std::string_view item) {
    const auto unquoted = unquote(trimAscii(item));
    std::string_view digits = unquoted;
    if (digits.starts_with('-')) {
        digits.remove_prefix(1);
    }
    if (digits.empty()) {
        return std::nullopt;
    }
    for (char c : digits) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
    }
    return AString(unquoted).toLong();
}

/**
 * @brief Strips the `-` marker of a block-form list item; nullopt when the line is not a list item.
 */
inline AOptional<std::string_view> blockListItem(std::string_view line) {
    auto trimmed = trimAscii(line);
    if (!trimmed.empty() && trimmed.front() == '-') {
        return trimmed.substr(1);
    }
    return std::nullopt;
}

struct FrontmatterRange {
    /** raw lines between the delimiters, without the delimiting newlines */
    std::string_view lines;

    /** everything after the closing delimiter line */
    std::string_view body;
};

/**
 * @brief Locates the frontmatter block of a note.
 * @details
 * The frontmatter is taken only when the file starts with `---` (a UTF-8 BOM and leading blank lines are allowed) and
 * ends at the next line that is exactly `---` or `...`. A file without a (terminated) frontmatter is entirely body.
 */
inline AOptional<FrontmatterRange> findFrontmatter(std::string_view text) {
    auto lineAt = [&](std::size_t from) {
        auto eol = text.find('\n', from);
        return std::pair { stripCarriageReturn(text.substr(from, std::min(eol, text.size()) - from)), eol };
    };
    constexpr std::string_view UTF8_BOM = "\xEF\xBB\xBF";
    std::size_t pos = 0;
    if (text.substr(0, UTF8_BOM.size()) == UTF8_BOM) {
        pos = UTF8_BOM.size();
    }
    // the opening delimiter is the first non-blank line
    for (;;) {
        if (pos >= text.size()) {
            return std::nullopt;
        }
        auto [line, eol] = lineAt(pos);
        if (line != "---") {
            if (!isBlankLine(line) || eol == std::string_view::npos) {
                return std::nullopt;
            }
            pos = eol + 1;
            continue;
        }
        const auto contentBegin = eol == std::string_view::npos ? text.size() : eol + 1;
        // the closing delimiter is the next line that is exactly `---` or `...`
        for (auto search = contentBegin; search < text.size();) {
            auto [candidate, candidateEol] = lineAt(search);
            if (candidate == "---" || candidate == "...") {
                const auto bodyBegin = candidateEol == std::string_view::npos ? text.size() : candidateEol + 1;
                // drop the newline that terminates the last frontmatter line
                const auto contentEnd = search > contentBegin ? search - 1 : search;
                return FrontmatterRange {
                  .lines = text.substr(contentBegin, contentEnd - contentBegin),
                  .body = text.substr(bodyBegin),
                };
            }
            if (candidateEol == std::string_view::npos) {
                break;
            }
            search = candidateEol + 1;
        }
        // unterminated frontmatter: treat the whole text as body
        return std::nullopt;
    }
}

}   // namespace util
