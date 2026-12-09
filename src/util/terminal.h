#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#define KUNI_TERMINAL_UNDEF_NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#ifdef KUNI_TERMINAL_UNDEF_NOMINMAX
#undef NOMINMAX
#undef KUNI_TERMINAL_UNDEF_NOMINMAX
#endif
#else
#include <unistd.h>
#endif

namespace util::terminal {

enum class Mode { Auto, Plain, Color };

inline std::optional<Mode> parseMode(std::string_view value) noexcept {
    if (value == "auto") return Mode::Auto;
    if (value == "plain") return Mode::Plain;
    if (value == "color") return Mode::Color;
    return std::nullopt;
}

// Explicit injection also makes policy tests independent of the test runner's TTY/environment.
struct Environment {
    bool isTty = false;
    bool ansiSupported = false;
    std::string term;
    std::string noColor;
};

inline bool useColor(Mode mode, const Environment& environment) noexcept {
    // Even explicit color must not put terminal escape sequences into a pipe or file.
    if (mode == Mode::Plain || !environment.isTty || !environment.ansiSupported) return false;
    if (mode == Mode::Color) return true;
    return !environment.term.empty() && environment.term != "dumb" && environment.noColor.empty();
}

inline Environment detectEnvironment(std::ostream& output) {
    Environment result;
    if (const auto* term = std::getenv("TERM")) result.term = term;
    if (const auto* noColor = std::getenv("NO_COLOR")) result.noColor = noColor;

    // An arbitrary ostream has no portable file descriptor. Treat it as a plain sink unless its
    // owner supplies Environment explicitly. In particular, never infer its TTY from stdout.
    int descriptor = -1;
#if defined(_WIN32)
    if (&output == &std::cout) descriptor = _fileno(stdout);
    if (&output == &std::cerr || &output == &std::clog) descriptor = _fileno(stderr);
    if (descriptor < 0 || !_isatty(descriptor)) return result;
    const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(descriptor));
    DWORD consoleMode = 0;
    if (!GetConsoleMode(handle, &consoleMode)) return result;
    result.isTty = true;
    result.ansiSupported = (consoleMode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
    if (!result.ansiSupported) {
        result.ansiSupported = SetConsoleMode(handle, consoleMode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
    }
    // A native Windows console does not normally set TERM.
    if (result.term.empty()) result.term = "windows-console";
#else
    if (&output == &std::cout) descriptor = STDOUT_FILENO;
    if (&output == &std::cerr || &output == &std::clog) descriptor = STDERR_FILENO;
    result.isTty = descriptor >= 0 && ::isatty(descriptor) == 1;
    result.ansiSupported = result.isTty;
#endif
    return result;
}

namespace detail {

struct CodePoint {
    uint32_t value = 0;
    size_t length = 1;
    bool valid = false;
    bool incomplete = false;
};

// Reject overlong encodings, surrogate code points, stray continuations and values above U+10FFFF.
// An incomplete, otherwise valid prefix is left in the accumulated source for the next update.
inline CodePoint decodeUtf8(std::string_view bytes) noexcept {
    if (bytes.empty()) return {0, 0, false, true};
    const auto first = static_cast<unsigned char>(bytes[0]);
    if (first < 0x80) return {first, 1, true, false};
    size_t length;
    uint32_t value;
    if (first >= 0xc2 && first <= 0xdf) {
        length = 2;
        value = first & 0x1f;
    } else if (first >= 0xe0 && first <= 0xef) {
        length = 3;
        value = first & 0x0f;
    } else if (first >= 0xf0 && first <= 0xf4) {
        length = 4;
        value = first & 0x07;
    } else {
        return {};
    }
    for (size_t i = 1; i < length; ++i) {
        if (i == bytes.size()) return {0, 0, false, true};
        const auto next = static_cast<unsigned char>(bytes[i]);
        if ((next & 0xc0) != 0x80) return {};
        if (i == 1 && ((first == 0xe0 && next < 0xa0) || (first == 0xed && next >= 0xa0) ||
                       (first == 0xf0 && next < 0x90) || (first == 0xf4 && next >= 0x90))) {
            return {};
        }
        value = (value << 6) | (next & 0x3f);
    }
    return {value, length, true, false};
}

inline bool mustEscape(uint32_t value) noexcept {
    return (value < 0x20 && value != '\n' && value != '\t') || (value >= 0x7f && value <= 0x9f) ||
           value == 0x061c || value == 0x200e || value == 0x200f || (value >= 0x202a && value <= 0x202e) ||
           (value >= 0x2066 && value <= 0x2069);
}

inline void writeEscape(std::ostream& output, uint32_t value) {
    constexpr char HEX[] = "0123456789ABCDEF";
    if (value <= 0x7f) {
        const char escaped[] = {'\\', 'x', HEX[(value >> 4) & 0xf], HEX[value & 0xf]};
        output.write(escaped, sizeof(escaped));
    } else {
        const char escaped[] = {'\\', 'u', HEX[(value >> 12) & 0xf], HEX[(value >> 8) & 0xf],
                                HEX[(value >> 4) & 0xf], HEX[value & 0xf]};
        output.write(escaped, sizeof(escaped));
    }
}

}   // namespace detail

struct Utf8Cursor {
    size_t offset = 0;
    bool incomplete = false;
};

struct WriteResult {
    bool wrote = false;
    bool endsWithNewline = false;
};

// Write only the unconsumed suffix, directly from its owner's UTF-8 storage. Keep no views between
// calls. Escape terminal controls rather than attempting to recognize every possible ANSI sequence.
inline WriteResult writeSanitizedSuffix(std::ostream& output, std::string_view bytes, Utf8Cursor& cursor) {
    WriteResult result;
    cursor.incomplete = false;
    size_t runStart = cursor.offset;
    auto flushRun = [&] {
        if (cursor.offset != runStart) {
            output.write(bytes.data() + runStart, static_cast<std::streamsize>(cursor.offset - runStart));
        }
    };
    while (cursor.offset < bytes.size()) {
        const auto codePoint = detail::decodeUtf8(bytes.substr(cursor.offset));
        if (codePoint.incomplete) {
            cursor.incomplete = true;
            break;
        }
        result.wrote = true;
        result.endsWithNewline = codePoint.valid && codePoint.value == '\n';
        if (!codePoint.valid || detail::mustEscape(codePoint.value)) {
            flushRun();
            if (codePoint.valid) {
                detail::writeEscape(output, codePoint.value);
            } else {
                output.write("\xef\xbf\xbd", 3);   // U+FFFD
            }
            cursor.offset += codePoint.length;
            runStart = cursor.offset;
        } else {
            cursor.offset += codePoint.length;
        }
    }
    flushRun();
    return result;
}

}   // namespace util::terminal
