#pragma once

#include <algorithm>
#include <array>

#include <AUI/Common/AMap.h>
#include <AUI/Common/AOptional.h>
#include <AUI/Common/AString.h>
#include <AUI/Json/AJson.h>

#include "IOpenAIChat.h"
#include "fold_case.h"

// Alex2772 (19 Dec 2026):
// misc.tools_dedup: when the model asks a diary tool for something the conversation already holds, the tool
// answers with a one-line reference instead of repeating the content. These helpers are pure functions over an
// IOpenAIChat::Session so both paths that run tools can share them - the worker passes its temporary context
// straight through, and the proxy converts requestJson["messages"] (whose earlier rounds' assistant and tool
// messages are already there). They live in src/util/, not in src/tools/entry_common.h: OpenAITools.cpp (the
// rule-1 guard) is core plumbing and must not reach into the tool family's headers.

namespace context_dedup {

/**
 * @brief A reader tool whose complete result puts a note "in the context": the opening and closing markers of its
 *        successful output. A result missing either marker is partial (cut off) and does not count.
 */
struct Reader {
    AStringView toolName;
    AStringView openTag;
    AStringView closeTag;
};

inline constexpr std::array READERS {
    Reader { .toolName = "entry_read", .openTag = "<diary_entry", .closeTag = "</diary_entry>" },
    Reader { .toolName = "page_read", .openTag = "<page ", .closeTag = "</page>" },
    Reader { .toolName = "digest_read", .openTag = "<digest ", .closeTag = "</digest>" },
};

/**
 * @brief The canonical name of a note: trimmed, the `.md` suffix off, case-folded (ASCII and Cyrillic) - the way
 *        the readers resolve what the model passes them, so two spellings of one note meet on this key.
 */
inline AString noteNameKey(AStringView name) {
    AString result = AString(name).trim(" \t");
    if (result.endsWith(".md")) {
        result = AString(AStringView(result).substr(0, result.length() - 3));
    }
    return util::foldCase(result);
}

/**
 * @brief Parses tool-call arguments; nullopt when the model sent something that is not JSON.
 */
inline AOptional<AJson> parseArguments(AStringView arguments) {
    try {
        return AJson::fromString(AString(arguments));
    } catch (const AException&) {
        return std::nullopt;
    }
}

/**
 * @brief A canonical form of a JSON value: objects with their keys sorted, so two arguments are JSON-equal when
 *        their canonical forms are equal strings. AJson::Object keeps insertion order, and AJson equality would
 *        compare entries pairwise - {"a":1,"b":2} and {"b":2,"a":1} are JSON-equal but compare unequal.
 */
inline AString canonicalJson(const AJson& json) {
    if (json.isEmpty()) {
        return "u";
    }
    if (json.isNull()) {
        return "n";
    }
    if (json.isBool()) {
        return json.asBool() ? "b1" : "b0";
    }
    if (json.isNumber()) {
        return "d{}"_format(json.asNumber());
    }
    if (json.isString()) {
        return "s{}"_format(json.asString());
    }
    if (json.isArray()) {
        AString out = "[";
        for (const auto& element : json.asArray()) {
            out += canonicalJson(element);
            out += ",";
        }
        return out + "]";
    }
    AStringVector entries;
    for (const auto& [key, value] : json.asObject()) {
        entries << "{}={}"_format(key, canonicalJson(value));
    }
    entries.sort();
    return "{" + entries.join(",") + "}";
}

/**
 * @brief The canonical key of a tool call: the tool name and the canonical form of its arguments - what "the same
 *        call" means for {@link sameCallInContext} and for the per-batch memory in handleToolCalls.
 */
inline AString canonicalCallKey(AStringView toolName, const AJson& args) {
    return "{}({})"_format(AString(toolName), canonicalJson(args));
}

/**
 * @brief True when the session holds the tool result of the call with the given id (a non-empty TOOL message
 *        answered it).
 */
inline bool hasResult(const IOpenAIChat::Session& session, AStringView toolCallId) {
    if (toolCallId.empty()) {
        return false;
    }
    return std::any_of(session.begin(), session.end(), [&](const IOpenAIChat::Message& message) {
        return message.role == IOpenAIChat::Message::Role::TOOL && message.tool_call_id == toolCallId &&
               !message.content.empty();
    });
}

/**
 * @brief The first string property of a reader call's arguments (the `id` of #entry_read / #digest_read, the
 *       `title` of #page_read), canonicalized as a note name.
 */
inline AOptional<AString> noteNameArgument(const AJson& args) {
    if (auto object = args.asObjectOpt()) {
        for (const auto& [key, value] : *object) {
            if (auto name = value.asStringOpt()) {
                return noteNameKey(*name);
            }
        }
    }
    return std::nullopt;
}

/**
 * @brief True when the content carries both markers of a complete, successful read of this reader.
 */
inline bool isCompleteRead(AStringView content, const Reader& reader) {
    return content.contains(reader.openTag) && content.contains(reader.closeTag);
}

/**
 * @brief True when the conversation already holds a call of the tool with JSON-equal arguments, and its result.
 */
inline bool sameCallInContext(const IOpenAIChat::Session& session, AStringView toolName, const AJson& args) {
    const auto key = canonicalCallKey(toolName, args);
    for (const auto& message : session) {
        if (message.role != IOpenAIChat::Message::Role::ASSISTANT) {
            continue;
        }
        for (const auto& call : message.tool_calls) {
            if (call.function.name != toolName) {
                continue;
            }
            auto callArgs = parseArguments(call.function.arguments);
            if (!callArgs || canonicalCallKey(toolName, *callArgs) != key) {
                continue;
            }
            if (hasResult(session, call.id)) {
                return true;
            }
        }
    }
    return false;
}

/**
 * @brief The notes the conversation holds complete reader results of: canonical name -> the reader tool that
 *        opened it. A note is registered under the spelling its reader call used; a caller that knows several
 *        spellings of one note (the id, the note name, the aliases) looks them all up.
 * @details
 * Only a complete read counts: a call whose result misses the reader's closing marker (a truncated read) or
 * failed ("not found") is left out, so a partial or failed earlier read never suppresses a real one.
 */
inline AMap<AString, AString> openedNotes(const IOpenAIChat::Session& session) {
    AMap<AString, AString> result;
    for (const auto& message : session) {
        if (message.role != IOpenAIChat::Message::Role::ASSISTANT) {
            continue;
        }
        for (const auto& call : message.tool_calls) {
            const auto reader = std::find_if(READERS.begin(), READERS.end(), [&](const Reader& r) {
                return r.toolName == call.function.name;
            });
            if (reader == READERS.end()) {
                continue;
            }
            auto args = parseArguments(call.function.arguments);
            if (!args) {
                continue;
            }
            const IOpenAIChat::Message* toolMessage = nullptr;
            for (const auto& m : session) {
                if (m.role == IOpenAIChat::Message::Role::TOOL && m.tool_call_id == call.id && !m.content.empty()) {
                    toolMessage = &m;
                    break;
                }
            }
            if (toolMessage == nullptr || !isCompleteRead(toolMessage->content, *reader)) {
                continue;
            }
            if (auto name = noteNameArgument(*args)) {
                result.emplace(*name, AString(call.function.name));
            }
        }
    }
    return result;
}

/**
 * @brief True when one of the given note names (canonical) is already opened in the opened map of
 *        {@link openedNotes}.
 */
inline bool anyNameOpened(const AMap<AString, AString>& opened, const AVector<AString>& canonicalNames) {
    return std::any_of(canonicalNames.begin(), canonicalNames.end(), [&](const AString& name) {
        return opened.contains(name);
    });
}

/**
 * @brief The tool that already opened one of the given note spellings in the conversation, or nullopt.
 */
inline AOptional<AString> noteOpenedInContext(const IOpenAIChat::Session& session, const AVector<AString>& names) {
    const auto opened = openedNotes(session);
    for (const auto& name : names) {
        if (auto it = opened.find(noteNameKey(name)); it != opened.end()) {
            return it->second;
        }
    }
    return std::nullopt;
}

}   // namespace context_dedup
