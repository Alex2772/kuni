#pragma once

#include <AUI/Common/AOptional.h>

#include <Diary.h>
#include <IOpenAIChat.h>
#include <OpenAITools.h>

namespace tools {

/**
 * @brief The tool set the OpenAI-compatible proxy offers to an IDE client: one of each diary reader plus ask.
 * @details
 * Both toolsFactory lambdas of main.cpp build the set through this function, so the tests exercise what the
 * proxy really offers. `sleepTool` rides only when the caller passes it: with Telegram on the factory passes
 * none - any proxy client or a prompt injection through one must not be able to put the live account to sleep -
 * and the proxy-only instance (no Telegram, no account on the line) passes the sleep tool wired to its own
 * diary, so the autonomous copy consolidates by itself.
 */
OpenAITools proxyToolSet(Diary& diary, const _<IOpenAIChat>& openAI, IOpenAIChat::Session ctx,
                         AOptional<OpenAITools::Tool> sleepTool);

}
