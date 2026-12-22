#pragma once
#include "AUI/Common/AByteBuffer.h"
#include "AUI/IO/AFileInputStream.h"
#include "AUI/IO/APath.h"
#include "AUI/Json/AJson.h"
#include "AppBase.h"
#include "MaintenanceLog.h"
#include "OpenAIChatImpl.h"

#include <gmock/gmock.h>

static const auto TEST_DATA = APath(__FILE__).parent() / "data";


/**
 * @brief Points the maintenance journal at a scratch file for the test and restores the disabled state afterwards:
 *       the journal is a process-wide singleton shared by all suites. The scratch file is removed first, so the
 *       test reads only its own lines.
 */
struct MaintenanceJournalGuard {
    APath file;

    explicit MaintenanceJournalGuard(AStringView name) : file(APath("test_data") / AString(name)) {
        if (file.isRegularFileExists()) {
            file.removeFile();
        }
        maintenance_log::enable(file);
    }
    ~MaintenanceJournalGuard() { maintenance_log::disable(); }
};


/**
 * @brief The journal file's lines as parsed JSON objects, in order (a trailing fragment of an interrupted write
 *       would not parse and is skipped, as the report script does).
 */
inline AVector<AJson> readMaintenanceJournal(const APath& file) {
    AVector<AJson> lines;
    if (!file.isRegularFileExists()) {
        return lines;
    }
    for (const auto& line : AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(file))).split('\n')) {
        if (line.empty()) {
            continue;
        }
        try {
            lines << AJson::fromString(line);
        } catch (const AException&) {
        }
    }
    return lines;
}


/**
 * @brief The empty conversation of an OpenAITools::Ctx a test does not need a real one for.
 * @details
 * A reference member of OpenAITools::Ctx may not be initialised with a braced `{}`: `{}` binds the reference to a
 * temporary that dies at the end of the constructing full-expression, and the returned or stored Ctx carries
 * dangling references from then on - the handlers are coroutines that read them after their first co_await, which
 * is undefined behaviour by construction (CI crashed there once tools_dedup made entry_search read the context at
 * a resume point). A reference member does not extend a temporary's lifetime. These return references to
 * function-local statics: the objects outlive every handler.
 */
inline const IOpenAIChat::Session& emptySession() {
    static const IOpenAIChat::Session session;
    return session;
}

inline const AVector<IOpenAIChat::Message::ToolCall>& noToolCalls() {
    static const AVector<IOpenAIChat::Message::ToolCall> calls;
    return calls;
}


class AppMock : public AppBase {
public:
    AppMock(): AppBase({
        .openAI = _new<OpenAIChatImpl>(),
    }) {
    }

    MOCK_METHOD(void, telegramPostMessage, (const AString& message), ());
    MOCK_METHOD(AString, openChat, (), ());

protected:
    void updateTools(OpenAITools& actions, const IOpenAIChat::Session& temporaryContext) override {
        AppBase::updateTools(actions, temporaryContext);
        actions.insert({
            .name = "send_telegram_message",
            .description = "Sends a message to the chat",
            .parameters =
                {
                    .properties =
                        {
                            {"text", {.type = "string", .description = "Contents of the message"}},
                        },
                    .required = {"text"},
                },
            .handler = [this](OpenAITools::Ctx ctx) -> AFuture<AString> {
                const auto& object = ctx.args.asObjectOpt().valueOrException("object expected");
                auto message = object["text"].asStringOpt().valueOrException("`text` string expected");
                telegramPostMessage(message);
                co_return "Message sent successfully. Warning: you have sent a message. Consider not spamming by using `wait` call.";
            },
        });
        actions.insert({
            .name = "open_chat",
            .description = "Get chat messages",
            .handler = [this](OpenAITools::Ctx ctx) -> AFuture<AString> {
                co_return openChat();
            },
        });
    }
};


static void populateUnrelatedDiaryEntries() {
    // copy md files from tests/data/random_diary_entries.
    // these diary entries are actual output of real Kuni instance, roughly from March 2026, slightly distilled
    // to avoid duplication and compromising some personal information.
    // these entries are needed specifically to add real world data to these unit tests and make the task
    // of quering a bit more challenging.

    auto diaryDir = APath("test_data") / "diary";
    diaryDir.makeDirs();

    for (const auto& f: (TEST_DATA / "random_diary_entries").listDir()) {
        APath::copy(f, diaryDir / f.filename());
    }
}
