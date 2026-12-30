//
// Created by alex2772 on 7/26/26.
//

#include "ChatDatabase.h"

#include "AUI/IO/AFileInputStream.h"

static constexpr auto LOG_TAG = "ChatDatabase";

AOptional<int> ChatDatabase::getPriorityOverrideFor(int64_t chatId) {
    if (chatId == config().papikChatId) {
        return 1000;
    }
    if (auto path = getChatPath(chatId) / "priority_override"; path.isRegularFileExists()) {
        try {
            auto asStr = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(path)));
            asStr.removeAll(" ");
            asStr.removeAll("\n");
            return asStr.toIntOrException();
        } catch(const AException& e) {
            ALogger::err(LOG_TAG) << e;
        }
    }
    return std::nullopt;
}

APath ChatDatabase::getChatPath(int64_t chatId) {
    auto path = APath("data") / "chats" / "{}"_format(chatId);
    if (!path.isDirectoryExists()) {
        path.makeDirs();
        mAsync << [this, path, chatId]() -> AFuture<> {
            AFileOutputStream(path / "name") << (co_await mTelegramClient->getChat(chatId))->title_;
        }();
    }
    return path;
}

