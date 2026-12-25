//
// proxy_tool_set: the diary tools offered to an IDE client,
// with `sleep` only where the caller passes it (see tools/proxy_tool_set.h). Both toolsFactory lambdas of
// main.cpp build the set through this function.
//

#include "proxy_tool_set.h"

#include "digest_overview.h"
#include "entry_grep.h"
#include "diary_read.h"
#include "entry_search.h"
#include "page_find.h"

OpenAITools tools::proxyToolSet(Diary& diary, AOptional<OpenAITools::Tool> sleepTool) {
    OpenAITools tools {
        tools::entrySearch(diary),
        tools::diaryRead(diary),
        tools::entryGrep(diary),
        tools::pageFind(diary),
        tools::digestOverview(diary),
    };
    if (sleepTool) {
        tools.insert(*std::move(sleepTool));
    }
    return tools;
}
