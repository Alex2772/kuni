#pragma once
//
// Mock upstream LLM service for proxy_server tests.
// Listens on a free port. Enqueue SSE response bodies; each POST /v1/chat/completions
// pops and serves the next one. All received request bodies are recorded.
//

#include <gtest/gtest.h>
#include <httplib.h>
#include <thread>
#include <queue>

#include "AUI/Json/Conversion.h"

struct MockLlmService {
    httplib::Server server;
    std::thread thread;
    int port;

    std::queue<std::string> responseQueue;
    std::vector<AJson> receivedRequests;

    MockLlmService() {
        server.Post("/v1/chat/completions", [this](const httplib::Request& req, httplib::Response& res) {
            std::string body;
            {
                AJson requestJson = AJson::fromString(req.body);
                receivedRequests.push_back(requestJson);

                // Validate: no tool results should be duplicated in any request
                validateNoToolResultDuplication(requestJson);

                EXPECT_FALSE(responseQueue.empty()) << "MockLlmServer: unexpected request (queue empty)";
                if (responseQueue.empty()) {
                    res.status = 500;
                    res.set_content("No responses enqueued", "text/plain");
                    return;
                }
                body = std::move(responseQueue.front());
                responseQueue.pop();
            }
            res.status = 200;
            res.set_content(body, "text/event-stream");
        });

        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }

    // Validate that tool results don't appear more than once in a single request
    void validateNoToolResultDuplication(const AJson& requestJson) {
        if (!requestJson.contains("messages")) {
            return;
        }
        const auto& messages = requestJson["messages"].asArray();
        AMap<AString, int> toolResultCount;  // key: tool_call_id, value: count

        for (const auto& msg : messages) {
            const auto role = msg["role"].asStringOpt().valueOr("");
            if (role == "tool") {
                const auto toolCallId = msg["tool_call_id"].asStringOpt().valueOr("");
                if (!toolCallId.empty()) {
                    toolResultCount[toolCallId]++;
                }
            }
        }

        // Each tool_call_id should appear at most once
        for (const auto& [toolCallId, count] : toolResultCount) {
            EXPECT_EQ(count, 1) << "Tool result for '" << toolCallId << "' appears " << count
                                   << " times in a single LLM request (should be exactly 1)";
        }
    }

    ~MockLlmService() {
        server.stop();
        thread.join();
    }

    void enqueue(const std::string& sseBody) {
        responseQueue.push(sseBody);
    }

    // Helper: build a minimal SSE response with a single text chunk
    static std::string makeSseText(const std::string& content, const std::string& model = "test-model") {
        AJson chunk = AJson::Object {
            { "id", "chatcmpl-test" },
            { "object", "chat.completion.chunk" },
            { "created", int64_t(0) },
            { "model", model },
            { "choices", AJson::Array {
                AJson::Object {
                    { "index", int64_t(0) },
                    { "delta", AJson::Object {
                        { "role", "assistant" },
                        { "content", content },
                    }},
                    { "finish_reason", "stop" },
                }
            }},
        };
        return "data: " + AJson::toString(chunk).toStdString() + "\n\ndata: [DONE]\n\n";
    }

    // Helper: build a SSE response with two tool calls in a single chunk: first is a
    // proxy-intercepted tool (e.g. kuni_ask), second is a client-side tool (e.g. vscode_read_file).
    // finish_reason = "tool_calls".
    static std::string makeSseMixedToolCalls(
        const std::string& proxyToolName,
        const std::string& proxyToolArgs,
        const std::string& proxyToolCallId,
        const std::string& clientToolName,
        const std::string& clientToolArgs,
        const std::string& clientToolCallId,
        const std::string& model = "test-model")
    {
        AJson chunk = AJson::Object {
            { "id", "chatcmpl-test-mixed" },
            { "object", "chat.completion.chunk" },
            { "created", int64_t(0) },
            { "model", model },
            { "choices", AJson::Array {
                AJson::Object {
                    { "index", int64_t(0) },
                    { "delta", AJson::Object {
                        { "role", "assistant" },
                        { "content", "" },
                        { "tool_calls", AJson::Array {
                            AJson::Object {
                                { "index", int64_t(0) },
                                { "id", proxyToolCallId },
                                { "type", "function" },
                                { "function", AJson::Object {
                                    { "name", proxyToolName },
                                    { "arguments", proxyToolArgs },
                                }},
                            },
                            AJson::Object {
                                { "index", int64_t(1) },
                                { "id", clientToolCallId },
                                { "type", "function" },
                                { "function", AJson::Object {
                                    { "name", clientToolName },
                                    { "arguments", clientToolArgs },
                                }},
                            },
                        }},
                    }},
                    { "finish_reason", "tool_calls" },
                }
            }},
        };
        return "data: " + AJson::toString(chunk).toStdString() + "\n\ndata: [DONE]\n\n";
    }

    // Helper: build a SSE response that contains a tool_call chunk followed by [DONE]
    static std::string makeSseToolCall(
        const std::string& toolName,
        const std::string& toolArgs,
        const std::string& toolCallId = "call_test_001",
        const std::string& model = "test-model")
    {
        AJson chunk = AJson::Object {
            { "id", "chatcmpl-test-tc" },
            { "object", "chat.completion.chunk" },
            { "created", int64_t(0) },
            { "model", model },
            { "choices", AJson::Array {
                AJson::Object {
                    { "index", int64_t(0) },
                    { "delta", AJson::Object {
                        { "role", "assistant" },
                        { "content", "" },
                        { "tool_calls", AJson::Array {
                            AJson::Object {
                                { "index", int64_t(0) },
                                { "id", toolCallId },
                                { "type", "function" },
                                { "function", AJson::Object {
                                    { "name", toolName },
                                    { "arguments", toolArgs },
                                }},
                            }
                        }},
                    }},
                    { "finish_reason", "tool_calls" },
                }
            }},
        };
        return "data: " + AJson::toString(chunk).toStdString() + "\n\ndata: [DONE]\n\n";
    }
};
