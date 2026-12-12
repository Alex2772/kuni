//
// Tests for the context ids (llmui::collectContextIds): the application side's knowledge of the Telegram
// message format, the only place that scrapes sender_id/chat_id/user_id out of the dumped context so the
// diary's save path can stay ignorant of it. Offline, fictional cast only.
//

#include <llmui/context_ids.h>

#include <gtest/gtest.h>

TEST(ContextIdsUnit, CollectsTheIdsOfTheDumpedContext) {
    IOpenAIChat::Session context;
    context << IOpenAIChat::Message {
      .role = IOpenAIChat::Message::Role::USER,
      .content = R"(<message message_id="1" chat_id="100" sender_id="200">привет</message>)",
    };
    context << IOpenAIChat::Message {
      .role = IOpenAIChat::Message::Role::ASSISTANT,
      .content = R"(<message message_id="2" chat_id="-300" sender_id="111">ответ</message>)",
    };
    context << IOpenAIChat::Message {
      .role = IOpenAIChat::Message::Role::USER,
      .content = "You switched to the chat \"Группа\" in Telegram. chat_id = -300. Your own user_id = 111.",
    };

    const auto ids = llmui::collectContextIds(context);
    EXPECT_TRUE(ids.contains(100));
    EXPECT_TRUE(ids.contains(200));
    EXPECT_TRUE(ids.contains(111));
    EXPECT_TRUE(ids.contains(-300));
    // ids written without quotes (the open-chat line) are not counted: only the attribute forms are scanned
    EXPECT_EQ(ids.size(), 4);
}
