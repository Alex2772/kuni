#include "web_search.h"

#include "WebSearch.h"
#include "config.h"

OpenAITools::Tool tools::webSearch() {
    return {
        .name = "web_search",
        .description = "Search the public internet for current or factual information. Returns page titles, URLs and "
                       "relevant snippets. Use public search terms only. Open a result with #web_fetch.",
        .parameters = {
            .properties = {
                { "query", { .type = "string", .description = "Public web search query." } },
            },
            .required = { "query" },
        },
        .handler = [](OpenAITools::Ctx ctx) -> AFuture<AString> {
            if (!config().capabilityWebSearch) {
                co_return "Web search is disabled.";
            }
            const auto query = ctx.args["query"].asStringOpt().valueOrException("query string is required");
            if (query.trim().empty()) {
                co_return "Provide a non-empty search query.";
            }
            try {
                auto results = co_await web::search(query);
                AJson::Array response;
                for (auto& result : results) {
                    response.emplace_back(AJson::Object {
                        { "title", std::move(result.title) },
                        { "url", std::move(result.url) },
                        { "content", std::move(result.content) },
                    });
                }
                co_return AJson::toString(AJson(std::move(response)));
            } catch (const AException& e) {
                ctx.logger.err("web_search") << e;
                co_return "Web search is currently unavailable.";
            }
        },
    };
}
