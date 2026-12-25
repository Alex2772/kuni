//
// proxy_tool_set: the diary tools offered to an IDE client,
// with `sleep` only where the caller passes it (see tools/proxy_tool_set.h). Both toolsFactory lambdas of
// main.cpp build the set through this function.
//

#include "proxy_tool_set.h"

#include "diary_overview.h"
#include "diary_grep.h"
#include "diary_read.h"
#include "diary_search.h"
#include "diary_find_pages.h"

OpenAITools tools::proxyToolSet(Diary& diary, AOptional<OpenAITools::Tool> sleepTool) {
    OpenAITools tools {
        tools::diarySearch(diary),
        tools::diaryRead(diary),
        tools::diaryGrep(diary),
        tools::diaryFindPages(diary),
        tools::diaryOverview(diary),
    };
    if (sleepTool) {
        tools.insert(*std::move(sleepTool));
    }
    return tools;
}
