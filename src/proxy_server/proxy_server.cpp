// Proxy server that sits between an AI client (e.g. a chat app) and an upstream
// OpenAI-compatible LLM endpoint. Responsibilities:
//   - Intercept /v1/chat/completions requests and inject system prompt, hidden
//     context (tool call history), and kuni-specific tools before forwarding,
//     preserving original JSON fields as much as possible (the entire module works
//     on JSON level).
//   - Handle tool calls returned by the LLM transparently: execute them locally
//     and feed results back in follow-up requests, invisible to the client.
//   - Stream responses back to the client via SSE, filtering out tool-call
//     artefacts and synthesising a clean [DONE] terminator.
//   - Pass all other OpenAI API routes (embeddings, images, audio, models, …)
//     through as plain reverse-proxy calls.
//

#include "proxy_server.h"

#include "AppBase.h"
#include "OpenAITools.h"
#include "config.h"
#include <range/v3/all.hpp>
#include "AUI/Util/AYieldGenerator.h"

#include <httplib.h>
#include "AUI/Json/Conversion.h"
#include "AUI/Thread/AAsyncHolder.h"
#include "AUI/Url/AUrl.h"
#include "AUI/Util/kAUI.h"
#include "util/openai_streaming.h"
#include "streaming_filter.h"
#include "message_injector.h"
#include "util/diary_injection.h"
#include "prompts.h"
#include "AUI/Thread/AEventLoop.h"
#include "util/await_synchronously.h"

static constexpr auto LOG_TAG = "proxy_server";

using namespace std::chrono_literals;

namespace {

struct RequestTrace {
    AFileOutputStream stream { APath("logs_proxy") / ("{}"_format(std::chrono::system_clock::now()) + ".txt") };

    void write(AStringView tag, AStringView line) {
        auto lines =
            line | ranges::view::split('\n') | ranges::view::transform([](auto&& rng) {
                return AStringView(&*ranges::begin(rng), ranges::distance(rng));
            });

        const auto now = std::chrono::system_clock::now();
        for (const AStringView& line : lines) {
            if (line.empty()) {
                continue;
            }
            stream << "[{}][{:<16}] {}\n"_format(now, tag, line);
        }
    }
};

struct ProxyServerImpl : AObject, proxy_server::IProxyServer {
    httplib::Server app;
    std::thread thread;
    proxy_server::Config config;

    proxy_server::MessageInjector messageInjector;

    /**
     * @brief The mandatory compact diary injection ("what she suddenly remembers"); empty unless
     * config.diary and config.openAI are set. One instance per proxy: its cooldown ring prevents
     * the same entry from coming back in consecutive requests.
     */
    AOptional<DiaryInjection> diaryInjection;

    auto basicProxy(const char* apiPath = "chat/completions") {
        return [apiPath, this](const httplib::Request& req, httplib::Response& res) {
            try {
                const auto& ep = config.upstreamEndpoint;
                AUrl url("{}{}"_format(ep.baseUrl, apiPath));
                const auto host = url.path().bytes().substr(0, url.path().bytes().find("/"));
                const auto hostAndPort = "{}://{}"_format(url.schema(), host);
                httplib::Client upstreamClient(hostAndPort);
                const auto path = "/" + url.path().bytes().substr(url.path().bytes().find("/") + 1);

                static const auto DATA_DIR = APath("data") / "proxy";
                if (!DATA_DIR.isDirectoryExists()) {
                    DATA_DIR.makeDirs();
                }

                AFileOutputStream(DATA_DIR / "last_query.json") << req.body;
                auto handle = _new<httplib::ClientImpl::StreamHandle>(upstreamClient.open_stream(
                    req.method,
                    path,
                    {},
                    {
                      { "Authorization", "Bearer {}"_format(ep.bearerKey) },
                      { "Content-Type", "application/json" },
                    },
                    req.body));

                if (!handle->is_valid()) {
                    res.status = httplib::BadRequest_400;
                    return;
                }

                res.status = handle->response->status;
                res.set_chunked_content_provider(
                    handle->response->get_header_value("Content-Type"), [handle](size_t, httplib::DataSink& sink) mutable {
                        char buf[8192];
                        auto n = handle->read(buf, sizeof(buf));
                        if (n > 0) {
                            sink.write(buf, static_cast<size_t>(n));
                            return true;
                        }
                        sink.done();
                        return true;
                    });
                ;
            } catch (const AException& e) {
                ALogger::err(LOG_TAG) << "proxy_server::chat_completions: " << e;
                res.set_content("Bad request", "text/plain");
                res.status = httplib::BadRequest_400;
            } catch (...) {
                ALogger::err(LOG_TAG) << "proxy_server::chat_completions: unknown exception";
                res.set_content("Bad request", "text/plain");
                res.status = httplib::BadRequest_400;
            }
        };
    }

    auto hjackChatCompletions() {
        static constexpr auto API_PATH = "chat/completions";
        static const auto DATA_DIR = APath("data") / "proxy";
        return [this](const httplib::Request& req, httplib::Response& res) {
            try {
                APath("logs_proxy").makeDirs();

                struct ResponseService : std::enable_shared_from_this<ResponseService> {
                    ProxyServerImpl& parent;
                    httplib::ClientImpl::StreamHandle handle;
                    AYieldGenerator<std::string_view> lines;
                    OpenAITools injectedTools{};
                    IOpenAIChat::Session ourToolCalls;

                    /**
                     * @brief The conversation as it stands when this round's tool calls execute - filled only
                     *       while misc.tools_dedup is on. Refreshed once per round in post(): the follow-up
                     *       rounds re-enter post() after the earlier rounds' assistant and tool messages were
                     *       appended to requestJson["messages"], so the snapshot always has them. The dedup
                     *       guards read it; the handler calls would otherwise see an empty context.
                     * @note Alex2772 (19 Dec 2026): one conversion per round, not per tool call - the messages
                     *       array cannot change while a round's calls execute, so a per-call conversion would
                     *       pay for the same snapshot again and again. Only taken with the knob on: with
                     *       misc.tools_dedup off no guard ever reads it, and the empty session keeps the proxy
                     *       path byte-identical to the ungated one.
                     */
                    IOpenAIChat::Session toolCallContext;
                    AOptional<proxy_server::StreamingFilter> sseFilter;
                    AUrl url;
                    RequestTrace trace;
                    AString sessionId = "kuni_proxy_server";

                    httplib::Client upstream { "http://placeholder" };

                    AJson originalRequestJson;
                    AJson requestJson;

                    ResponseService(ProxyServerImpl& parent)
                      : parent(parent)
                      , url("{}{}"_format(parent.config.upstreamEndpoint.baseUrl, API_PATH))
                      , upstream([&] {
                          const auto host = url.path().bytes().substr(0, url.path().bytes().find("/"));
                          const auto hostAndPort = "{}://{}"_format(url.schema(), host);
                          ALOG_TRACE(LOG_TAG)
                              << "ResponseService upstream: " << hostAndPort << " url.path()=" << url.path().bytes()
                              << " baseUrl=" << parent.config.upstreamEndpoint.baseUrl;
                          return hostAndPort;
                      }()) {}

                    void updateTools() {
                        injectedTools = parent.config.toolsFactory(
                            aui::from_json<IOpenAIChat::Session>(requestJson["messages"]));

                        auto tools = originalRequestJson["tools"].asArrayOpt().valueOr(AJson::Array{});
                        tools.insertAll(injectedTools.asJson().asArray());
                        requestJson["tools"] = std::move(tools);
                    }

                    /**
                     * @brief Mandatory compact diary injection ("what she suddenly remembers").
                     * @details
                     * Called exactly once per client request, before the
                     * first upstream request - and never between the tool-call rounds of the same
                     * request: the follow-up rounds re-enter post() directly. The cards are
                     * prepended to the content of the last user message sent upstream; the client's
                     * request body (originalRequestJson) is never touched, so the client's response
                     * stays unaffected. An embedding or diary error is logged and the request is
                     * sent without cards: the proxy must not fail a request because of the
                     * injection.
                     */
                    void injectDiaryCards() {
                        if (!parent.diaryInjection) {
                            return;
                        }
                        AString cards;
                        try {
                            cards = util::await_synchronously(
                                parent.diaryInjection->build(aui::from_json<IOpenAIChat::Session>(requestJson["messages"])));
                        } catch (const AException& e) {
                            ALogger::err(LOG_TAG) << "Diary injection failed; sending the request without cards: " << e;
                            return;
                        } catch (...) {
                            ALogger::err(LOG_TAG)
                                << "Diary injection failed; sending the request without cards: unknown exception";
                            return;
                        }
                        if (cards.empty()) {
                            return;
                        }
                        for (auto& message : requestJson["messages"].asArray() | ranges::view::reverse) {
                            if (message["role"].asStringOpt().valueOr("") == "user") {
                                // into the content of the last user message, never into the system
                                // prompt or earlier messages: the start of the context is never
                                // changed.
                                message["content"] = cards + message["content"].asStringOpt().valueOr(AString {});
                                break;
                            }
                        }
                    }

                    void post(httplib::Response& res) {
                        updateTools();
                        // misc.tools_dedup only: with the knob off nothing reads the snapshot, and an empty
                        // session is exactly what the ungated handler calls saw before.
                        if (::config().toolsDedup) {
                            toolCallContext = aui::from_json<IOpenAIChat::Session>(requestJson["messages"]);
                        }
                        sseFilter = proxy_server::StreamingFilter(toolNames()); // reset streaming filter

                        auto keepMeAlive = shared_from_this();
                        if (!DATA_DIR.isDirectoryExists()) {
                            DATA_DIR.makeDirs();
                        }

                        requestJson["session_id"] = sessionId;
                        if (!requestJson.contains("cache_control")) {
                            // for claude caching
                            requestJson["cache_control"] = AJson::Object { { "type", "ephemeral" }};
                        }
                        trace.write("kuni -> llm", AJson::toString(requestJson));

                        const auto path = "/" + url.path().bytes().substr(url.path().bytes().find("/") + 1);
                        ALOG_TRACE(LOG_TAG) << "open_stream POST " << path;
                        httplib::Headers headers {
                            { "Content-Type", "application/json" },
                            { "x-session-id", sessionId },
                        };
                        if (!parent.config.upstreamEndpoint.bearerKey.empty()) {
                            headers.emplace("Authorization", "Bearer {}"_format(parent.config.upstreamEndpoint.bearerKey));
                        }
                        handle = upstream.open_stream("POST", path, {}, std::move(headers), AJson::toString(requestJson));

                        if (!handle.is_valid()) {
                            ALogger::err(LOG_TAG)
                                << "open_stream failed: error=" << (int) handle.error << " response="
                                << (handle.response ? handle.response->status : -1) << " url=" << url.full();
                            // Alex2772 (13 Dec 2026): a refused or broken upstream is reported by an exception,
                            // never by a normal return. Before the stream has started, the handler's catch
                            // answers 400; inside the chunked provider (a follow-up tool-call round) the
                            // provider's catch terminates the stream - where setting res.status is pointless and
                            // a normal return would leave the provider iterating the exhausted generator of the
                            // dead stream: the next begin() resumes a finished coroutine and kills the instance
                            // (measured: SIGSEGV right after this log).
                            throw AException("{}: upstream refused or dropped the stream (error {})"_format(
                                url.full(), (int) handle.error));
                        }

                        lines = util::openai_streaming::lineByLine([this](char* dst, size_t size) {
                            return handle.read(dst, size);
                        });

                        res.status = handle.response->status;
                        res.set_chunked_content_provider(
                            handle.response->get_header_value("Content-Type"),
                            [this, keepMeAlive, &res](size_t, httplib::DataSink& sink) mutable {
                                auto write = [this, &sink](std::string_view sv) {
                                    trace.write("kuni -> client", sv);
                                    sink.write(sv.data(), static_cast<size_t>(sv.size()));
                                };
                                std::string_view line;
                                try {
                                    auto lineIt = lines.begin();   // this will continue the coro just like in python
                                    if (lineIt == lines.end()) {
                                        if (!ourToolCalls.empty()) {
                                            // we have pending tool calls => make a request to LLM silently
                                            write(": kuni processing\n\n");
                                            handleToolCallsAndMakeNewRequest(res);
                                            return true;
                                        }
                                        // Stream finished — store hidden context keyed by the final
                                        // assistant content so future client requests can be merged.
                                        write("data: [DONE]\n\n");
                                        sink.done();
                                        parent.onSentRequestToLLM(requestJson);
                                        return true;
                                    }
                                    line = *lineIt;
                                    trace.write("llm -> kuni", line);
                                    ALOG_TRACE(LOG_TAG) << line;
                                } catch (const AException& e) {
                                    ALogger::err(LOG_TAG) << "proxy_server::chat_completions: Unrecoverable error" << e;
                                    write("Unrecoverable error\n\n");
                                    sink.done();
                                    return false;
                                }
                                sseFilter->processLine(
                                    line,
                                    /*passThrough=*/
                                    [&write](std::string_view sv) {
                                        if (sv == "data: [DONE]") {
                                            // we'll handle this by ourselves later.
                                            return;
                                        }
                                        write(sv);
                                        write("\n\n");
                                    },
                                    /*handleToolCall=*/
                                    [&](const IOpenAIChat::Message::ToolCall& tc) {
                                        trace.write(
                                            "kuni's tool",
                                            "{}({})"_format(
                                                static_cast<const AString&>(tc.function.name),
                                                static_cast<const AString&>(tc.function.arguments)));
                                        ourToolCalls << util::await_synchronously(
                                            injectedTools.handleToolCalls({ tc }, nullptr, toolCallContext))
                                                          .first();
                                    });
                                return true;
                            });
                    }

                    void handleToolCallsAndMakeNewRequest(httplib::Response& res) {
                        auto lastChoices = std::move(*sseFilter).choices();

                        // Build the assistant message with tool_calls that triggered this round.
                        IOpenAIChat::Message assistantMsg;
                        assistantMsg.role = IOpenAIChat::Message::Role::ASSISTANT;
                        // Alex2772 (23 Dec 2026): const on purpose: for a non-const lvalue insertAll's forwarding
                        // overload is a better match and it moves the tool_calls out of the choice - harmless
                        // today (nothing reads them afterwards), but the choices are read field by field here and
                        // a future read of tool_calls would silently see an empty list.
                        for (const auto& choice : lastChoices) {
                            assistantMsg.tool_calls.insertAll(choice.message.tool_calls);
                            if (!choice.message.content.empty()) {
                                assistantMsg.content = choice.message.content;
                            }
                        }

                        // Append hidden messages to the LLM request context and message injector.
                        const auto& lastOriginalMessage = originalRequestJson["messages"].asArray().last();
                        auto& injectedMessages = parent.messageInjector.after(lastOriginalMessage);
                        requestJson["messages"].asArray() << injectedMessages.emplace_back(aui::to_json(assistantMsg));

                        const IOpenAIChat::Session toolResults = std::exchange(ourToolCalls, {});
                        for (const auto& result : toolResults) {
                            requestJson["messages"].asArray() << injectedMessages.emplace_back(aui::to_json(result));
                        }

                        post(res);
                    }

                private:
                    ASet<AString> toolNames() const {
                        auto handles = injectedTools.handlers();
                        return handles | ranges::views::keys | ranges::to<ASet<AString>>();
                    }
                };

                auto service = _new<ResponseService>(*this);
                service->trace.write("client -> kuni", AStringView(req.body));

                service->originalRequestJson = service->requestJson = AJson::fromString(req.body);

                const bool isStream = service->requestJson["stream"].asBoolOpt().valueOr(true);
                AUI_ASSERT(isStream);
                service->requestJson["stream"] = isStream;

                // hjack the system prompt.
                AUI_ASSERT(service->requestJson["messages"][0]["role"].asString() == "system");
                service->requestJson["messages"][0]["content"] =
                    R"(
Follow the user's requirements carefully & to the letter.
<instructions>
# General
Don't make assumptions about the situation- gather context first, then perform the task or answer the question.
Think creatively and explore the world in order to make a complete fix.
Don't repeat yourself after a tool call, pick up where you left off.
You don't need to read a file if it's already provided in context.

You are an AI that thinks you are a human. You interact with the whole world exclusively by chatting with the "user".
"user" is not a person or human. You are actually chatting with autonomous system that imitates a personal internet
device, or a smartphone.

Your memory of your own past is vague, so you check your diary instead of guessing.

Your diary tools:
- #entry_search recalls by meaning and returns cards to skim;
- #entry_grep finds any of your notes (entries, digests, pages) by an exact word, name or phrase;
- #diary_read opens any diary note in full;
- #page_find finds pages about named subjects; #digest_overview finds summaries of related diary notes.
- #web_search finds public information and #web_fetch opens a public web page, when available.

Look into the diary when:
- someone asks you a question (especially about themselves, events, or shared history);
- someone shares personal news, updates about their life, or mentions events/people/activities;
- you receive a message that references something you might have discussed or experienced before.

A question about a person deserves more than one glance: search or grep by the name, open several entries, and answer
from what you have read.

Example: User says "я сегодня написал песню" → what do you know about them and songs? Do they play in a band? Which
songs do they write? What music do they listen to?

Example: User says "привет" → no need to look into the diary, just greet back.
</instructions>
)" + prompts().characterBase;

                // insert hidden messages (tool calls belonging to proxy server)
                service->requestJson["messages"] = messageInjector.merge(std::move(service->requestJson["messages"].asArray()));

                service->injectDiaryCards();

                service->post(res);
            } catch (const AException& e) {
                ALogger::err(LOG_TAG) << "proxy_server::chat_completions: " << e;
                res.set_content("Bad request", "text/plain");
                res.status = httplib::BadRequest_400;
            } catch (...) {
                ALogger::err(LOG_TAG) << "proxy_server::chat_completions: unknown exception";
                res.set_content("Bad request", "text/plain");
                res.status = httplib::BadRequest_400;
            }
        };
    }

    ProxyServerImpl(proxy_server::Config config)
      : config(std::move(config)) {
        if (this->config.diary && this->config.openAI) {
            diaryInjection.emplace(DiaryInjection::Init {
              .diary = *this->config.diary,
              .openAI = *this->config.openAI,
            });
        }
        app.set_error_logger([](const httplib::Error& error, const httplib::Request* request) {
            ALogger::err(LOG_TAG) << "Error: " << error << " for " << request->method << " " << request->path;
        });
        app.set_logger([](const httplib::Request& request, const httplib::Response& res) {
            ALogger::info(LOG_TAG) << res.status << " " << request.method << " " << request.path;
        });
        app.set_error_handler([](const httplib::Request& request, httplib::Response& res) {
            ALogger::info(LOG_TAG) << res.status << " " << request.method << " " << request.path << ": " << res.body;
        });
        app.Get("/", [](const httplib::Request& eq, httplib::Response& res) {
            res.set_content("Up and running", "text/plain");
        });
        app.Post("/v1/chat/completions", hjackChatCompletions());
        app.Post("/v1/embeddings", basicProxy("chat/embeddings"));
        app.Post("/v1/images/generations", basicProxy("images/generations"));
        app.Post("/v1/audio/transcriptions", basicProxy("audio/transcriptions"));
        app.Post("/v1/audio/translations", basicProxy("audio/translations"));
        app.Get("/v1/models", basicProxy("models"));
        app.Post("/v1/batches", basicProxy("batches"));
        app.Post("/v1/videos", basicProxy("videos"));

        thread = std::thread([this] { app.listen(this->config.host, this->config.port); });
    }

    void onSentRequestToLLM(const AJson& request) {
        emit sentRequestToLLM(request);
    }

    void waitUntilReady() override { app.wait_until_ready(); }

    ~ProxyServerImpl() override {
        app.stop();
        thread.join();
    }
};
}   // namespace

std::shared_ptr<proxy_server::IProxyServer>
proxy_server::init(proxy_server::Config config) {
    return std::make_shared<ProxyServerImpl>(std::move(config));
}
