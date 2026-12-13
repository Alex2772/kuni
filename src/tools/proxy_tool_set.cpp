//
// proxy_tool_set: the tool set the OpenAI-compatible proxy offers to an IDE client - the diary readers plus
// ask, and `sleep` only where the caller passes it (see tools/proxy_tool_set.h). Both toolsFactory lambdas of
// main.cpp build the set through this function.
//

#include "proxy_tool_set.h"

#include "ask.h"
#include "digest_overview.h"
#include "digest_read.h"
#include "entry_grep.h"
#include "entry_read.h"
#include "entry_search.h"
#include "page_find.h"
#include "page_read.h"

OpenAITools tools::proxyToolSet(Diary& diary, const _<IOpenAIChat>& openAI, IOpenAIChat::Session ctx,
                                AOptional<OpenAITools::Tool> sleepTool) {
    OpenAITools tools {
        tools::ask([ctx = std::move(ctx)] { return ctx.empty() ? AString {} : AString(ctx.last().content); }, openAI, diary),
        tools::entrySearch(diary),
        tools::entryRead(diary),
        tools::entryGrep(diary),
        tools::pageFind(diary),
        tools::pageRead(diary),
        tools::digestOverview(diary),
        tools::digestRead(diary),
    };
    if (sleepTool) {
        tools.insert(*std::move(sleepTool));
    }
    return tools;
}
