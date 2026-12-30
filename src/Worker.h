#pragma once
#include "AUI/Common/AObject.h"
#include "AUI/Thread/AAsyncHolder.h"
#include "IOpenAIChat.h"
#include "NotificationManager.h"
#include "Diary.h"
#include "util/diary_injection.h"

#include <memory>

class AppBase;
struct OpenAITools;

class Worker: public AObject {
public:
    Worker(size_t name, AppBase& app);
    ~Worker();

    /**
     * @brief If Kuni is sleeping, this function wake ups her.
     */
    void wakeUpIfSleeping() {
        mWakeUp = true;
    }

    AFuture<> diaryDumpMessages();

private:
    size_t mName;
    ALogger mLogger{"kuni_worker{}.log"_format(mName)};
    AppBase& mApp;
    ASet<AString> mWorkerPins;
    std::shared_ptr<bool> mAliveToken = std::make_shared<bool>(true);
    bool mWakeUp = false;
    bool mPauseRequested = false;

    /**
     * @brief The cooldown ring of the mandatory diary injection lives here: one per conversation.
     */
    DiaryInjection mDiaryInjection;

    /**
     * @brief The exact diary cards text prepended to the context's message this turn; empty when
     *        nothing was injected.
     * @details
     * A diary card lives exactly one turn: the text is kept so the cards are removed as the exact
     * inverse of what was prepended - before the next turn's injection and before every dump.
     */
    AString mInjectedCards;

    IOpenAIChat::Session mTemporaryContext = [this] {
        IOpenAIChat::Session s;
        s.sessionId = "kuni_main_coro({})"_format(mName);
        return s;
    }();

    // the worker's coroutine. Declared last: AAsyncHolder cancels and waits for it before the members above die.
    AAsyncHolder mAsync;

    AFuture<> handleNotification(std::shared_ptr<bool> alive,
                                 NotificationManager::Notification notification,
                                 const OpenAITools& tools,
                                 const AJson& toolSchema);

    /**
     * @brief Mandatory compact diary injection ("what she suddenly remembers").
     * @details
     * Delegates to DiaryInjection. Returns an empty string when there is nothing to inject
     * (injection disabled, no related entries above the minimum relatedness, etc). The caller
     * prepends the result to the content of the last message.
     */
    AFuture<AString> buildDiaryInjection(AVector<page_injection::RecallMessage> recallHistory);

    /**
     * @brief Removes the injected cards (mInjectedCards) from the context.
     * @details
     * Only a message whose content still starts with the exact injected text is touched: a message
     * typed by a human that merely looks like a card is never modified.
     */
    void stripDiaryCards();

    OpenAITools makeTools();
    AFuture<AString> pause();
};
