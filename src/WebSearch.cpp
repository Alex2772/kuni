#include "WebSearch.h"

#include "AUI/Json/Conversion.h"
#include "AUI/Curl/ACurl.h"
#include "AUI/Logging/ALogger.h"
#include "config.h"

static constexpr auto LOG_TAG = "WebSearch";

AJSON_FIELDS(web::Result,
    AJSON_FIELDS_ENTRY(title)
    AJSON_FIELDS_ENTRY(url)
    AJSON_FIELDS_ENTRY(content)
    )

namespace {
AFuture<AJson> request(AString endpoint, AJson body) {
    AVector<AString> headers = {
        "Content-Type: application/json",
        "Authorization: Bearer {}"_format(config().webSearchOllamaKey),
    };
    auto response = AJson::fromBuffer(
        (co_await ACurl::Builder(std::move(endpoint))
             .withMethod(ACurl::Method::HTTP_POST)
             .withHeaders(std::move(headers))
             .withBody(AJson::toString(body))
             .runAsync())
            .body);
    if (response.contains("error")) {
        throw AException("Ollama web API error: " + AJson::toString(response["error"]));
    }
    ALOG_TRACE(LOG_TAG) << "Response: " << AJson::toString(response);
    co_return response;
}
}   // namespace

AFuture<AVector<web::Result>> web::search(AString query, int maxResults) {
    ALOG_TRACE(LOG_TAG) << "web::search: " << query;
    AJson body = AJson::Object { { "query", std::move(query) } };
    if (maxResults > 0) {
        body["max_results"] = maxResults;
    }
    auto response = co_await request("https://ollama.com/api/web_search", std::move(body));
    if (response["results"].isNull()) {
        co_return AVector<Result> {};
    }
    co_return aui::from_json<AVector<Result>>(response["results"]);
}

AFuture<AJson> web::fetch(AString url) {
    ALOG_TRACE(LOG_TAG) << "web::fetch: " << url;
    AJson body = AJson::Object { { "url", std::move(url) } };
    co_return co_await request("https://ollama.com/api/web_fetch", std::move(body));
}
