#pragma once

#include <AUI/Common/AString.h>

namespace util {

/**
 * @brief A diary piece after removal of leaked tool-call markup.
 */
struct SanitizedDiaryPiece {
    /**
     * @brief Piece text with the service markup removed, trimmed.
     */
    AString text;

    /**
     * @brief Number of markup tokens removed from the piece.
     */
    std::size_t tokensRemoved = 0;
};

/**
 * @brief Checks whether an angle-bracket token `<…>` is leaked tool-call markup rather than ordinary text.
 *
 * Matches:
 * - any token containing the fullwidth vertical bar U+FF5C — the DeepSeek DSML family, whatever the spelling
 *   inside, including the double-bar forms `<｜｜DSML｜｜…>` and their closing tags;
 * - ASCII special tokens of the form `<|name|>`;
 * - `<think>`, `</think>`, `<tool_call>` and `</tool_call>`.
 *
 * Ordinary Markdown (`<br>`, code fences, comparisons) does not match.
 */
[[nodiscard]] inline bool isServiceMarkupToken(AStringView token) {
    constexpr AStringView FULLWIDTH_VERTICAL_BAR = "\xEF\xBD\x9C";   // U+FF5C
    if (token.contains(FULLWIDTH_VERTICAL_BAR)) {
        return true;
    }
    if (token.length() >= 5 && token.startsWith("<|") && token.endsWith("|>")) {
        return true;
    }
    return token == "<think>" || token == "</think>" || token == "<tool_call>" || token == "</tool_call>";
}

// Alex2772 (10 Dec 2026): this guard lives in code, not in the prompt — a prompt cannot be trusted to keep the
// model from emitting tool calls as text. The piece is sanitized rather than rejected: the markup wraps real text.

/**
 * @brief Removes leaked tool-call markup from a diary piece, keeping the text wrapped inside it.
 *
 * Deletes every `<…>` token accepted by {@link isServiceMarkupToken} and tidies the whitespace left behind so the
 * words around a removed token do not glue together; a token that occupied a line of its own takes its line break
 * with it. The result is trimmed, so a piece that led with markup still starts with its title line. Plain text
 * without markup is returned unchanged apart from the trimming.
 */
[[nodiscard]] inline SanitizedDiaryPiece sanitizeDiaryPiece(AStringView piece) {
    auto isHws = [](char c) {
        return c == ' ' || c == '\t' || c == '\r';
    };

    AString result;
    result.reserve(piece.size());
    std::size_t tokensRemoved = 0;

    std::size_t i = 0;
    while (i < piece.size()) {
        std::size_t close = AStringView::npos;
        if (piece[i] == '<') {
            close = piece.find('>', i + 1);
        }
        if (close == AStringView::npos || !isServiceMarkupToken(piece.substr(i, close - i + 1))) {
            result += piece[i];
            i += 1;
            continue;
        }
        ++tokensRemoved;

        // whitespace hugging the cut
        auto left = i;
        while (left > 0 && isHws(piece[left - 1])) {
            --left;
        }
        auto right = close + 1;
        while (right < piece.size() && isHws(piece[right])) {
            ++right;
        }

        if ((left == 0 || piece[left - 1] == '\n') && (right == piece.size() || piece[right] == '\n')) {
            // the token occupies a line of its own: it takes the trailing line break (plus one blank line, if any)
            // with it, so no empty line is left behind
            i = right;
            if (i < piece.size()) {
                i += 1;   // the '\n' that terminated the token's line
                if (i < piece.size() && piece[i] == '\n') {
                    i += 1;
                }
            }
            continue;
        }
        // inline token: the whitespace already kept from the left side separates the words; one more space is
        // needed only when there was none on the left but some on the right
        if (left == i && right != close + 1) {
            result += ' ';
        }
        i = right;
    }

    return {
        .text = AString(AStringView(result).trim(" \t\r\n")),
        .tokensRemoved = tokensRemoved,
    };
}

}   // namespace util
