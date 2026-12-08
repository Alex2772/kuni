#include "AppBase.h"
#include "OpenAIMock.h"
#include "AUI/IO/AFileInputStream.h"
#include "AUI/IO/APath.h"
#include "util/await_synchronously.h"

#include <gmock/gmock.h>

namespace {

_<IOpenAIChat::StreamingResponse> makeSummaryResponse(AString text) {
    auto response = _new<IOpenAIChat::StreamingResponse>();
    response->response.raw = {
      .choices = {
        IOpenAIChat::Response::Choice {
          .index = 0,
          .message = IOpenAIChat::Message {
            .role = IOpenAIChat::Message::Role::ASSISTANT,
            .content = std::move(text),
          },
          .finish_reason = "stop",
        },
      },
    };
    response->completed.supplyValue();
    return response;
}

}   // namespace

TEST(AppBaseContextCompactionTest, ArchivesRetiredPrefixAndKeepsRecentMessages) {
    const APath workingDir = "test_data_context_compaction";
    workingDir.removeFileRecursive();
    AUI_DEFER { workingDir.removeFileRecursive(); };

    auto openAI = _new<OpenAIMock>();
    EXPECT_CALL(*openAI, chatStreaming(testing::_, testing::_)).Times(2).WillRepeatedly([](IOpenAIChat::Params, IOpenAIChat::Session) {
        return makeSummaryResponse("A useful compact summary with enough details to save into the diary.");
    });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .WillOnce(testing::Return(AFuture(std::valarray<double> { 0.1, 0.2, 0.3 })));

    AppBase app({ .workingDir = workingDir, .openAI = openAI });
    IOpenAIChat::Session context;
    context.sessionId = "test-session";
    context << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::USER,
        .content = "retired-1",
    };
    context << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::ASSISTANT,
        .content = "retired-2",
    };
    context << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::USER,
        .content = "keep-this-message",
    };

    util::await_synchronously(app.diaryDumpMessages(context, 2));

    ASSERT_EQ(context.size(), 1u);
    EXPECT_EQ(context.front().content, "keep-this-message");
    const auto archives = (workingDir / "context_archive").listDir();
    ASSERT_EQ(archives.size(), 1u);
    const auto archivedMessages =
        AJson::fromString(AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(archives.front()))));
    ASSERT_EQ(archivedMessages.asArray().size(), 2u);
    EXPECT_EQ(archivedMessages.asArray()[0]["content"].asString(), "retired-1");
    EXPECT_EQ(archivedMessages.asArray()[1]["content"].asString(), "retired-2");
}
