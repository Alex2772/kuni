//
// Created by alex2772 on 7/14/26.
//

#include "Worker.h"

#include <range/v3/all.hpp>

#include "AppBase.h"
#include "NotificationManager.h"
#include "AppBase.h"
#include "IOpenAIChat.h"
#include "prompts.h"
#include "util/page_injection.h"

#include <algorithm>
#include <random>

static constexpr auto LOG_TAG = "Worker";

using namespace std::chrono_literals;

extern std::default_random_engine gRandomEngine;

namespace {
/**
 * @brief RAII scoped timer that reports elapsed wall-clock time to AppBase::reportPhaseTiming on
 * destruction.
 * @details
 * Used to break down a single Worker::handleNotification iteration into named phases (e.g.
 * "thinking", "diary_lookup") so Grafana can render a per-iteration breakdown of where time went.
 */
struct ScopedPhaseTimer: aui::noncopyable {
    ScopedPhaseTimer(AppBase& app, AString phase): mApp(app), mPhase(std::move(phase)), mStartedAt(std::chrono::steady_clock::now()) {}

    ~ScopedPhaseTimer() {
        const auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - mStartedAt);
        mApp.reportPhaseTiming(mPhase, duration);
    }

private:
    AppBase& mApp;
    AString mPhase;
    std::chrono::steady_clock::time_point mStartedAt;
};

struct ReasoningDraft {
    IOpenAIChat::Response answer;
    _<ReasoningRecall> recall;
};
}   // namespace


[[nodiscard]]
static AFuture<> processRandomlyGoSleep(ALogger& logger, bool& wakeUp) {
    if (std::uniform_real_distribution(0.0, 1.0)(gRandomEngine) < config().randomlyGoSleepChance) {
        // 1. randomly go afk is humane
        // 2. reduce resource usage:
        //    - less conversations would be made
        //    - in case of group chats and telegram channels, messages would be processed in batches
        const auto duration = std::chrono::minutes(std::uniform_int_distribution(15, 120)(gRandomEngine));
        logger.info(LOG_TAG)
            << "Going to sleep for " << std::chrono::duration_cast<std::chrono::minutes>(duration).count() << " minutes";
        wakeUp = false;
        for (int i = 0; i < std::chrono::duration_cast<std::chrono::seconds>(duration).count(); ++i) {
            // костыль ну да сойдёт
            if (wakeUp) {
                logger.info(LOG_TAG) << "Early wake up";
                break;
            }
            co_await AThread::asyncSleep(1s);
        }
    }
}

[[nodiscard]]
static AFuture<> processShortcutOpen(NotificationManager::Notification& notification, const IOpenAIChat::Session& temporaryContext) {
    if (notification.actions.handlers().size() == 1) {
        const auto& action = notification.actions.handlers().begin()->second;
        if (action.name == "open" && action.parameters.properties.size() == 0) {
            // shortcut/optimization: if the notification gives the only option to open it, there's no
            // need to ask LLM whether it wants to open the notification because it does it
            // in 100% cases.
            // Also, this greatly fits in the current architecture, because we can't change notification
            // text at runtime, BUT we can provide more recent data by giving the notification code
            // control by calling "open()".
            page_injection::OpenChatInjection openChat;
            notification.message = co_await action.handler({
              .tools = notification.actions,
              .args = AJson {},
              .temporaryContext = temporaryContext,
              .allToolCalls = {},
              .openChatInjection = &openChat,
            });
            // Alex2772 (20 Dec 2026): the chat-open handler reports what the conversation is about (the header
            // line and the page references); the user message is composed from it in handleNotification.
            notification.header = std::move(openChat.header);
            notification.pageReferences = std::move(openChat.pageReferences);
            notification.recallHistory = std::move(openChat.recallHistory);
        }
    }
}

[[nodiscard]]
static bool
processIgnoreChance(ALogger& logger, IOpenAIChat::Session& temporaryContext, bool& canIgnore, const IOpenAIChat::Message& lastLLMResponse) {
#ifndef AUI_TESTS_MODULE
    if (std::uniform_real_distribution(0.f, 1.f)(gRandomEngine) < config().suggestIgnoreChance) {   // attempt to make
                                                                                                    // LLM lazy and
                                                                                                    // ignore message :)
        // if (std::exchange(canIgnore, false))
        {   // avoid subsequent knockbacks
            for (const auto& tc : lastLLMResponse.tool_calls) {
                if (tc.function.name == "wait" || tc.function.name == "pause") {
                    return false;
                }
                temporaryContext << IOpenAIChat::Message {
                    .role = IOpenAIChat::Message::Role::TOOL,
                    .content =
                        "Error: do you really want to continue? Think again; repeat `{}` to continue or call wait() to finish."_format(
                            AStringView(tc.function.name)),
                    .tool_call_id = tc.id,
                };
            }
            logger.info(LOG_TAG) << "Begging LLM to be lazy (ignore message)";
            return true;
        }
    }
#endif
    return false;
}

AFuture<> Worker::handleNotification(std::shared_ptr<bool> alive, NotificationManager::Notification notification) {
#ifndef AUI_TESTS_MODULE
    co_await processRandomlyGoSleep(mLogger, mWakeUp);
#endif
    AUI_ASSERT(AThread::current() == getThread());
    AUI_DEFER { mApp.onOffline(); };
    AUI_ASSERT(*alive);
    try {
        bool canIgnore = true;

        // Alex2772 (10 Dec 2026): a diary card lives exactly one turn. The previous turn's cards are
        // removed here, as the exact inverse of what was prepended, so the injection query and every
        // other consumer of the context - shortcut handlers, dumps - never sees a stale card. Tool
        // rounds of the same turn do not strip: this is the top of a turn.
        stripDiaryCards();

        co_await processShortcutOpen(notification, mTemporaryContext);

        // Alex2772 (20 Dec 2026): the chat-open page injection lives in the notification cycle: the channel
        // supplies the header line and the page references in the notification; the pages are loaded here by
        // the core injector and the message is composed with the exact separators the Telegram path glued the
        // open-chat text with before. This text is persistent context: it is not a one-turn card - no
        // stripCards or cooldown. An unchanged page already in the context is not repeated.
        if (notification.header || !notification.pageReferences.empty()) {
            const auto maxChars = std::size_t(std::max(0, config().pageInjectionMaxChars));
            AString composed;
            if (notification.header) {
                composed += *notification.header;
            }
            if (!notification.pageReferences.empty()) {
                auto pages = page_injection::injectPages(mApp.diary().pages(), notification.pageReferences, maxChars,
                    config().toolsDedup ? mTemporaryContext : kEmptyTemporaryContext);
                if (!pages.empty()) {
                    if (!composed.empty()) {
                        composed += "\n";
                    }
                    composed += std::move(pages);
                }
            }
            composed += std::move(notification.message);
            notification.message = std::move(composed);
        }

        mLogger.info(LOG_TAG) << "Processing notification: " << notification.message;

        mTemporaryContext << IOpenAIChat::Message {
            .role = IOpenAIChat::Message::Role::USER,
            .content = std::move(notification.message),
        };

        if (mTemporaryContext.isTooLarge()) {
            // we are stuck; ignore the event
            mLogger.warn("AppBase") << "Fatal overflow of context; can't recover";
            mTemporaryContext.clear();
            mInjectedCards.clear();   // the cards went with the context: nothing left to strip
            co_return;
        }

        // naxyi was here.
        // the reasons why I have moved it below diary lookup:
        // 1. Each lookup adds ~1s delay. So each time LLM uses send_telegram_message, there is a diary
        // lookup.
        // 2. Once again send_telegram_message. Instead of one big message, LLM is encouraged to send
        // multiple small
        //    messages instead (in the chatting culture the latter is more natural). When we insert
        //    occasional diary entries between LLMs send_telegram_message calls, it simply loses its
        //    focus and starts to spam with messages filled with random cues from the diary.
        //
        //    This feels like your participant has ADHD, and they can't finish their thought; instead
        //    they remember random fact from their sick brain and start yelling "DID YOU KNOW U SHOULD
        //    SHIT STANDING UPRIGHT" while didn't finish their explanation on why c++ is better than
        //    rust.
        bool pauseFlag = false;

        // Alex2772 (10 Dec 2026): the mandatory diary injection ("what she suddenly remembers") lives
        // in code, not in a prompt: Kuni recalls without deciding to call a tool. It is compact and
        // budgeted because injecting whole entries bloated the context, and it fires exactly once per
        // incoming notification - never between the tool calls of one turn, for the reasons described
        // above.
        if (AString diaryCards = co_await buildDiaryInjection(std::move(notification.recallHistory)); !diaryCards.empty()) {
            // into the content of the last message, never into the system prompt or earlier messages:
            // the start of the context is never changed mid-session. The exact text is kept in
            // mInjectedCards to be stripped back out when the turn is over.
            mTemporaryContext.last().content =
                DiaryInjection::prependCards(diaryCards, mTemporaryContext.last().content);
            mInjectedCards = std::move(diaryCards);
        }
        bool inspectReasoning = true;
        const auto continuationRounds = config().diaryInjectionReasoningContinuationRounds;
        const auto continuationPosition = mTemporaryContext.size();
        AVector<IOpenAIChat::Message> reasoningContinuation;
        ASet<AString> recalledPages;
        const auto contextWithContinuation = [&] {
            auto session = mTemporaryContext;
            session.insert(session.begin() + continuationPosition, reasoningContinuation.begin(), reasoningContinuation.end());
            return session;
        };

    naxyi_preserve_ctx:
        if (mTemporaryContext.size() < continuationPosition) {
            co_return;
        }
        updateTools(notification.actions);
        auto escape = [&](OpenAITools::Ctx ctx) -> AFuture<AString> {
            pauseFlag = true;
            if (mApp.isActingProactively()) {
                // at the end of "actProactively", let's try to encourage LLM to write someone, still.
                // if LLM's haven't written to anyone at this point, this notification will guide the
                // LLM that dismissive action is not acceptable and LLM will try to revisit some older
                // dialog despite no cue. if LLM actually have written to someone at this point, LLM
                // will initiate a dialog with one more person.
                mApp.notificationManager().passNotificationToAI({
                    .message = "You should write someone else and be more proactive.",
                    .pin = "<act_proactively />",
                });
            }
            co_return "Success";
        };
        notification.actions.insert({
          .name = "pause",
          .description = "Pauses the conversation",
          .handler = escape,
        });
        notification.actions.insert({
          .name = "wait",
          .description = "Wait until further notifications",
          .handler = escape,
        });
        const IOpenAIChat::Params chatParams {
            .systemPrompt = mApp.getSystemPrompt(),
            .tools = notification.actions.asJson(),
        };
        const auto generate = [&](const IOpenAIChat::Session& session, bool inspect) -> AFuture<ReasoningDraft> {
            _<ReasoningRecall> recall;
            bool recallStarted = false;
            const auto observeReasoning = [&](const IOpenAIChat::Response& response) {
                if (!inspect || response.choices.empty() || ReasoningRecall::textOf(response.choices.front().message).empty()) {
                    return;
                }
                try {
                    if (!std::exchange(recallStarted, true)) {
                        recall = mDiaryInjection.startReasoningRecall(mApp.openAI(), mTemporaryContext, recalledPages);
                    }
                    if (recall) {
                        recall->observe(ReasoningRecall::textOf(response.choices.front().message));
                    }
                } catch (const AException& e) {
                    recall = nullptr;
                    mLogger.warn(LOG_TAG) << "Reasoning recall skipped: " << e;
                }
            };
            MetricsBreadcumbs::Point metric(mApp.metricBreadcumbs(), "function", "notification processing loop");
            ScopedPhaseTimer phaseTimer(mApp, "thinking");
            auto response = mApp.openAI()->chatStreaming(chatParams, session);
            auto connection = connect(response->response.changed, mApp, [&](IOpenAIChat::Response response) {
                observeReasoning(response);
                mApp.onResponseAssembling(std::move(response));
            });
            AUI_DEFER { connection->disconnect(); };
            co_await response->completed;
            observeReasoning(*response->response);
            co_return ReasoningDraft { .answer = std::move(*response->response), .recall = std::move(recall) };
        };
        const auto firstRequest = std::exchange(inspectReasoning, false);
        const auto generateForTurn = [&]() -> AFuture<ReasoningDraft> {
            if (reasoningContinuation.empty()) {
                co_return co_await generate(mTemporaryContext, firstRequest);
            }
            const auto session = contextWithContinuation();
            if (session.isTooLarge()) {
                reasoningContinuation.clear();
                mLogger.info(LOG_TAG) << "Reasoning recall continuation dropped reason=context_limit";
                co_return co_await generate(mTemporaryContext, firstRequest);
            }
            co_return co_await generate(session, firstRequest);
        };
        auto draft = co_await generateForTurn();
        const auto replayLimit = std::max(std::size_t(1), continuationRounds);
        std::size_t replays = 0;
        AStringView stopReason = "no_reasoning_or_pages";
        while (replays < replayLimit && draft.recall && !draft.answer.choices.empty()) {
            auto reasoning = ReasoningRecall::textOf(draft.answer.choices.front().message);
            try {
                stopReason = "recall_error";
                const auto result = co_await draft.recall->finish(reasoning).withTimeout(12s);
                if (result.windows) {
                    mLogger.info(LOG_TAG)
                        << "Reasoning recall windows=" << result.windows << " searched=" << result.searched << " candidates="
                        << result.candidates << " embedding_failed=" << result.embeddingFailed << " search_timed_out="
                        << result.searchTimedOut << " selected=" << (result.match ? result.match->fileName : AString {});
                }
                if (!result.match) {
                    stopReason = result.embeddingFailed ? "embedding_failed" : "no_verified_page";
                    break;
                }
                if (mTemporaryContext.size() < continuationPosition) {
                    co_return;
                }
                auto cards = mDiaryInjection.reasoningCard(*result.match, mTemporaryContext);
                if (cards.empty()) {
                    stopReason = "card_unavailable";
                    break;
                }
                const auto recollection = "<system_reminder>\n{}\n{}</system_reminder>\n"_format(
                    AStringView(prompts().reasoningRecallReminder).trim(), cards);
                auto session = contextWithContinuation();
                if (continuationRounds) {
                    session << IOpenAIChat::Message {
                      .role = IOpenAIChat::Message::Role::ASSISTANT,
                      .reasoning_content = reasoning,
                    } << IOpenAIChat::Message {
                      .role = IOpenAIChat::Message::Role::USER,
                      .content = recollection,
                    };
                } else {
                    session.last().content = DiaryInjection::prependCards(recollection, session.last().content);
                }
                if (session.isTooLarge()) {
                    stopReason = "context_limit";
                    break;
                }
                mLogger.info(LOG_TAG)
                    << "Reasoning recall injected page=" << result.match->fileName << " round=" << (replays + 1) << '\n'
                    << recollection;
                recalledPages.insert(result.match->fileName);
                stopReason = "replay_error";
                auto replay = co_await generate(session, continuationRounds && replays + 1 < replayLimit);
                const AStringView finishReason =
                    replay.answer.choices.empty() ? AStringView {} : AStringView(replay.answer.choices.front().finish_reason);
                if (replay.answer.choices.empty() ||
                    (continuationRounds && finishReason != "stop" && finishReason != "tool_calls")) {
                    stopReason = "incomplete_replay";
                    break;
                }
                if (mTemporaryContext.size() < continuationPosition) {
                    co_return;
                }
                if (continuationRounds) {
                    // Alex2772 (25 Dec 2026): the draft and the technical user message belong only to the
                    // model's request. Tool handlers and dumps need the conversation as it actually happened.
                    reasoningContinuation << std::move(session[session.size() - 2]) << std::move(session.last());
                } else {
                    mTemporaryContext.last().content = std::move(session.last().content);
                    mInjectedCards = DiaryInjection::prependCards(recollection, mInjectedCards);
                }
                mDiaryInjection.rememberReasoningPage(result.match->fileName);
                draft = std::move(replay);
                ++replays;
                stopReason = "no_reasoning_or_pages";
                mLogger.info(LOG_TAG) << "Reasoning recall replay page=" << result.match->fileName << " verified_by=source_and_reasoning";
            } catch (const AException& e) {
                const auto message = e.getMessage();
                const auto timeout = message.find("timed out after ");
                if (timeout != AString::NPOS) {
                    mLogger.warn(LOG_TAG) << "Reasoning recall skipped: " << message.substr(timeout);
                } else {
                    mLogger.warn(LOG_TAG) << "Reasoning recall skipped: " << e;
                }
                break;
            }
        }
        if (firstRequest && continuationRounds && config().diaryInjectionStreamingReasoning && config().diaryInjectionSemanticPages) {
            mLogger.info(LOG_TAG)
                << "Reasoning recall continuation rounds=" << replays << " limit=" << replayLimit
                << " stop=" << (replays == replayLimit ? "round_limit" : stopReason);
        }
        auto& botAnswer = draft.answer;
        AUI_ASSERT(AThread::current() == getThread());

        if (botAnswer.choices.empty() || botAnswer.choices.at(0).message.tool_calls.empty()) {
            // no tool calls.
            // each LLMs turn should end with "wait" or "pause"
            mLogger.warn(LOG_TAG) << "LLM didn't perform any action.";
            if (!botAnswer.choices.empty()) {
                // guiderails to make LLM tool-centric.
                const auto& content = botAnswer.choices.at(0).message.content;
                if (content.contains("#send_telegram_message")) {
                    // qwen3.5 bug: misused examples
                    mTemporaryContext << IOpenAIChat::Message {
                        .role = IOpenAIChat::Message::Role::USER,
                        .content =
                            "Nice thoughts! However you should be tool-centric. Make sure you "
                            "made tool calls. The message you provided is not visible to anyone but "
                            "you.",
                    };
                    goto naxyi_preserve_ctx;
                }
                if (content.contains("<message") && content.contains("</message>")) {
                    // gemma4 bug: does not perform tool calls, instead, replies with the following
                    // content <message message_id=\"8759834210\" date=\"2026-04-16 01:56:10\"
                    // sender=\"You (Kuni)\"> Ой, и что же ты там читаешь? Надеюсь, только самое милое!
                    // 😼✨
                    // </message>

                    mTemporaryContext << IOpenAIChat::Message {
                        .role = IOpenAIChat::Message::Role::USER,
                        .content =
                            "Nice thoughts! However you should be tool-centric. Make sure you "
                            "made tool calls. The message you provided is not visible to anyone but "
                            "you. Call "
                            "#wait if you are unsure.",
                    };
                    goto naxyi_preserve_ctx;
                }
            }
            // punish llm for not performing tool calls.
            mTemporaryContext << IOpenAIChat::Message {
                .role = IOpenAIChat::Message::Role::USER,
                .content =
                    "Nice thoughts! However you should be tool-centric. Make sure you "
                    "made tool calls. The message you provided is not visible to anyone but you. Call "
                    "#wait if "
                    "you are unsure.",
            };
            goto naxyi_preserve_ctx;
        }

        if (processIgnoreChance(mLogger, mTemporaryContext, canIgnore, botAnswer.choices.at(0).message)) {
            goto naxyi_preserve_ctx;
        }

        {
            auto toolCalls = co_await notification.actions.handleToolCalls(
                botAnswer.choices.at(0).message.tool_calls, mApp.metricBreadcumbs(), mTemporaryContext, mLogger);
            if (ranges::any_of(toolCalls, [](const IOpenAIChat::Message& msg) {
                    return msg.content.contains(IOpenAIChat::EMBEDDING_TAG);
                })) {
                // Indicates a low quality tool call.
                //
                // This tag is used as an exception condition within a tool handler, and handled by
                // AppBase. When caught, LLM's tool call appends to the user's last message, and user's
                // last message will be sent again.
                //
                // This allows the feedback workflow: when a low quality message was passed to
                // send_telegram_message, it can throw EMBEDDING_TAG to rollback before LLM's
                // #send_telegram_message and slightly adjust LLM's following action. This differs from
                // the standard AException workflow which is used for technical errors (such as you were
                // banned, or no internet connection) whose are meaningful to LLM and it can adopt to.

                if (botAnswer.usage.prompt_tokens > config().diaryTokenCountTrigger) {
                    // we are stuck; ignore the event
                    mLogger.warn("AppBase")
                        << "LLM can't find proper response to the notification; "
                           "context is overflown. Ignoring event and dumping context";
                    co_await diaryDumpMessages();
                    co_return;
                }
                goto naxyi_preserve_ctx;
            }
            mTemporaryContext << botAnswer.choices.at(0).message;
            mTemporaryContext << std::move(toolCalls);
            mLogger.info(LOG_TAG) << "Tool call response: " << mTemporaryContext.last().content;
            AUI_ASSERT(AThread::current() == getThread());
        }

        if (pauseFlag) {
        finish:
            if (botAnswer.usage.total_tokens >= config().diaryTokenCountTrigger) {
                co_await diaryDumpMessages();
            }
            co_return;
        }
        if (!notification.actions.handlers().empty()) {
            mTemporaryContext.last().content +=
                "\nWhat's your next action? Use a `tool` to act. The following tools available: " +
                AStringVector(notification.actions.handlers().keyVector()).join(", ");
        }
        // the diary injection above is deliberately skipped here: it must not run between the tool
        // calls of one turn.
        goto naxyi_preserve_ctx;
    } catch (const AException& e) {
        mLogger.err(LOG_TAG) << "Failed to process notification: \"" << notification.message << "\"" << e;
        if (e.getMessage().lowercase().contains("json")) {
            // If there's a JSON error, it means we have irreversibly damaged context. Best way to solve
            // this is to drop the temporary context entirery.
            mLogger.warn("AppBase") << "Context is damaged. Dropping context";
            mTemporaryContext.clear();
            mInjectedCards.clear();   // the cards went with the context: nothing left to strip
        }
    }
}

Worker::Worker(size_t name, AppBase& app):
    mName(name),
    mApp(app),
    mDiaryInjection({
      .diary = app.diary(),
      .openAI = *app.openAI(),
      .logger = mLogger,
    }) {
    mAliveToken = _new<bool>(true);

    getThread()->enqueue([=, this, alive = mAliveToken] {
        if (!*alive)
            return;
        mAsync << mApp.notificationManager().run(mWorkerPins, [=, this](NotificationManager::Notification notification) -> AFuture<bool> {
            co_await handleNotification(alive, std::move(notification));
            co_return *alive;
        });
    });
}

Worker::~Worker() { *mAliveToken = false; }

AFuture<AString> Worker::buildDiaryInjection(AVector<page_injection::RecallMessage> recallHistory) {
    // the enabled() guard keeps the diary_lookup phase unreported when the injection is off or the
    // diary is empty (build() re-checks it on its own).
    if (!mDiaryInjection.enabled()) {
        co_return "";
    }
    ScopedPhaseTimer phaseTimer(mApp, "diary_lookup");
    co_return co_await mDiaryInjection.build(
        mTemporaryContext, config().diaryInjectionSemanticPages ? mApp.getSystemPrompt() : AString {},
        std::move(recallHistory));
}

void Worker::stripDiaryCards() {
    if (mInjectedCards.empty()) {
        return;   // nothing was injected: nothing to remove
    }
    for (auto& message : mTemporaryContext) {
        if (message.content.startsWith(mInjectedCards)) {
            message.content = DiaryInjection::stripCards(mInjectedCards, message.content);
            break;   // the cards were prepended to exactly one message
        }
    }
    mInjectedCards.clear();
}

void Worker::updateTools(OpenAITools& tools) {
    mApp.updateTools(tools, mTemporaryContext);
}

AFuture<> Worker::diaryDumpMessages() {
    mWorkerPins.clear();
    // the dump must never see the cards: they are this turn's scaffolding, not something that was
    // said, and the dump would copy them back into the diary as new entries.
    stripDiaryCards();
    co_await mApp.diaryDumpMessages(mTemporaryContext);
}
