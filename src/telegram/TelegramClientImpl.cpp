//
// Created by alex2772 on 3/2/26.
//

#include "TelegramClientImpl.h"

#include "config.h"
#include "AUI/Common/ATimer.h"
#include "AUI/Util/kAUI.h"
#include <iostream>
#include <mutex>
#include <thread>
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <termios.h>
#include <unistd.h>
#endif

using namespace std::chrono_literals;

namespace {
static constexpr auto LOG_TAG = "TelegramClient";

std::optional<AString> readAuthenticationInput(bool secret) {
    bool restoreEcho = false;
#if defined(_WIN32)
    DWORD oldMode = 0;
    const auto handle = GetStdHandle(STD_INPUT_HANDLE);
    if (secret && handle != INVALID_HANDLE_VALUE && GetConsoleMode(handle, &oldMode)) {
        if (SetConsoleMode(handle, oldMode & ~ENABLE_ECHO_INPUT))
            restoreEcho = true;
    }
#else
    termios oldMode {};
    if (secret && ::isatty(STDIN_FILENO) == 1 && tcgetattr(STDIN_FILENO, &oldMode) == 0) {
        auto noEcho = oldMode;
        noEcho.c_lflag &= ~ECHO;
        if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &noEcho) == 0)
            restoreEcho = true;
    }
#endif
    std::string input;
    const bool readOk = static_cast<bool>(std::getline(std::cin, input));
#if defined(_WIN32)
    if (restoreEcho) SetConsoleMode(handle, oldMode);
#else
    if (restoreEcho) tcsetattr(STDIN_FILENO, TCSAFLUSH, &oldMode);
#endif
    if (restoreEcho && secret) std::cerr << '\n';
    if (!readOk) return std::nullopt;
    if (!input.empty() && input.back() == '\r') input.pop_back();
    return AString(std::move(input));
}
}   // namespace

TelegramClientImpl::TelegramClientImpl() : mTgUpdateTimer(_new<ATimer>(1s)) {
    ALOG_TRACE(LOG_TAG) << "TelegramClientImpl::TelegramClientImpl";
    setSlotsCallsOnlyOnMyThread(true);

    td::ClientManager::execute(td::td_api::make_object<td::td_api::setLogVerbosityLevel>(1));
    initClientManager();

    AObject::connect(mTgUpdateTimer->fired, me::update);
    mTgUpdateTimer->start();
    mAuthenticationTimeout = _new<ATimer>(config().telegramAuthTimeoutSecs);
    AObject::connect(mAuthenticationTimeout->fired, this, [this] {
        if (mAuthenticationPending)
            failAuthentication("Telegram authentication timed out");
    });
    mAuthenticationTimeout->start();
}

TelegramClientImpl::~TelegramClientImpl() {
    mTgUpdateTimer->stop();
    mAuthenticationTimeout->stop();
}

AFuture<> TelegramClientImpl::close() {
    requestClose("Telegram client closed");
    co_await mClosed;
}

void TelegramClientImpl::failAuthentication(const char* message) {
    if (mAuthenticationFailed) return;
    mAuthenticationPending = false;
    mAuthenticationFailed = true;
    mAuthenticationTimeout->stop();
    ++mAuthorizationGeneration;
    const auto error = std::make_exception_ptr(AException(message));
    if (!mWaitForAuthorization.hasResult()) mWaitForAuthorization.supplyException(error);
    if (!mWaitForConnection.hasResult()) mWaitForConnection.supplyException(error);
    requestClose(message);
}

void TelegramClientImpl::requestClose(const char* waiterMessage) {
    if (!mClosing) {
        mClosing = true;
        mAuthenticationTimeout->stop();
        ++mAuthorizationGeneration;
        const auto error = std::make_exception_ptr(AException(waiterMessage));
        if (!mWaitForAuthorization.hasResult()) mWaitForAuthorization.supplyException(error);
        if (!mWaitForConnection.hasResult()) mWaitForConnection.supplyException(error);
    }
    if (!mCloseRequestSent && mClientManager) {
        mCloseRequestSent = true;
        mTgUpdateTimer->stop();
        for (auto& [queryId, handler] : mHandlers) {
            handler(td::td_api::make_object<td::td_api::error>(499, "Telegram client closed"));
        }
        mHandlers.clear();
        mClientManager->send(mClientId, ++mCurrentQueryId, td::td_api::make_object<td::td_api::close>());
    }
}

AFuture<ITelegramClient::Object> TelegramClientImpl::sendQuery(td::td_api::object_ptr<td::td_api::Function> f) {
    // Request bodies may contain API hashes, proxy passwords, account identifiers and message text.
    ALOG_TRACE(LOG_TAG) << "sendQuery type=" << f->get_id();
    if (mQueryCountLastUpdate++ >= 20) {
        // Telegram is strict about using 3rdparty telegram clients. For this reason, we have to ensure that we wouldn't
        // trigger their security leading to ban of the account.
        ALogger::info(LOG_TAG) << "Too many calls to tdlib! Throttling...\n" << AStacktrace::capture(1, 8);
        co_await AThread::asyncSleep(1s);
    }

    auto query_id = ++mCurrentQueryId;
    AFuture<ITelegramClient::Object> result;
    mHandlers.emplace(query_id, [result](Object object) { result.supplyValue(std::move(object)); });
    mClientManager->send(mClientId, query_id, std::move(f));
    co_return co_await result;
}

void TelegramClientImpl::requestAuthentication(
    AString prompt, AString variable,
    std::function<td::td_api::object_ptr<td::td_api::Function>(AString)> makeRequest) {
    if (mClosing || !mAuthenticationPending)
        return;
    auto decision = mAuthenticationInput.next(variable, config().telegramInteractiveAuth, util::Environment::load());
    if (decision.action == AuthenticationInput::Action::Environment) {
        submitAuthentication(std::move(prompt), std::move(variable), std::move(makeRequest), std::move(decision.value));
        return;
    }
    if (decision.action == AuthenticationInput::Action::Unavailable) {
        failAuthentication("Telegram authentication needs credentials; provide the matching KUNI_TELEGRAM_* variable or enable interactive_auth");
        return;
    }
    // Only stdin blocks in the reader thread; all TDLib/client state stays on the owning event loop.
    std::thread(
        [weak = weak_from_this(),
         owner = getThread(),
         generation = mAuthorizationGeneration,
         prompt = std::move(prompt),
         variable = std::move(variable),
         makeRequest = std::move(makeRequest)] {
            static std::mutex inputMutex;
            std::lock_guard lock(inputMutex);
            if (weak.expired())
                return;
            ALogger::info(LOG_TAG) << "[Authentication] required. Please supply " << prompt << " to stdin";
            const bool secret = variable == "KUNI_TELEGRAM_PASSWORD" || variable == "KUNI_TELEGRAM_CODE" ||
                                variable == "KUNI_TELEGRAM_EMAIL_CODE";
            auto input = readAuthenticationInput(secret);
            if (!input) {
                owner->enqueue([weak, generation] {
                    if (auto object = weak.lock()) {
                        auto self = std::static_pointer_cast<TelegramClientImpl>(object);
                        if (self->mAuthorizationGeneration == generation)
                            self->failAuthentication("Telegram authentication input closed");
                    }
                });
                return;
            }
            owner->enqueue([weak, generation, prompt, variable, makeRequest, input = std::move(*input)]() mutable {
                auto object = weak.lock();
                if (!object)
                    return;
                auto self = std::static_pointer_cast<TelegramClientImpl>(object);
                if (self->mAuthorizationGeneration != generation)
                    return;
                if (!self->mClosing && self->mAuthenticationPending)
                    self->submitAuthentication(prompt, variable, makeRequest, std::move(input));
            });
        })
        .detach();
}

void TelegramClientImpl::submitAuthentication(
    AString prompt, AString variable,
    std::function<td::td_api::object_ptr<td::td_api::Function>(AString)> makeRequest, AString input) {
    if (mClosing || !mAuthenticationPending) return;
    mAuthRequests << [this, generation = mAuthorizationGeneration, prompt = std::move(prompt),
                     variable = std::move(variable), makeRequest = std::move(makeRequest)](AString value) -> AFuture<> {
        if (mClosing || !mAuthenticationPending || generation != mAuthorizationGeneration) co_return;
        auto response = co_await sendQuery(makeRequest(std::move(value)));
        if (response->get_id() == td::td_api::error::ID && generation == mAuthorizationGeneration && !mClosing && mAuthenticationPending) {
            ALogger::err(LOG_TAG) << "[Authentication] request rejected (details redacted)";
            requestAuthentication(prompt, variable, makeRequest);
        }
    }(std::move(input));
}

void TelegramClientImpl::initClientManager() {
    ALOG_TRACE(LOG_TAG) << "initClientManager";
    mClientManager = std::make_unique<td::ClientManager>();
    mClientId = mClientManager->create_client_id();
    sendQueryWithResult(td::td_api::make_object<td::td_api::getOption>("version"))
        .onSuccess([](const td::td_api::object_ptr<td::td_api::OptionValue>& object) {
            td::td_api::downcast_call(
                *const_cast<td::td_api::object_ptr<td::td_api::OptionValue>&>(object),
                aui::lambda_overloaded {
                  [](const td::td_api::optionValueString& u) { ALogger::info(LOG_TAG) << "Tdlib version: " << u.value_; },
                  [](auto&) {} });
        });
}

void TelegramClientImpl::update() {
    ALOG_TRACE(LOG_TAG) << "update";

    switch (connectionState) {
        case ConnectionState::INITIALIZING:
            ALogger::info(LOG_TAG) << "Connection state: initializing...";
            break;
        case ConnectionState::CONNECTED:
            break;
        case ConnectionState::CONNECTING:
            ALogger::info(LOG_TAG) << "Connection state: connecting... (check VPN/proxy settings)";
            break;
        case ConnectionState::CONNECTING_TO_PROXY:
            ALogger::info(LOG_TAG) << "Connection state: connecting to proxy...";
            break;
        case ConnectionState::UPDATING:
            ALogger::info(LOG_TAG) << "Connection state: updating...";
            break;
        case ConnectionState::WAITING_FOR_NETWORK:
            ALogger::info(LOG_TAG) << "Connection state: waiting for network...";
            break;
    }

    mQueryCountLastUpdate = 0;
    for (;;) {
        auto response = mClientManager->receive(0);
        if (!response.object) {
            return;
        }
        processResponse(std::move(response));
    }
}

void TelegramClientImpl::processResponse(td::ClientManager::Response response) {
    ALOG_TRACE(LOG_TAG) << "processResponse";
    if (!response.object) {
        return;
    }

    if (auto c = mHandlers.contains(response.request_id)) {
        auto handler = std::move(c->second);
        mHandlers.erase(*c);
        handler(std::move(response.object));
        return;
    }

    commonHandler(std::move(response.object));
}

void TelegramClientImpl::commonHandler(td::tl::unique_ptr<td::td_api::Object> object) {
    ALOG_TRACE(LOG_TAG) << "commonHandler";
    // move the ownership from unique_ptr to shared_ptr
    auto objectShared = aui::ptr::manage_shared(object.release());
    emit onEvent(objectShared);
    td::td_api::downcast_call(
        *objectShared,
        aui::lambda_overloaded {
          [this](td::td_api::updateAuthorizationState& update_authorization_state) {
              ++mAuthorizationGeneration;
              td::td_api::downcast_call(
                  *update_authorization_state.authorization_state_,
                  aui::lambda_overloaded {
                    [this](td::td_api::authorizationStateWaitTdlibParameters& u) {
                        auto parameters = td::td_api::make_object<td::td_api::setTdlibParameters>();
                        parameters->database_directory_ = config().telegramDatabaseDirectory;
                        parameters->files_directory_ = config().telegramFilesDirectory;
                        parameters->use_test_dc_ = config().telegramUseTestDc;
                        parameters->use_message_database_ = true;
                        parameters->use_secret_chats_ = true;

                        parameters->api_id_ = config().telegramApiId;
                        parameters->api_hash_ = config().telegramApiHash;
                        parameters->system_language_code_ = config().telegramLanguageCode;
                        parameters->device_model_ = config().telegramDeviceModel;
                        parameters->application_version_ = AUI_PP_STRINGIZE(AUI_CMAKE_PROJECT_VERSION);
                        mAuthRequests << [this](auto parameters) -> AFuture<> {
                            auto response = co_await sendQuery(std::move(parameters));
                            if (response->get_id() == td::td_api::error::ID)
                                failAuthentication("TDLib initialization failed (credentials and directory details redacted)");
                        }(std::move(parameters));
                        if (!config().telegramProxyServer.empty()) {
                            td::td_api::object_ptr<td::td_api::ProxyType> type;
                            if (config().telegramProxyType == "http")
                                type = td::td_api::make_object<td::td_api::proxyTypeHttp>(
                                    config().telegramProxyUser, config().telegramProxyPassword, false);
                            else
                                type = td::td_api::make_object<td::td_api::proxyTypeSocks5>(
                                    config().telegramProxyUser, config().telegramProxyPassword);
                            auto proxy = td::td_api::make_object<td::td_api::proxy>(
                                config().telegramProxyServer, config().telegramProxyPort, std::move(type));
                            mAuthRequests << sendQueryWithResult(td::td_api::make_object<td::td_api::addProxy>(
                                std::move(proxy), true));
                        }
                    },
                    [this](td::td_api::authorizationStateReady& u) {
                        if (mClosing || mAuthenticationFailed || !mAuthenticationPending) return;
                      ALogger::info(LOG_TAG) << "[Authentication] logged in.";
                        mAuthenticationPending = false;
                        mAuthenticationTimeout->stop();
                        if (!mWaitForAuthorization.hasResult()) mWaitForAuthorization.supplyValue();
                        emit loggedIn;
                    },
                    [this](td::td_api::authorizationStateWaitPhoneNumber& s) {
                         requestAuthentication("phone number", "KUNI_TELEGRAM_PHONE", [](AString input) {
                            auto params = td::td_api::make_object<td::td_api::setAuthenticationPhoneNumber>();
                            params->phone_number_ = std::move(input);
                            return params;
                        });
                    },
                    [this](td::td_api::authorizationStateWaitPassword& s) {
                         requestAuthentication("cloud password", "KUNI_TELEGRAM_PASSWORD", [](AString input) {
                            auto params = td::td_api::make_object<td::td_api::checkAuthenticationPassword>();
                            params->password_ = std::move(input);
                            return params;
                        });
                    },
                    [this](td::td_api::authorizationStateWaitCode& s) {
                         requestAuthentication("verification code", "KUNI_TELEGRAM_CODE", [](AString input) {
                            auto params = td::td_api::make_object<td::td_api::checkAuthenticationCode>();
                            params->code_ = std::move(input);
                            return params;
                        });
                    },
                    [this](td::td_api::authorizationStateWaitEmailAddress&) {
                         requestAuthentication("email address", "KUNI_TELEGRAM_EMAIL", [](AString input) {
                            return td::td_api::make_object<td::td_api::setAuthenticationEmailAddress>(std::move(input));
                        });
                    },
                    [this](td::td_api::authorizationStateWaitEmailCode&) {
                         requestAuthentication("email verification code", "KUNI_TELEGRAM_EMAIL_CODE", [](AString input) {
                            return td::td_api::make_object<td::td_api::checkAuthenticationEmailCode>(
                                td::td_api::make_object<td::td_api::emailAddressAuthenticationCode>(std::move(input)));
                        });
                    },
                    [this](td::td_api::authorizationStateClosed& u) {
                        if (mClosing) {
                            mTgUpdateTimer->stop();
                            if (!mClosed.hasResult()) mClosed.supplyValue();
                        } else if (!mAuthenticationFailed) {
                            getThread()->enqueue([this, self = shared_from_this()] { initClientManager(); });
                        }
                    },
                     [this](auto&) { ALogger::info(LOG_TAG) << "[Authentication] additional authorization step required (details redacted)"; },
                  });
          },

          [this](td::td_api::updateConnectionState& u) {
              td::td_api::downcast_call(
                  *u.state_,
                  aui::lambda_overloaded {
                    [&](td::td_api::connectionStateReady&) {
                        connectionState = ConnectionState::CONNECTED;
                        ALogger::info(LOG_TAG) << "Connection state: connected";
                        if (!mClosing && !mAuthenticationFailed && !mWaitForConnection.hasResult()) mWaitForConnection.supplyValue();
                    },
                    [&](td::td_api::connectionStateConnecting&) { connectionState = ConnectionState::CONNECTING; },
                    [&](td::td_api::connectionStateConnectingToProxy&) {
                        connectionState = ConnectionState::CONNECTING_TO_PROXY;
                    },
                    [&](td::td_api::connectionStateWaitingForNetwork&) {
                        connectionState = ConnectionState::WAITING_FOR_NETWORK;
                    },

                    [&](td::td_api::connectionStateUpdating&) { connectionState = ConnectionState::UPDATING; },
                  });
          },
          [this](td::td_api::updateOption& u) {
              if (u.name_ == "my_id") {
                  td::td_api::downcast_call(
                      *u.value_,
                      aui::lambda_overloaded {
                        [&](td::td_api::optionValueInteger& i) { mMyId = i.value_; },
                        [&](auto&) {},
                      });
              }
          },
          // ── User cache updates ──────────────────────────────────────────
          [this](td::td_api::updateUser& u) {
              if (auto dst = mUserCache.contains(u.user_->id_)) {
                  dst->second->tg = std::move(*u.user_);
              }
          },
          [this](td::td_api::updateUserStatus& u) {
              if (auto dst = mUserCache.contains(u.user_id_)) {
                  dst->second->tg.status_ = std::move(u.status_);
              }
          },
          // ── Chat cache updates ───────────────────────────────────────────
          [this](td::td_api::updateChatTitle& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.title_ = std::move(u.title_);
              }
          },
          [this](td::td_api::updateChatPhoto& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.photo_ = std::move(u.photo_);
              }
          },
          [this](td::td_api::updateChatPermissions& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.permissions_ = std::move(u.permissions_);
              }
          },
          [this](td::td_api::updateChatLastMessage& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.last_message_ = std::move(u.last_message_);
              }
          },
          [this](td::td_api::updateChatReadInbox& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.last_read_inbox_message_id_ = u.last_read_inbox_message_id_;
                  dst->second->tg.unread_count_ = u.unread_count_;
              }
          },
          [this](td::td_api::updateChatReadOutbox& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.last_read_outbox_message_id_ = u.last_read_outbox_message_id_;
              }
          },
          [this](td::td_api::updateChatUnreadMentionCount& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.unread_mention_count_ = u.unread_mention_count_;
              }
          },
          [this](td::td_api::updateChatUnreadReactionCount& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.unread_reaction_count_ = u.unread_reaction_count_;
              }
          },
          [this](td::td_api::updateChatNotificationSettings& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.notification_settings_ = std::move(u.notification_settings_);
              }
          },
          [this](td::td_api::updateChatIsMarkedAsUnread& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.is_marked_as_unread_ = u.is_marked_as_unread_;
              }
          },
          [this](td::td_api::updateChatBlockList& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.block_list_ = std::move(u.block_list_);
              }
          },
          [this](td::td_api::updateChatHasScheduledMessages& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.has_scheduled_messages_ = u.has_scheduled_messages_;
              }
          },
          [this](td::td_api::updateChatDraftMessage& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.draft_message_ = std::move(u.draft_message_);
              }
          },
          [this](td::td_api::updateChatMessageAutoDeleteTime& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.message_auto_delete_time_ = u.message_auto_delete_time_;
              }
          },
          [this](td::td_api::updateChatEmojiStatus& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.emoji_status_ = std::move(u.emoji_status_);
              }
          },
          [this](td::td_api::updateChatBackground& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.background_ = std::move(u.background_);
              }
          },
          [this](td::td_api::updateChatTheme& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.theme_ = std::move(u.theme_);
              }
          },
          [this](td::td_api::updateChatReplyMarkup& u) {
              if (auto dst = mChatCache.contains(u.chat_id_)) {
                  dst->second->tg.reply_markup_message_id_ = u.reply_markup_message_->id_;
              }
          },
          [this](td::td_api::updateMessageContent& u) {
              if (auto chat = mMessageCache.contains(u.chat_id_))
                  chat->second.erase(u.message_id_);
          },
          [this](td::td_api::updateMessageEdited& u) {
              if (auto chat = mMessageCache.contains(u.chat_id_))
                  chat->second.erase(u.message_id_);
          },
          [this](td::td_api::updateMessageSendSucceeded& u) {
              const auto oldId = u.old_message_id_;
              const auto newId = u.message_->id_;
              auto& cacheForThisChat = mMessageCache[u.message_->chat_id_];
              auto dst = cacheForThisChat[newId] = cacheForThisChat[oldId];
              if (dst == nullptr) {
                  dst = cacheForThisChat[newId] = cacheForThisChat[oldId] = _new<Cached<td::td_api::message>>();
              }
              dst->tg = std::move(*u.message_);
              if (!dst->populated.hasResult()) {
                  dst->populated.supplyValue();
              }
          },
          [this](td::td_api::updateChatPosition& u) {
              auto chat = getChat(u.chat_id_);
              if (!chat.hasValue()) {
                  return;
              }
              for (auto& i : (*chat)->positions_) {
                  if (i->list_->get_id() == u.position_->list_->get_id()) {
                      i = std::move(u.position_);
                      return;
                  }
              }
              (*chat)->positions_.push_back(std::move(u.position_));
          },
          [this](td::td_api::updateMessageSendFailed& u) {
              const auto oldId = u.old_message_id_;
              const auto newId = u.message_->id_;
              auto& cacheForThisChat = mMessageCache[u.message_->chat_id_];
              auto dst = cacheForThisChat[newId] = cacheForThisChat[oldId];
              if (dst == nullptr) {
                  dst = cacheForThisChat[newId] = cacheForThisChat[oldId] = _new<Cached<td::td_api::message>>();
              }
              dst->tg = std::move(*u.message_);
              if (!dst->populated.hasResult()) {
                  dst->populated.supplyValue();
              }
          },
          [&](auto& i) {},
        });
}
