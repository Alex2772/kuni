//
// Created by alex2772 on 5/9/26.
//

#include "send_telegram_message.h"

#include "speech/VoiceGenerator.h"
#include "prompts.h"
#include "AUI/IO/AFileInputStream.h"
#include "AUI/Util/kAUI.h"
#include "llmui/telegram.h"
#include "util/cosine_similarity.h"
#include "util/post_message.h"
#include "util/is_accessible_from_lockdown.h"

#include <random>
#include <range/v3/algorithm/contains.hpp>
#include <range/v3/algorithm/count_if.hpp>

#include "util/json_utils.h"
#include "util/typos.h"

static constexpr auto LOG_TAG = "tools::sendTelegramMessage";

using namespace std::chrono_literals;
extern std::default_random_engine gRandomEngine;

tools::VoiceSynthesis tools::configuredVoiceSynthesis() {
    if (!config().capabilityRecordVoice) {
        return {};
    }
    return [](AString speech) -> AFuture<APath> {
        VoiceGenerator generator;
        co_return (co_await generator.generate(std::move(speech), "ru", 1.2)).path;
    };
}

OpenAITools::Tool tools::sendTelegramMessage(
    _<ITelegramClient> telegram,
    _<IOpenAIChat> openAI,
    _<td::td_api::chat> chat,
    _<td::td_api::array<td::td_api::object_ptr<td::td_api::message>>> messages,
    VoiceSynthesis synthesize) {
    struct State {
        int messagesInARow = 0;
        int64_t lastReplyToMessageId = 0;
    };

    const bool canGenerateVoice = static_cast<bool>(synthesize);
    OpenAITools::Tool tool{
        .name = "send_telegram_message",
        .description = "Sends a message to the \"{}\" chat. Requirements:\n"
           "- before asking them a question, double-check yourself with #ask_query\n"
           "- you should send multiple small short messgaes. "
           "Example: (1) \"hi~\", (2) \"how are you?~\". 1-5 words."_format(chat->title_),
        .parameters =
            {
                .properties =
                    {
                        {"text", {
                            .type = "string",
                            .description = "Text of the message. May not be specified if photo_filename or speech is set. "
                            "Pass null if not sending any text (e.g., when sending only a photo/audio).",
                            .nullable = true},
                        },
                        {"photo_filename", {
                            .type = "string",
                            .description = "Attaches a photo with the given filename. Filename can be "
                            "obtained by #take_photo tool; althrough you can attach any file as soon as "
                            "their filename is correct. Pass null if not attaching a photo.",
                            .nullable = true},
                        },
                        {"audio_filename", {
                            .type = "string",
                            .description = "Attaches an audio file with the given filename from Kuni's voice "
                            "gallery. Pass null if not attaching audio.",
                            .nullable = true},
                        },
                        {"reply_to_message_id", {
                            .type = "integer",
                            .description = "If specified, the message will be rendered as a reply to the "
                            "message with given message id. You must use it if there are multiple messages "
                            "or to clearly address specific message. Pass null if not replying to anything.",
                            .nullable = true},
                        },
                    },
                .required = {"text", "photo_filename", "audio_filename", "reply_to_message_id"},
            },
        .handler = [telegram = std::move(telegram),
                    openAI = std::move(openAI),
                    chat = std::move(chat),
                    synthesize = std::move(synthesize),
                    state = _new<State>(0),
                    messages = std::move(messages)
                    ](OpenAITools::Ctx ctx) -> AFuture<AString> {
            if (state->messagesInARow > 10) {
                // stupid AI can't recognize it spams messages despite the warning
                throw AException("Too many messages in a row. Don't spam!");
            }

            const AString speech = ctx.args["speech"].asStringOpt().valueOr("").trim(" \r\n\t");
            const bool isRecordingVoiceNote = !speech.empty() && static_cast<bool>(synthesize);
            auto isTyping = _new<std::atomic_bool>(true);
            auto typingCoro = [](_weak<ITelegramClient> telegram, int64_t chatId, _<std::atomic_bool> isTyping, bool isRecordingVoiceNote)
                -> AFuture<> {
                while (isTyping->load()) {
                    {
                        auto tg = telegram.lock();
                        if (tg == nullptr) {
                            // we don't want to prolong lifetime of telegram (mostly because of unit tests)
                            break;
                        }
                        td::td_api::object_ptr<td::td_api::ChatAction> chatAction;
                        if (isRecordingVoiceNote) {
                            chatAction = ITelegramClient::toPtr(td::td_api::chatActionRecordingVoiceNote());
                        } else {
                            chatAction = ITelegramClient::toPtr(td::td_api::chatActionTyping());
                        }
                        tg->sendQuery(ITelegramClient::toPtr(td::td_api::sendChatAction(chatId, {}, {}, std::move(chatAction))));
                    }
                    co_await AThread::asyncSleep(500ms);
                }
            }(telegram, chat->id_, isTyping, isRecordingVoiceNote);
            AUI_DEFER { isTyping->store(false); };

            if (ctx.args.contains("chat_id")) {
                if (ctx.args["chat_id"].asLongInt() != chat->id_) {
                    co_return "Error: you can't send messages to other chats. Open them first. You are currently in chat \"{}\""_format(chat->title_);
                }
            }
            auto message = ctx.args["text"].asStringOpt().valueOr("").replaceAll("\r", "");
            const auto photoFilename = ctx.args["photo_filename"].asStringOpt().valueOr("");
            const auto audioFilename = ctx.args["audio_filename"].asStringOpt().valueOr("");
            // intentionally not listed in arguments, just to disable in tests
            const auto allowTypos = ctx.args["allow_typos"].asBoolOpt().valueOr(true);
            const auto replyTo = [&]() -> int64_t {
                const auto value = util::jsonAsLongInt(ctx.args["reply_to_message_id"]).valueOr(0);
                if (state->lastReplyToMessageId == value) {
                    // we don't need to reply to the same message multiple times in a row.
                    return 0;
                }
                state->lastReplyToMessageId = value;
                return value;
            }();

            if (!speech.empty()) {
                if (!synthesize) {
                    co_return "Error: voice generation is disabled";
                }
                if (!message.empty() || !photoFilename.empty() || !audioFilename.empty()) {
                    co_return "Error: send speech on its own";
                }
            }
            if (speech.empty() && message.empty() && photoFilename.empty() && audioFilename.empty()) {
                co_return "Error: At least one of \"text\", \"photo_filename\", \"audio_filename\" or \"speech\" must be populated";
            }
            if (!photoFilename.empty() && !audioFilename.empty()) {
                co_return "Error: cannot attach both photo and audio in a single message";
            }
            if (!audioFilename.empty() && !message.empty()) {
                co_return "Error: cannot attach both voice message and text in a single message";
            }
            const bool messageContainsCode = message.contains("```");
            if (!messageContainsCode && ranges::count_if(ctx.allToolCalls, [](const IOpenAIChat::Message::ToolCall& tc) {
                return tc.function.name == "send_telegram_message";
            }) == 1) {
                if (glm::clamp((message.utf8().length() - 50.f) / 200.f, 0.f, 1.f) * 0.3f > std::uniform_real_distribution(0.f, 1.f)(gRandomEngine)) {
                    AString msg = "Error: you must split your response into small separate messages.\n"
                        "Example:\n"
                        "- ахахаххаа\n"
                        "- ты смешной\n"
                        "- научишь также?\n";
                    if (config().capabilityUseStickers) {
                        msg += "Alternatively, you can use a sticker (#sticker_send)\n";
                    }
                    co_return msg;
                }
            }

#ifndef AUI_TESTS_MODULE
            if (speech.empty() && photoFilename.empty() && audioFilename.empty()) {
                bool shouldRemind = std::uniform_real_distribution<>(0.0, 1.0)(gRandomEngine) < config().toolReminderProbability;
                if (shouldRemind) {
                    AString reminderMessage = "Constant texting is too dull for the user!\n";

                    if (config().capabilityUseStickers) {
                        reminderMessage += "- Consider using stickers! #sticker_send\n";
                    }

                    if (config().capabilityTakePhoto) {
                        reminderMessage += "- Consider sending photos from your gallery or generated by #take_photo tool to make the conversation more lively and engaging!\n";
                    }
                    if (config().capabilityRecordVoice) {
                        reminderMessage += "- Consider sending a voice note with the speech parameter to make the conversation more lively and engaging!\n";
                    }
                    throw AException(reminderMessage);
                }
            }
#endif

            // handle photo_filename
            AOptional<_<AImage>> photo;
            if (!photoFilename.empty()) {
                if (photoFilename.contains("/")) {
                    throw AException("Invalid photo filename: \"{}\". Filename must not contain \"/\". ");
                }
                if (photoFilename.contains("..")) {
                    throw AException("Invalid photo filename: \"{}\". Filename must not contain \"..\". ");
                }
                photo = AImage::fromBuffer(AByteBuffer::fromStream(AFileInputStream(APath("data") / "gallery" / photoFilename)));
            }

            AOptional<APath> audioPath;
            if (!audioFilename.empty()) {
                if (audioFilename.contains("/")) {
                    throw AException("Invalid audio filename: \"{}\". Filename must not contain \"/\". ");
                }
                if (audioFilename.contains("..")) {
                    throw AException("Invalid audio filename: \"{}\". Filename must not contain \"..\". ");
                }
                APath candidatePath = APath("data") / "voice_messages" / audioFilename;
                if (!candidatePath.isRegularFileExists()) {
                    throw AException("Audio file not found: {}"_format(candidatePath.absolute()));
                }
                audioPath = candidatePath;
            }

            // Alex2772 (Apr 23 2026):
            //
            // After the introduction of reply_to_message_id, Kuni started to confuse between chats. Opening
            // a chat, it tries to reply to a message from another chat by specifying reply_to_message_id.
            if (replyTo != 0) {
                if (!ranges::contains(messages, replyTo, [](const auto& m) { return m->id_; })) {
                    // I'm not exactly sure how we should handle this.
                    // first, if LLM is confused between chats, this means a high privacy violation
                    // risk.
                    // second, ideally, I should crash the application.
                    throw AException("You are trying to send a message to another chat!");
                }
            }

            if (config().antiRepeatTriggerMax < 1.f && config().antiRepeatTriggerAvg < 1.f && config().antiRepeatMaxHistory > 0) {
                // verify that kuni does not repeat itself.
                // after introducing this quality of dialogs with LLM was significantly increased:
                // - LLM does not copypaste its prior responses
                // - LLM inclined to switch topics or respond nothing "if it has nothing to say", which is more
                //   natural.
                //
                // dirty fix: skip similarity checks if a photo was attached: llm's comment on photo is not much
                // important
                if (!message.empty() && photoFilename.empty()) {
                    auto target = co_await openAI->embedding({ .config = config().embedding }, message);
                    static AMap<AString, std::valarray<double>> embeddings;
                    double maxSimilarity = 0.0;
                    double avgSimilarity = 0.0;

                    static double giveAHeadStart = 0.0;
                    size_t countOfKunisMessages = 0;
                    for (auto& i : *messages) {
                        if (i->sender_id_->get_id() != td::td_api::messageSenderUser::ID) {
                            continue;
                        }
                        if (static_cast<const td::td_api::messageSenderUser&>(*i->sender_id_).user_id_ != telegram->myId()) {
                            continue;
                        }
                        ++countOfKunisMessages;
                        auto text = llmui::extractMessageTypeAndText(*i);
                        auto& embedding = embeddings[text];
                        if (embedding.size() != target.size()) {
                            embedding = co_await openAI->embedding({ .config = config().embedding }, text);
                        }
                        const auto similiarity = util::cosine_similarity(target, embedding);
                        avgSimilarity += similiarity;
                        maxSimilarity = std::max(maxSimilarity, similiarity);
                        if (similiarity > config().antiRepeatTriggerMax + giveAHeadStart) {
                            giveAHeadStart += 0.07; // relax repeating after itself check
                            ALogger::warn(LOG_TAG) << "LLM is repeating itself: (maxSimilarity=" << maxSimilarity << ")" << message;
                            // If LLM generates a follow-up that repeats meaning of its previous responses,
                            // this usually means the conversation has reached to its logical end. In such case,
                            // a human will not do a follow-up whatsoever.
                            //
                            // Alex2772 (apr 19 2026):
                            // Changed "You are repeating yourself. Please rephrase" to
                            // "You are repeating yourself, which usually means you have "
                            // "nothing to put in. Suggestion: close the chat
                            //
                            // Recently Kuni has adopted this behaviour: if Kuni receives several messages
                            // about repeating itself, it makes a photo instead. No thanks photo generation
                            // is too expensive.
                            //
                            // I'm trying to make Kuni more lazy by suggesting closing a chat on a low-quality
                            // follow-up.

                            throw AException(prompts().antiRepeatPrompt);
                        }
                    }
                    avgSimilarity /= countOfKunisMessages;
                    if (avgSimilarity > config().antiRepeatTriggerAvg + giveAHeadStart) {
                        giveAHeadStart += 0.07; // relax repeating after itself check
                        // LLM figured out threshold of REPEAT_YOURSELF_TRIGGER_MAX and indeed it generates
                        // slightly more variative responses, but their general direction and structure feels
                        // the same, stalling the dialogue.
                        //
                        // Kuni: звезды не спешат, даже если путь неясен... я здесь, чтобы просто быть твоим
                        //       ориентиром, даже если это только на мгновение... 🌟
                        // Kuni: горы стоят твердо, даже если путь неясен... я здесь, чтобы просто быть твоим
                        //       ориентиром, даже если это только на мгновение... 🏔️
                        //
                        // maxSimilarity=0.73 (threshold 0.75)
                        // avgSimilarity=0.61
                        //
                        // to force LLM from hyperfixating on one thing, let's motivate it to stay silent or
                        // switch topic

                        ALogger::warn(LOG_TAG) << "LLM is repeating itself: (avgSimilarity=" << avgSimilarity << ")" << message;
                        throw AException(prompts().antiRepeatPrompt);
                    }

                    giveAHeadStart = 0.0; // reset indulgence

                    if (embeddings.size() >= config().antiRepeatMaxHistory) {
                        ALOG_DEBUG(LOG_TAG) << "Dropped \"anti repeat yourself\" history";
                        embeddings.clear();
                    }
                    ALOG_DEBUG(LOG_TAG) << "\"repeat yourself\" maxSimilarity=" << maxSimilarity << " avgSimilarity=" << avgSimilarity;
                    embeddings.emplace(message, std::move(target));
                }
            }


            auto simulateTypingDelay = [](size_t messageLength) -> AFuture<> {
                static std::chrono::high_resolution_clock::time_point prevMessageSendTime;
                const auto now = std::chrono::high_resolution_clock::now();
                AUI_DEFER { prevMessageSendTime = now; };
                if (now - prevMessageSendTime > 5s) {
                    // the prev message is old enough we can skip the wait.
                    co_return;
                }
                // random wait. You definitely don't want to receive 4 large messages in 1 sec right?
                static std::default_random_engine re(std::chrono::high_resolution_clock::now().time_since_epoch().count());
                const auto minWpm = config().typingSimulationMinWpm;
                const auto maxWpm = config().typingSimulationMaxWpm;
                static constexpr auto wpmToPerCharacterMillis = [](auto wordsPerMinute) {
                    const auto charactersPerMinute = wordsPerMinute * 5;
                    const auto charactersPerSecond = charactersPerMinute / 60;
                    const auto millisecondsPerCharacter = 1000 / charactersPerSecond;
                    return millisecondsPerCharacter;
                };
                const auto minDelay = wpmToPerCharacterMillis(minWpm);
                const auto maxDelay = wpmToPerCharacterMillis(maxWpm);
                std::uniform_int_distribution<int> dist(maxDelay, minDelay);
                const auto delay = (messageLength + 1) * dist(re) * 1ms;
                ALogger::info("send_telegram_message") << "Synthetic typing delay: " << delay.count() << "ms";
                co_await AThread::asyncSleep(delay);
                co_return;
            };

            auto trySimulateTypos = [&](AString str) {
                if (!allowTypos) {
                    return str;
                }
                if (std::uniform_real_distribution(0.0, 1.0)(gRandomEngine) < 0.02) {
                    str = util::swapAdjacentChars(std::move(str), gRandomEngine);
                }
                if (std::uniform_real_distribution(0.0, 1.0)(gRandomEngine) < 0.02) {
                    str = util::replaceWithKeyboardNeighbor(std::move(str), gRandomEngine);
                }
                return str;
            };
            message = trySimulateTypos(std::move(message));

            // LLM uses "—" (long dash) instead of "-". fix it.
            message = message.replacedAll("—", "-");

            if (!speech.empty()) {
                if (!co_await util::isAccessibleFromLockdown(*telegram, chat->id_)) {
                    co_return "Error: chat is restricted by lockdown";
                }
                audioPath = co_await synthesize(speech);
            }

            AString result;
            // actually send a message. we don't really need to wait until tdlib reports message sent
            // successfully (this is exactly when in telegram desktop the message status changes from clock
            // to one tick).
            // however, if something goes wrong, this is reported as an exception to LLM and it will know
            // that a technical issue appeared during sending the message (i.e., LLMs bot was banned)
            if (message.contains("\n") && !messageContainsCode) {
                // despite the prompt, stupid af LLM still often sends big unnatural messages.
                // we will split manually.

                for (auto line : message.split("\n")) {
                    if (line.replacedAll(" ", "").empty()) {
                        continue;
                    }
                    co_await simulateTypingDelay(line.length());
                    // std::exchange: we want all attachments go to the first message.
                    auto sent = co_await util::telegramPostMessage(*telegram,
                                                       chat->id_,
                                                       std::move(line),
                                                       std::exchange(photo, {}),
                                                       std::exchange(audioPath, {}),
                                                       replyTo);
                    result += "Message sent successfully to \"{}\"; message_id={}\n"_format(chat->title_, sent->id_);
                }
            } else {
                co_await simulateTypingDelay(message.length());
                auto sent = co_await util::telegramPostMessage(
                    *telegram, chat->id_, message, std::move(photo), std::move(audioPath), replyTo);
                result += "Message sent successfully to \"{}\"; message_id={}."_format(chat->title_, sent->id_);
            }


            ALOG_DEBUG(LOG_TAG) << "Sent message: " << message;

            ++state->messagesInARow;

            if (state->messagesInARow > 5) {
                result += "\n\nWarning: you have sent {} messages in a row! Give your participant space to breathe!"_format(state->messagesInARow);
            } else if (state->messagesInARow < 3 && speech.empty() && audioFilename.empty()) {
                // in addition to prompt, we'll encourage llm to add a follow-up messages to make dialogs more
                // natural:
                // - (1) hi~
                // - (2) how are you?
                // it is still up to LLM to decide whether or not to add follow-ups.
                result += "\n\nYou should add a follow-up #send_telegram_message.";
            }

            // llm really likes success messages.
            co_return result;
        },
    };
    if (canGenerateVoice) {
        tool.parameters.properties["speech"] = {
            .type = "string",
            .description =
                "Generate and send a short voice note. Supply just the spoken words, without other attachments or "
                "text.",
            .nullable = true,
        };
        tool.parameters.required << "speech";
    }
    return tool;
}
