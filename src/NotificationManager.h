#pragma once
#include "IOpenAIChat.h"
#include "AUI/Util/kAUI.h"
#include "AUI/Thread/AFuture.h"
#include "util/Signal.h"
#include "util/page_injection.h"

#include <chrono>
#include <deque>
#include <functional>
#include <list>

class NotificationManager {
public:
    struct Notification {
        /**
         * @brief Notification message in natural language passed to LLM.
         * @details
         * Example: You have received a message from User. Would you like to process it?
         */
        AString message;

        /** Opens the conversation that produced the notification before passing it to the model. */
        std::function<AFuture<AString>(ALogger&, const IOpenAIChat::Session&, page_injection::OpenChatInjection&)>
            openConversation;

        /**
         * @brief Priority of the notification. Higher priority notifications will be processed earlier.
         */
        int priority = 0;

        /**
         * @brief Optional freeform pin token that poisons the worker that will process the notification.
         * @details
         * Example pin string: "<chat id=1235 />".
         *
         * The worker pinning mechanism was introduced to pin a chat to specific worker, so the same chat is processed
         * by the same worker, which has more related context.
         */
        AOptional<AString> pin;

        /**
         * @brief Ordered page references the channel wants loaded for this notification's conversation.
         * @details
         * The first reference is the conversation's own subject (in Telegram: the id of the account the chat is
         * with), then the other people involved (the senders), then the conversation's name as the by-name
         * fallback. The Worker loads the pages by these references (page_injection::injectPages) and composes
         * them into the user message together with \c header; a notification carrying neither keeps its message
         * verbatim.
         */
        AVector<page_injection::PageReference> pageReferences;

        /**
         * @brief Optional header line of the conversation ("You switched to the chat ..."), kept apart from the
         *       message body.
         * @details
         * The notification cycle composes the user message as the header, then the loaded pages (when there are
         * any), then \c message.
         */
        AOptional<AString> header;

        /** Chronological text history supplied by the channel for contextual diary recall. */
        AVector<page_injection::RecallMessage> recallHistory;
    };

    struct NotificationHandle {
        Notification notification;

        /**
         * @brief Resolves when the notification was passed to the worker.
         */
        Signal onStartedProcessing = Signal::create();

        /**
         * @brief Resolved by the worker when the notification pass completely processed.
         */
        Signal onProcessed = Signal::create();

        /**
         * @brief Time point the notification was inserted into the queue.
         * @details
         * Used to compute an effective priority dynamically (see \c NotificationManager::effectivePriority),
         * so waiting notifications age up over time and hot-pin boosts decay naturally once no longer
         * applicable, instead of freezing a randomized priority at insertion time.
         */
        std::chrono::steady_clock::time_point insertedAt = std::chrono::steady_clock::now();
    };

    /**
     * @brief Registers a worker and runs it in a loop.
     * @param workerPins a set of string that identifies chats and kinds of events this worker has processed. This
     *        allows to route notifications of the same chat to the same worker.
     * @param worker worker callback. accepts notifications. returns false to break.
     */
    template <typename WorkerCallback>
        requires requires(WorkerCallback&& workerCallback, Notification h) {
            { workerCallback(std::move(h)) } -> aui::same_as<AFuture<bool>>;
        }
    AFuture<> run(ASet<AString>& workerPins, WorkerCallback worker) {
        // the coroutine owns a reference to the list: when it is resumed after the manager is gone (cancellation or
        // abandoned wakeUp are delivered asynchronously), the cleanup below must not touch a dead manager.
        const auto workers = mWorkers;
        auto workerRegistrationToken = workers->insert(workers->end(), Worker { workerPins });
        AUI_DEFER { workers->erase(workerRegistrationToken); };
        while (true) {
            auto handle = nextNotification(workerPins);
            if (!handle) {
                co_await workerRegistrationToken->wakeUp.future;
                workerRegistrationToken->wakeUp = Signal::create();   // reset
                continue;
            }
            handle->notification.message += "\nCurrent time: {} UTC"_format(std::chrono::system_clock::now());
            handle->onStartedProcessing.resolve();
            AUI_DEFER { handle->onProcessed.resolve(); };
            if (!co_await worker(std::move(handle->notification))) {
                break;
            }
        }
    }

    /**
     * @brief Passes an event to the AI to process
     * Think of it as your phone's notifications: you receive a notification, read it and (maybe) react to it.
     */
    const NotificationHandle& passNotificationToAI(Notification notification);

    /**
     * @brief Returns true if any notification contains given substring.
     * @param substring to search in notification texts. Must be unique enough to avoid false positives.
     * @details
     * Can be used to remove obsolete notifications from the queue.
     */
    bool contains(const AString& substring);

    /**
     * @brief Removes notifications by the given substring.
     * @param substring to search in notification texts. Must be unique enough to avoid false positives.
     * @details
     * Can be used to remove obsolete notifications from the queue.
     */
    void removeNotifications(const AString& substring);

private:
    std::deque<NotificationHandle> mNotifications;
    struct Worker {
        const ASet<AString>& pins;
        Signal wakeUp = Signal::create();
    };
    std::shared_ptr<std::list<Worker>> mWorkers = std::make_shared<std::list<Worker>>();

    /**
     * @brief Finds next notification to process.
     * @param pins Worker's pins.
     * @return
     */
    AOptional<NotificationHandle> nextNotification(ASet<AString>& pins);

    /**
     * @brief Computes effective priority of a notification at the current moment in time.
     * @details
     * Effective priority is dynamic (recomputed on every call, never cached/frozen at insertion time):
     * - \c notification.priority as base.
     * - Aging bonus proportional to how long the notification has been waiting
     *   (\c config().priorityAgingPerSecond), which guarantees no notification starves forever - unlike the
     *   old fixed random jitter, this monotonically increases and is not subject to bad luck.
     * - A "hot pin" bonus (\c config().notificationHotPinBoost) if some worker currently holds this
     *   notification's pin, i.e. that worker's LLM context/cache is "warm" for this chat right now. This
     *   naturally creates bursty back-and-forth exchanges within a chat while its context is cached, and
     *   the bonus evaporates by itself once the worker flushes/loses the pin - no explicit cooldown timer
     *   needed.
     */
    int effectivePriority(const NotificationHandle& handle) const;

};
