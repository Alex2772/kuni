#include "tools/stickers.h"
#include "util/await_synchronously.h"
#include <gmock/gmock.h>

namespace {
class StickerTelegramMock : public ITelegramClient {
public:
    MOCK_METHOD(AFuture<Object>, sendQuery, (td::td_api::object_ptr<td::td_api::Function>), (override));
    MOCK_METHOD(const AFuture<>&, waitForConnection, (), (const, noexcept, override));
    MOCK_METHOD(int64_t, myId, (), (const, override));
};

class StickerSaveTest : public testing::Test {
protected:
    _<StickerTelegramMock> telegram = _new<StickerTelegramMock>();
    OpenAITools tools {};

    void SetUp() override { tools::stickers::knownStickers().clear(); }
    void TearDown() override { tools::stickers::knownStickers().clear(); }

    AString save(int64_t id) {
        auto tool = tools::stickers::save(telegram);
        return util::await_synchronously(tool.handler({
          .tools = tools,
          .args = AJson::Object { { "sticker_id", id } },
          .temporaryContext = {},
          .allToolCalls = {},
        }));
    }
};
}   // namespace

TEST_F(StickerSaveTest, UnknownIdReturnsRecoverableError) {
    EXPECT_CALL(*telegram, sendQuery(testing::_)).Times(0);
    EXPECT_TRUE(save(123).contains("unknown sticker_id"));
}

TEST_F(StickerSaveTest, MissingRemoteFileReturnsRecoverableError) {
    tools::stickers::knownStickers()[123] = td::td_api::make_object<td::td_api::sticker>();
    EXPECT_CALL(*telegram, sendQuery(testing::_)).Times(0);
    EXPECT_TRUE(save(123).contains("no remote file id"));
}

TEST_F(StickerSaveTest, SavesKnownStickerUsingRemoteId) {
    auto sticker = td::td_api::make_object<td::td_api::sticker>();
    sticker->sticker_ = td::td_api::make_object<td::td_api::file>();
    sticker->sticker_->remote_ = td::td_api::make_object<td::td_api::remoteFile>();
    sticker->sticker_->remote_->id_ = "remote-sticker";
    tools::stickers::knownStickers()[123] = std::move(sticker);
    EXPECT_CALL(*telegram, sendQuery(testing::_)).WillOnce([](auto request) {
        EXPECT_EQ(request->get_id(), td::td_api::addFavoriteSticker::ID);
        auto& add = static_cast<td::td_api::addFavoriteSticker&>(*request);
        EXPECT_EQ(static_cast<td::td_api::inputFileRemote&>(*add.sticker_).id_, "remote-sticker");
        return AFuture<ITelegramClient::Object>(td::td_api::make_object<td::td_api::ok>());
    });
    EXPECT_TRUE(save(123).contains("saved successfully"));
}
