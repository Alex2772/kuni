#pragma once
#include "ITelegramClient.h"
#include "AuthenticationInput.h"

#include <td/telegram/Client.h>
#include <td/telegram/td_api.h>
#include <td/telegram/td_api.hpp>

#include "AUI/Common/AMap.h"
#include "AUI/Thread/AAsyncHolder.h"
#include "AUI/Thread/AFuture.h"


class ATimer;

/**
 * @brief Concrete implementation of ITelegramClient using TDLib.
 */
class TelegramClientImpl: public ITelegramClient, public AObject {
public:
    struct StubHandler {
        void operator()(auto&) const { ALOG_TRACE("TelegramClient") << "Stub: unhandled Telegram event (body omitted)"; }
    };
    TelegramClientImpl();
    ~TelegramClientImpl() override;

    AFuture<Object> sendQuery(td::td_api::object_ptr<td::td_api::Function> f) override;

    [[nodiscard]]
    const AFuture<>& waitForConnection() const noexcept override {
        return mWaitForConnection;
    }

    [[nodiscard]] int64_t myId() const override { return mMyId; }
    [[nodiscard]] const AFuture<>& waitForAuthorization() const noexcept { return mWaitForAuthorization; }
    [[nodiscard]] bool authenticationPending() const noexcept { return mAuthenticationPending; }

    /** Close TDLib and resolve only after authorizationStateClosed has flushed its database. */
    AFuture<> close();

private:
    AFuture<> mWaitForConnection;
    AFuture<> mWaitForAuthorization;
    AFuture<> mClosed;
    _<ATimer> mTgUpdateTimer;
    _<ATimer> mAuthenticationTimeout;
    AAsyncHolder mAuthRequests;
    AuthenticationInput mAuthenticationInput;
    bool mAuthenticationPending = true;
    bool mAuthenticationFailed = false;
    bool mClosing = false;
    bool mCloseRequestSent = false;
    std::unique_ptr<td::ClientManager> mClientManager;
    td::ClientManager::ClientId mClientId{};
    AMap<std::uint64_t, std::function<void(Object)>> mHandlers;
    size_t mQueryCountLastUpdate{};
    size_t mCurrentQueryId{};
    int64_t mMyId{};
    size_t mAuthorizationGeneration {};

    void update();
    void initClientManager();
    void
    requestAuthentication(AString prompt, AString variable,
                          std::function<td::td_api::object_ptr<td::td_api::Function>(AString)> makeRequest);
    void submitAuthentication(AString prompt, AString variable,
                              std::function<td::td_api::object_ptr<td::td_api::Function>(AString)> makeRequest,
                              AString input);
    void failAuthentication(const char* message);
    void requestClose(const char* waiterMessage);

    void commonHandler(td::tl::unique_ptr<td::td_api::Object> object);
    void processResponse(td::ClientManager::Response response);
};
