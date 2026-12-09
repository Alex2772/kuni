#include <gtest/gtest.h>

#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

#include "util/tui_streaming.h"

namespace {

TuiStreamingPrinter::Options plainOptions() {
    TuiStreamingPrinter::Options options;
    options.mode = TuiStreamingPrinter::Mode::Plain;
    options.showTiming = false;
    return options;
}

IOpenAIChat::Response responseWithChoice() {
    IOpenAIChat::Response response{};
    response.choices.emplace_back();
    response.choices.back().index = 0;
    return response;
}

IOpenAIChat::Message& message(IOpenAIChat::Response& response) {
    return response.choices.front().message;
}

void setBytes(IOpenAIChat::String& text, std::string_view bytes) {
    // Deliberately preserve incomplete/invalid UTF-8 to exercise the rendering boundary.
    text.bytes().assign(bytes);
}

IOpenAIChat::Message::ToolCall tool(int64_t index, const char* name, const char* arguments) {
    IOpenAIChat::Message::ToolCall result;
    result.index = index;
    result.function.name = name;
    result.function.arguments = arguments;
    return result;
}

}   // namespace

TEST(TuiTerminal, ParsesOnlyDocumentedModes) {
    using util::terminal::Mode;
    EXPECT_EQ(util::terminal::parseMode("auto"), Mode::Auto);
    EXPECT_EQ(util::terminal::parseMode("plain"), Mode::Plain);
    EXPECT_EQ(util::terminal::parseMode("color"), Mode::Color);
    EXPECT_FALSE(util::terminal::parseMode(""));
    EXPECT_FALSE(util::terminal::parseMode("always"));
    EXPECT_FALSE(util::terminal::parseMode("Auto"));
    EXPECT_FALSE(util::terminal::parseMode("auto "));
}

TEST(TuiTerminal, AutomaticColorHonorsNoColorTermAndTty) {
    using util::terminal::Environment;
    using util::terminal::Mode;
    using util::terminal::useColor;
    EXPECT_TRUE(useColor(Mode::Auto, Environment{true, true, "xterm-256color", ""}));
    EXPECT_FALSE(useColor(Mode::Auto, Environment{true, true, "xterm", "1"}));
    EXPECT_FALSE(useColor(Mode::Auto, Environment{true, true, "xterm", "0"}));
    EXPECT_FALSE(useColor(Mode::Auto, Environment{true, true, "dumb", ""}));
    EXPECT_FALSE(useColor(Mode::Auto, Environment{true, true, "", ""}));
    EXPECT_FALSE(useColor(Mode::Auto, Environment{false, true, "xterm", ""}));
    EXPECT_FALSE(useColor(Mode::Auto, Environment{true, false, "xterm", ""}));
}

TEST(TuiTerminal, ExplicitColorOverridesPreferencesButNeverColorsPipesOrUnsupportedConsoles) {
    using util::terminal::Environment;
    using util::terminal::Mode;
    using util::terminal::useColor;
    EXPECT_TRUE(useColor(Mode::Color, Environment{true, true, "dumb", "1"}));
    EXPECT_FALSE(useColor(Mode::Color, Environment{false, true, "xterm", ""}));
    EXPECT_FALSE(useColor(Mode::Color, Environment{true, false, "xterm", ""}));
    EXPECT_FALSE(useColor(Mode::Plain, Environment{true, true, "xterm", ""}));
}

TEST(TuiTerminal, ArbitraryOstreamDoesNotInheritStdoutTerminal) {
    std::ostringstream output;
    EXPECT_FALSE(util::terminal::detectEnvironment(output).isTty);
    auto response = responseWithChoice();
    message(response).reasoning = "reason";
    message(response).content = "answer";
    {
        TuiStreamingPrinter printer(output);
        printer.update(response);
    }
    EXPECT_EQ(output.str(), "reasoning:\nreason\nanswer:\nanswer\n");
    EXPECT_EQ(output.str().find('\x1b'), std::string::npos);
}

TEST(TuiStreaming, ContentIsAnIncrementalSuffixAndRepeatedUpdateDoesNothing) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    message(response).content = "Hello";
    printer.update(response);
    const auto first = output.str();
    printer.update(response);
    EXPECT_EQ(output.str(), first);
    message(response).content += ", world!";
    printer.update(response);
    printer.finish();
    EXPECT_EQ(output.str(), "answer:\nHello, world!\n");
    printer.finish();
    message(response).content += "ignored after finish";
    printer.update(response);
    EXPECT_EQ(output.str(), "answer:\nHello, world!\n");
}

TEST(TuiStreaming, EveryUtf8ByteBoundaryAndReallocationPreserveCharacters) {
    const std::string text = "Привет, 東京 😺 Û\n";
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    for (size_t length = 0; length <= text.size(); ++length) {
        setBytes(message(response).content, std::string_view(text).substr(0, length));
        message(response).content.bytes().shrink_to_fit();
        printer.update(response);
        const auto beforeRepeat = output.str();
        printer.update(response);
        EXPECT_EQ(output.str(), beforeRepeat) << "byte boundary " << length;
    }
    printer.finish();
    EXPECT_EQ(output.str(), "answer:\n" + text);
}

TEST(TuiStreaming, PartialLeadingCodePointWaitsUntilComplete) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    setBytes(message(response).content, "\xf0\x9f");
    printer.update(response);
    EXPECT_TRUE(output.str().empty());
    setBytes(message(response).content, "\xf0\x9f\x98\xba");
    printer.update(response);
    printer.finish();
    EXPECT_EQ(output.str(), "answer:\n😺\n");
}

TEST(TuiStreaming, FinalPartialCodePointIsReplacedExactlyOnceWithoutRetainingSource) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    {
        auto response = responseWithChoice();
        setBytes(message(response).content, "x\xe2\x82");
        printer.update(response);
        printer.update(response);
        EXPECT_EQ(output.str(), "answer:\nx");
    }
    printer.finish();
    printer.finish();
    EXPECT_EQ(output.str(), "answer:\nx\xef\xbf\xbd\n");
}

TEST(TuiStreaming, InvalidContinuationAfterPartialPrefixDoesNotSwallowFollowingText) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    setBytes(message(response).content, "\xf0\x9f");
    printer.update(response);
    setBytes(message(response).content, "\xf0\x9f" "ok");
    printer.update(response);
    printer.finish();
    EXPECT_EQ(output.str(), "answer:\n\xef\xbf\xbd\xef\xbf\xbdok\n");
}

TEST(TuiStreaming, ClearingPartialPrefixDoesNotPrintAStaleReplacementAtFinish) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    setBytes(message(response).content, "\xe2\x82");
    printer.update(response);
    message(response).content.clear();
    printer.update(response);
    printer.finish();
    EXPECT_TRUE(output.str().empty());
}

TEST(TuiStreaming, InvalidUtf8IsReplacedAndNeverPassedThrough) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    // Stray continuation, overlong encoding, surrogate, code point above U+10FFFF, invalid lead.
    const std::string invalid = "\x80\xc0\xaf\xed\xa0\x80\xf4\x90\x80\x80\xff";
    setBytes(message(response).content, invalid);
    printer.update(response);
    printer.finish();
    std::string expected = "answer:\n";
    for (size_t i = 0; i < invalid.size(); ++i) expected += "\xef\xbf\xbd";
    EXPECT_EQ(output.str(), expected + "\n");
}

TEST(TuiStreaming, EscapesTerminalControlsIncludingSplitOscCsiAndBidi) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    setBytes(message(response).content, "safe\x1b");
    printer.update(response);
    std::string controls = "safe\x1b]52;c;payload\x07\x1b[2J\r\b";
    controls.push_back('\0');
    controls += "\x7f\xc2\x9b\xe2\x80\xae\n\tend";
    setBytes(message(response).content, controls);
    printer.update(response);
    printer.finish();
    EXPECT_EQ(output.str(), "answer:\nsafe\\x1B]52;c;payload\\x07\\x1B[2J\\x0D\\x08\\x00\\x7F"
                            "\\u009B\\u202E\n\tend\n");
    for (unsigned char byte : output.str()) {
        EXPECT_TRUE(byte >= 0x20 || byte == '\n' || byte == '\t') << static_cast<unsigned>(byte);
    }
}

TEST(TuiStreaming, AllC0AndC1ControlsAreVisibleExceptTabAndNewline) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    std::string controls;
    std::string expected = "answer:\n";
    constexpr char HEX[] = "0123456789ABCDEF";
    for (unsigned value = 0; value <= 0x9f; ++value) {
        if (value >= 0x20 && value < 0x7f) continue;
        if (value < 0x80) {
            controls += static_cast<char>(value);
        } else {
            controls += '\xc2';
            controls += static_cast<char>(value);
        }
        if (value == '\t' || value == '\n') {
            expected += static_cast<char>(value);
        } else {
            expected += value < 0x80 ? "\\x" : "\\u00";
            expected += HEX[value >> 4];
            expected += HEX[value & 0xf];
        }
    }
    setBytes(message(response).content, controls);
    printer.update(response);
    printer.finish();
    EXPECT_EQ(output.str(), expected + "\n");
}

TEST(TuiStreaming, ReasoningFieldsAndAnswerCanAlternateWithoutJoiningUnrelatedText) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    message(response).reasoning_content = "first";
    message(response).reasoning = "second";
    message(response).content = "answer";
    printer.update(response);
    message(response).reasoning += "+late";
    message(response).content += "+more";
    printer.update(response);
    printer.finish();
    EXPECT_EQ(output.str(), "reasoning_content:\nfirst\nreasoning:\nsecond\nanswer:\nanswer\n"
                            "reasoning:\n+late\nanswer:\n+more\n");
}

TEST(TuiStreaming, HidingReasoningDoesNotLeakItOrAffectAnswer) {
    std::ostringstream output;
    auto options = plainOptions();
    options.showReasoning = false;
    TuiStreamingPrinter printer(output, options);
    auto response = responseWithChoice();
    message(response).reasoning_content = "private1";
    message(response).reasoning = "private2";
    printer.update(response);
    EXPECT_TRUE(output.str().empty());
    message(response).content = "visible";
    printer.update(response);
    printer.finish();
    EXPECT_EQ(output.str(), "answer:\nvisible\n");
}

TEST(TuiStreaming, FragmentedToolNameAndArgumentsAreBothRenderedOnce) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    message(response).tool_calls.push_back(tool(0, "get_", ""));
    printer.update(response);
    message(response).tool_calls[0].function.name += "weather";
    message(response).tool_calls[0].function.arguments = "{\"city\":";
    printer.update(response);
    printer.update(response);
    message(response).tool_calls[0].function.arguments += "\"東京\"}";
    printer.update(response);
    printer.finish();
    EXPECT_EQ(output.str(), "tool[0].name:\nget_weather\ntool[0].arguments:\n{\"city\":\"東京\"}\n");
}

TEST(TuiStreaming, ArgumentsBeforeNameAndInterleavedCallsRemainIdentifiable) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    auto& calls = message(response).tool_calls;
    calls.push_back(tool(0, "", "{a:"));
    calls.push_back(tool(7, "second", "{b:"));
    printer.update(response);
    calls[0].function.name = "first";
    calls[0].function.arguments += "1}";
    calls[1].function.arguments += "2}";
    printer.update(response);
    printer.finish();
    EXPECT_EQ(output.str(), "tool[0].arguments:\n{a:\ntool[7].name:\nsecond\ntool[7].arguments:\n{b:\n"
                            "tool[0].name:\nfirst\ntool[0].arguments:\n1}\ntool[7].arguments:\n2}\n");
}

TEST(TuiStreaming, SanitizesToolNamesArgumentsAndReasoningAsWellAsContent) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    message(response).reasoning = "r\x1b[2J";
    message(response).tool_calls.push_back(tool(0, "bad\x1b[1m", "x\r\b"));
    printer.update(response);
    printer.finish();
    EXPECT_EQ(output.str(), "reasoning:\nr\\x1B[2J\ntool[0].name:\nbad\\x1B[1m\n"
                            "tool[0].arguments:\nx\\x0D\\x08\n");
}

TEST(TuiStreaming, RejectsNegativeAndHugeToolIndexesWithoutAllocationOrLosingValidCalls) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    auto& calls = message(response).tool_calls;
    calls.push_back(tool(-1, "negative", "hidden"));
    calls.push_back(tool(std::numeric_limits<int64_t>::max(), "huge", "hidden"));
    calls.push_back(tool(1024, "outside", "hidden"));
    calls.push_back(tool(1023, "valid", "{}"));
    printer.update(response);
    printer.update(response);
    printer.finish();
    EXPECT_EQ(output.str(), "warning:\ninvalid tool call index; omitted\n"
                            "tool[1023].name:\nvalid\ntool[1023].arguments:\n{}\n");
}

TEST(TuiStreaming, EmptySparseToolSlotsDoNotProduceOutput) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    message(response).tool_calls.resize(20);
    printer.update(response);
    printer.finish();
    EXPECT_TRUE(output.str().empty());
}

TEST(TuiStreaming, DefaultIndexInSparsePlaceholderDoesNotResetActiveToolZero) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    auto& calls = message(response).tool_calls;
    calls.resize(8);
    calls[0] = tool(0, "first", "{a:");
    calls[7] = tool(7, "second", "{b:");
    printer.update(response);
    const auto beforeRepeat = output.str();
    printer.update(response);
    EXPECT_EQ(output.str(), beforeRepeat);
    calls[0].function.arguments += "1}";
    calls[7].function.arguments += "2}";
    printer.update(response);
    printer.finish();
    EXPECT_EQ(output.str(), "tool[0].name:\nfirst\ntool[0].arguments:\n{a:\ntool[7].name:\nsecond\n"
                            "tool[7].arguments:\n{b:\ntool[0].arguments:\n1}\ntool[7].arguments:\n2}\n");
}

TEST(TuiStreaming, ShorterSnapshotsStartLabelledReplacementRatherThanSkippingText) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    message(response).content = "previous";
    printer.update(response);
    message(response).content.clear();
    printer.update(response);
    message(response).content = "new";
    printer.update(response);
    message(response).content += " text";
    printer.update(response);
    printer.finish();
    EXPECT_EQ(output.str(), "answer:\nprevious\nanswer (stream restarted):\nnew text\n");
}

TEST(TuiStreaming, EmptyResponsesAndEmptyCompletionEmitNothing) {
    std::ostringstream output;
    {
        TuiStreamingPrinter printer(output, plainOptions());
        printer.update(IOpenAIChat::Response{});
        printer.update(responseWithChoice());
        printer.finish();
        printer.finish();
    }
    EXPECT_TRUE(output.str().empty());
}

TEST(TuiStreaming, DisplaysOnlyTheFirstChoice) {
    std::ostringstream output;
    TuiStreamingPrinter printer(output, plainOptions());
    auto response = responseWithChoice();
    message(response).content = "first";
    response.choices.emplace_back();
    response.choices.back().message.content = "second";
    printer.update(response);
    printer.finish();
    EXPECT_EQ(output.str(), "answer:\nfirst\n");
}

TEST(TuiStreaming, DestructorClosesInterruptedResponseWithoutClaimingSuccess) {
    std::ostringstream output;
    EXPECT_THROW({
        TuiStreamingPrinter printer(output, plainOptions());
        auto response = responseWithChoice();
        message(response).tool_calls.push_back(tool(1, "call", "{partial"));
        printer.update(response);
        throw std::runtime_error("transport error");
    }, std::runtime_error);
    EXPECT_EQ(output.str(), "tool[1].name:\ncall\ntool[1].arguments:\n{partial\n");
}

TEST(TuiStreaming, DestructorDoesNotThrowWhenOutputDeviceFails) {
    std::ostringstream output;
    EXPECT_NO_THROW({
        TuiStreamingPrinter printer(output, plainOptions());
        output.exceptions(std::ios::badbit);
        try {
            output.setstate(std::ios::badbit);
        } catch (const std::ios_base::failure&) {
        }
    });
    EXPECT_TRUE(output.bad());
}

TEST(TuiStreaming, ColorModeUsesOnlyRendererStylesAndResetsBeforeReturning) {
    std::ostringstream output;
    auto options = plainOptions();
    options.mode = TuiStreamingPrinter::Mode::Color;
    options.environment = util::terminal::Environment{true, true, "dumb", "1"};
    TuiStreamingPrinter printer(output, options);
    auto response = responseWithChoice();
    message(response).reasoning = "r\x1b[2J";
    printer.update(response);
    EXPECT_EQ(output.str(), "\x1b[90mreasoning:\n\x1b[0m\x1b[90mr\\x1B[2J\x1b[0m");
    const auto first = output.str();
    printer.update(response);
    EXPECT_EQ(output.str(), first);
    printer.finish();
    const auto finished = output.str();
    printer.finish();
    EXPECT_EQ(output.str(), finished);
}

TEST(TuiStreaming, ExplicitColorStillProducesNoAnsiForPipeEnvironment) {
    std::ostringstream output;
    auto options = plainOptions();
    options.mode = TuiStreamingPrinter::Mode::Color;
    options.environment = util::terminal::Environment{false, true, "xterm", ""};
    TuiStreamingPrinter printer(output, options);
    auto response = responseWithChoice();
    message(response).reasoning = "r";
    printer.update(response);
    printer.finish();
    EXPECT_EQ(output.str(), "reasoning:\nr\n");
}
