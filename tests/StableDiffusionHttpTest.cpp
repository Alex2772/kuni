#include "StableDiffusionClientImpl.h"
#include "AUI/Util/kAUI.h"
#include "util/await_synchronously.h"
#include <gtest/gtest.h>
#include <httplib.h>
#include <thread>

namespace {
void expectSdError(int status, std::string body, AStringView expected) {
    httplib::Server server;
    server.Post("/sdapi/v1/txt2img", [=](const auto&, auto& response) {
        response.status = status;
        response.set_content(body, "application/json");
    });
    const auto port = server.bind_to_any_port("127.0.0.1");
    ASSERT_GT(port, 0);
    std::thread thread([&] { server.listen_after_bind(); });
    AUI_DEFER {
        server.stop();
        thread.join();
    };
    server.wait_until_ready();
    StableDiffusionClientImpl client;
    client.endpoint.baseUrl = "http://127.0.0.1:{}/"_format(port);
    try {
        util::await_synchronously(client.txt2img({}));
        FAIL() << "Expected the server error to reach the caller";
    } catch (const AException& e) {
        EXPECT_TRUE(e.getMessage().contains(expected)) << e.getMessage();
    }
}
}   // namespace

TEST(StableDiffusionHttp, PreservesErrorStatusAndBody) {
    expectSdError(503, R"({"error":"checkpoint missing"})", "HTTP 503: {\"error\":\"checkpoint missing\"}");
}

TEST(StableDiffusionHttp, RejectsSuccessfulResponseWithoutImages) {
    expectSdError(200, R"({"error":"model failed"})", "no images array");
}
