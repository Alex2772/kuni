#include "web_fetch.h"

#include "WebSearch.h"
#include "config.h"

OpenAITools::Tool tools::webFetch() {
    return {
        .name = "web_fetch",
        .description = "Open a public web page by URL. Returns its title, extracted content and links.",
        .parameters = {
            .properties = {
                { "url", { .type = "string", .description = "Public web page URL." } },
            },
            .required = { "url" },
        },
        .handler = [](OpenAITools::Ctx ctx) -> AFuture<AString> {
            if (!config().capabilityWebSearch) {
                co_return "Web search is disabled.";
            }
            const auto url = ctx.args["url"].asStringOpt().valueOrException("url string is required");
            if (url.trim().empty()) {
                co_return "Provide a non-empty public URL.";
            }
            try {
                co_return AJson::toString(co_await web::fetch(url));
            } catch (const AException& e) {
                ctx.logger.err("web_fetch") << e;
                co_return "Web page is currently unavailable.";
            }
        },
    };
}
