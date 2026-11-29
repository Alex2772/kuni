//
// Created by alex2772 on 6/28/26.
//

#include "telegram_video_messages.h"

#include "config.h"
#include "malicious_payloads.h"
#include "telegram.h"
#include "video.h"
#include "util/timeouts.h"
#include "AUI/Thread/AFuture.h"
#include "AUI/Util/kAUI.h"
#include "util/Signal.h"

static constexpr auto LOG_TAG = "llmui::video_note";

static AFuture<AOptional<AString>> tryTelegramPremiumTranscription(
    ITelegramClient& telegram, td::td_api::messageVideoNote& videoNote, int64_t chatId, int64_t messageId) {
    // Check if transcription is already available in the cached object
    auto& srr = videoNote.video_note_->speech_recognition_result_;
    if (srr && srr->get_id() == td::td_api::speechRecognitionResultText::ID) {
        auto& text = static_cast<td::td_api::speechRecognitionResultText&>(*srr);
        if (!text.text_.empty()) {
            llmui::checkForMaliciousPayloads(text.text_);
            co_return text.text_;
        }
    }

    // Check if the account has Telegram Premium before attempting transcription
    {
        ALOG_TRACE(LOG_TAG) << "tryTelegramPremiumTranscription: getUser(myId) (awaiting)";
        auto our = co_await telegram.getUser(telegram.myId());
        ALOG_TRACE(LOG_TAG) << "tryTelegramPremiumTranscription: is_premium=" << our->is_premium_;
        if (!our->is_premium_) {
            co_return std::nullopt;
        }
    }

    // Wait for updateMessageContent with the transcription result.
    const auto transcription = ManualFuture<AString>::create();
    auto eventSubscription = AObject::connect(telegram.onEvent, AObject::GENERIC_OBSERVER, [=](AArc<const td::td_api::Object> event) {
        auto update = ITelegramClient::tryCastTo<const td::td_api::updateMessageContent>(*event);
        if (!update) {
            return;
        }
        if (update->chat_id_ != chatId || update->message_id_ != messageId) {
            return;
        }
        ALOG_TRACE(LOG_TAG) << "updateMessageContent received for message_id=" << messageId;
        if (!update->new_content_ || update->new_content_->get_id() != td::td_api::messageVideoNote::ID) {
            return;
        }
        auto updateVideo = ITelegramClient::tryCastTo<const td::td_api::messageVideoNote>(*update->new_content_);
        if (!updateVideo->video_note_ || !updateVideo->video_note_->speech_recognition_result_) {
            return;
        }
        if (auto srr = ITelegramClient::tryCastTo<const td::td_api::speechRecognitionResultText>(
                *updateVideo->video_note_->speech_recognition_result_)) {
            transcription.resolve(srr->text_);
        } else if (
            auto error = ITelegramClient::tryCastTo<const td::td_api::speechRecognitionResultError>(
                *updateVideo->video_note_->speech_recognition_result_)) {
            transcription.resolve(error->error_->message_);
        }
        else {
            ALOG_TRACE(LOG_TAG) << "speech recognition result is pending, keep waiting";
        }
        // speechRecognitionResultPending — keep waiting
    });
    AUI_DEFER { eventSubscription->disconnect(); };

    // Request transcription via Telegram Premium
    try {
        ALOG_TRACE(LOG_TAG) << "tryTelegramPremiumTranscription: recognizeSpeech (awaiting)";
        co_await telegram.sendQueryWithResult(ITelegramClient::toPtr(td::td_api::recognizeSpeech(chatId, messageId)));
        ALOG_TRACE(LOG_TAG) << "tryTelegramPremiumTranscription: recognizeSpeech done";
    } catch (const AException&) {
        // No premium or other error
        co_return std::nullopt;
    }

    ALOG_TRACE(LOG_TAG) << "tryTelegramPremiumTranscription: transcriptionFuture (awaiting)";
    AString text;
    try {
        text = co_await transcription.future.withTimeout(timeouts::TELEGRAM_SPEECH_RECOGNITION);
    } catch (const AException& e) {
        ALogger::warn(LOG_TAG) << "tryTelegramPremiumTranscription: no transcription result, falling back: " << e;
        co_return std::nullopt;
    }
    ALOG_TRACE(LOG_TAG) << "tryTelegramPremiumTranscription: transcriptionFuture done";
    llmui::checkForMaliciousPayloads(text);
    co_return text;
}

AFuture<AString>
llmui::videoNoteTranscription(ITelegramClient& telegram, IOpenAIChat& openAI, td::td_api::messageVideoNote& voiceNote, int64_t chatId, int64_t messageId) {
    try {
        if (config().capabilityHearing && config().capabilityVision) {
            ALOG_TRACE(LOG_TAG) << "videoNoteTranscription: fetchMedia (awaiting)";
            auto path = co_await fetchMedia(telegram, voiceNote.video_note_->video_);
            ALOG_TRACE(LOG_TAG) << "videoNoteTranscription: llmui::video (awaiting) " << path;
            co_return co_await video({}, openAI, std::move(path), "video_note");
        }
    } catch (const AException& e) {
        ALogger::warn(LOG_TAG) << "videoNoteTranscription: video failed, falling back: " << e;
    }
    ALOG_TRACE(LOG_TAG) << "videoNoteTranscription: tryTelegramPremiumTranscription (awaiting)";
    auto text = co_await tryTelegramPremiumTranscription(telegram, voiceNote, chatId, messageId);
    if (text.hasValue()) {
        co_return "<video_note transcription>\n" + *text + "\n</video_note>\n";
    }
    co_return "";
}
