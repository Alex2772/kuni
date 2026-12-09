#pragma once

#include <chrono>
#include <iostream>
#include <map>
#include <optional>
#include <ostream>
#include <string_view>
#include <utility>

#include "IOpenAIChat.h"
#include "terminal.h"

/**
 * @brief Append-only terminal renderer for accumulated streaming responses.
 *
 * update() observes the first choice; fields must be accumulated, append-only snapshots. A shorter
 * snapshot starts a visibly labelled replacement block. Equal-size edits cannot be detected without
 * rereading old output. The caller serializes updates/finish and keeps the injected ostream alive.
 */
class TuiStreamingPrinter {
public:
    using Mode = util::terminal::Mode;

    struct Options {
        Mode mode = Mode::Auto;
        bool showReasoning = true;
        bool showTiming = true;
        std::optional<util::terminal::Environment> environment;
    };

    TuiStreamingPrinter() : TuiStreamingPrinter(std::cout, Options{}) {}
    explicit TuiStreamingPrinter(Options options) : TuiStreamingPrinter(std::cout, std::move(options)) {}
    explicit TuiStreamingPrinter(std::ostream& output) : TuiStreamingPrinter(output, Options{}) {}

    TuiStreamingPrinter(std::ostream& output, Options options)
      : mOutput(output),
        mOptions(std::move(options)),
        mEnvironment(mOptions.environment ? *mOptions.environment : util::terminal::detectEnvironment(output)),
        mColor(util::terminal::useColor(mOptions.mode, mEnvironment)) {}

    TuiStreamingPrinter(const TuiStreamingPrinter&) = delete;
    TuiStreamingPrinter& operator=(const TuiStreamingPrinter&) = delete;
    TuiStreamingPrinter(TuiStreamingPrinter&&) = delete;
    TuiStreamingPrinter& operator=(TuiStreamingPrinter&&) = delete;

    ~TuiStreamingPrinter() noexcept {
        try {
            finish();
        } catch (...) {
            // An output device failure must not terminate stack unwinding after a request failure.
        }
    }

    void update(const IOpenAIChat::Response& response) {
        if (mFinished || response.choices.empty()) return;
        const auto& message = response.choices.front().message;
        if (mOptions.showReasoning) {
            printField(message.reasoning_content, mReasoningContent, Section::ReasoningContent);
            printField(message.reasoning, mReasoning, Section::Reasoning);
        }
        printField(message.content, mContent, Section::Content);
        for (const auto& call : message.tool_calls) {
            if (call.index < 0 || call.index >= MAX_TOOL_CALLS) {
                if (!mInvalidToolIndexReported) {
                    mInvalidToolIndexReported = true;
                    select(Section::Warning);
                    write("invalid tool call index; omitted\n");
                }
                continue;
            }
            // Accumulated responses may contain empty placeholders for sparse tool indexes.
            if (call.function.name.empty() && call.function.arguments.empty()) continue;
            auto& state = mTools[call.index];
            printField(call.function.name, state.name, Section::ToolName, call.index);
            printField(call.function.arguments, state.arguments, Section::ToolArguments, call.index);
        }
        mOutput.flush();
    }

    // Explicit finish reports ostream failures; the destructor is a no-throw fallback. Both are
    // idempotent. It is valid to finish an empty response or one interrupted by a transport error.
    void finish() {
        if (mFinished) return;
        mFinished = true;
        finishField(mReasoningContent, Section::ReasoningContent);
        finishField(mReasoning, Section::Reasoning);
        finishField(mContent, Section::Content);
        for (auto& [index, state] : mTools) {
            finishField(state.name, Section::ToolName, index);
            finishField(state.arguments, Section::ToolArguments, index);
        }
        newline();
        mOutput.flush();
    }

private:
    static constexpr int64_t MAX_TOOL_CALLS = 1024;
    enum class Section { None, ReasoningContent, Reasoning, Content, ToolName, ToolArguments, Warning };

    struct FieldState {
        util::terminal::Utf8Cursor cursor;
        size_t observed = 0;
        bool restarted = false;
    };
    struct ToolCallState {
        FieldState name;
        FieldState arguments;
    };

    std::ostream& mOutput;
    Options mOptions;
    util::terminal::Environment mEnvironment;
    bool mColor;
    bool mFinished = false;
    bool mAtLineStart = true;
    bool mTimingPrinted = false;
    bool mInvalidToolIndexReported = false;
    Section mSection = Section::None;
    int64_t mToolIndex = -1;
    const std::chrono::steady_clock::time_point mStartTime = std::chrono::steady_clock::now();
    FieldState mReasoningContent;
    FieldState mReasoning;
    FieldState mContent;
    std::map<int64_t, ToolCallState> mTools;

    void write(std::string_view text) {
        if (text.empty()) return;
        mOutput.write(text.data(), static_cast<std::streamsize>(text.size()));
        mAtLineStart = text.back() == '\n';
    }

    void newline() {
        if (!mAtLineStart) write("\n");
    }

    void style(Section section) {
        if (!mColor) return;
        switch (section) {
            case Section::ReasoningContent:
            case Section::Reasoning: mOutput << "\033[90m"; break;
            case Section::ToolName: mOutput << "\033[36m"; break;
            case Section::ToolArguments:
            case Section::Warning: mOutput << "\033[33m"; break;
            default: break;   // Use the user's terminal foreground color for the answer.
        }
    }

    void resetStyle() {
        if (mColor) mOutput << "\033[0m";
    }

    void select(Section section, int64_t index = -1, bool restarted = false) {
        if (mSection == section && mToolIndex == index && !restarted) return;
        newline();
        if (!mTimingPrinted) {
            mTimingPrinted = true;
            if (mOptions.showTiming && mEnvironment.isTty) {
                const auto elapsed = std::chrono::steady_clock::now() - mStartTime;
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
                write("response (" + std::to_string(ms) + "ms)\n");
            }
        }
        style(section);
        switch (section) {
            case Section::ReasoningContent: write("reasoning_content"); break;
            case Section::Reasoning: write("reasoning"); break;
            case Section::Content: write("answer"); break;
            case Section::ToolName: write("tool[" + std::to_string(index) + "].name"); break;
            case Section::ToolArguments: write("tool[" + std::to_string(index) + "].arguments"); break;
            case Section::Warning: write("warning"); break;
            default: break;
        }
        if (restarted) write(" (stream restarted)");
        write(":\n");
        resetStyle();
        mSection = section;
        mToolIndex = index;
    }

    void printField(const AString& text, FieldState& state, Section section, int64_t index = -1) {
        // rc.33 AString owns UTF-8/std::string; bytes() gives a reference, not a conversion/copy.
        const std::string_view bytes(text.bytes());
        if (bytes.size() < state.observed) {
            state.cursor = {};
            state.restarted = true;
        }
        state.observed = bytes.size();
        if (state.cursor.offset >= bytes.size()) return;
        if (util::terminal::detail::decodeUtf8(bytes.substr(state.cursor.offset)).incomplete) {
            state.cursor.incomplete = true;
            return;
        }
        select(section, index, state.restarted);
        state.restarted = false;
        style(section);
        const auto result = util::terminal::writeSanitizedSuffix(mOutput, bytes, state.cursor);
        if (result.wrote) mAtLineStart = result.endsWithNewline;
        resetStyle();
    }

    void finishField(FieldState& state, Section section, int64_t index = -1) {
        if (!state.cursor.incomplete) return;
        state.cursor.incomplete = false;
        select(section, index, state.restarted);
        style(section);
        write("\xef\xbf\xbd");   // A response ending mid-code-point gets one visible replacement.
        resetStyle();
    }
};
