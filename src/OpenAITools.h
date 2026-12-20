#pragma once
#include <chrono>
#include "AUI/Common/AString.h"
#include "AUI/Common/AVector.h"
#include "AUI/Json/AJson.h"
#include "IOpenAIChat.h"
#include "MetricsBreadcumbs.h"

namespace page_injection {
struct OpenChatInjection;
}

/**
 * @brief The default tool-call context: an empty conversation.
 * @note Alex2772 (14 Dec 2026): a named object with static storage, not a `{}` default argument on purpose: a
 * temporary bound to the reference parameter of a coroutine dies with the caller's full-expression, and a call
 * that stores the returned future instead of co_awaiting it right away would then read a dead session.
 */
inline const IOpenAIChat::Session kEmptyTemporaryContext {};

struct OpenAITools {
    struct Ctx {
        ALogger& logger = ALogger::global();
        OpenAITools& tools;
        AJson args;
        const IOpenAIChat::Session& temporaryContext;
        const AVector<IOpenAIChat::Message::ToolCall>& allToolCalls;

        /**
         * @brief Where the chat-open handler reports what the conversation is about: the header line and the
         *       page references it resolved.
         * @details
         * Set only when the handler runs as a notification's shortcut open (see processShortcutOpen): the
         * handler fills it and the notification cycle composes the message around the returned body. A plain
         * tool call passes null and composes its own result text.
         */
        page_injection::OpenChatInjection* openChatInjection = nullptr;
    };
    using Handler = std::function<AFuture<AString>(Ctx ctx)>;

    struct Tool {
        AString type = "function";
        AString name;
        AString description;
        struct Parameters {
            AString type = "object";
            struct Property {
                AString type = "string";
                AString description;

                /**
                 * @brief Adds "null" to this property's type union.
                 * @details
                 * vibecode.moe (and OpenAI strict mode in general) requires every property to be listed in
                 * `required`; genuinely optional properties must instead be made nullable this way.
                 */
                bool nullable = false;

                /**
                 * @brief Adds "array" to this property's type union, meaning the LLM may pass either a single
                 * value of `type` or an array of `items`.
                 */
                bool orArray = false;

                /**
                 * @brief Element schema. Required when `type == "array"` or `orArray == true`.
                 */
                _<Property> items;

                static _<Property> make(Property p) { return _new<Property>(std::move(p)); }
            };
            AMap<AString, Property> properties;
            AVector<AString> required; // required properties
            bool additionalProperties = false;
        } parameters;
        bool strict = true;

        /**
         * @brief Marks a stateless diary tool (the readers entry_read/page_read/digest_read and the searches
         *       entry_grep/entry_search) whose repeated call is answered by a stub when misc.tools_dedup is on:
         *       the context already holds this exact call with JSON-equal arguments and its result. Never set on
         *       a tool with side effects or one whose answer changes with time. Not serialised: the LLM-visible
         *       schema of the tool is untouched.
         */
        bool dedupWhenRepeated = false;

        Handler handler;
    };

    OpenAITools(std::initializer_list<Tool> tools);

    /**
     * @brief Optional hook fired after each tool call handler completes successfully.
     * Not called if the handler throws. Set by AppBase::updateTools to emit AppBase::toolCallFired.
     * @param toolName name of the tool that was just executed.
     * @param duration wall-clock time spent inside the tool's handler (from dispatch to completion).
     */
    AVector<std::function<void(const AString& toolName, std::chrono::milliseconds duration)>> onAfterToolCall;

    AFuture<IOpenAIChat::Session> handleToolCalls(
        const AVector<IOpenAIChat::Message::ToolCall>& toolCalls,
        const _<MetricsBreadcumbs>& metricsBreadCumbs = nullptr,
        const IOpenAIChat::Session& temporaryContext = kEmptyTemporaryContext,
        ALogger& logger = ALogger::global());

    AJson asJson() const;

    [[nodiscard]] AMap<AString, Tool> handlers() const { return mHandlers; }
    [[nodiscard]] AMap<AString, Tool>& handlers() { return mHandlers; }

    void insert(Tool tool) { mHandlers[tool.name] = std::move(tool); }
    void insertIfNotContains(Tool tool) {
        if (mHandlers.contains(tool.name)) {
            return;
        }
        mHandlers[tool.name] = std::move(tool);
    }

private:
    AMap<AString, Tool> mHandlers;
};
