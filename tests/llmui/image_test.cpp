//
// Created by alex2772 on 5/9/26.
//

#include "llmui/image.h"
#include "../common.h"
#include "IOpenAIChat.h"
#include "../OpenAIMock.h"
#include "AUI/Thread/AAsyncHolder.h"
#include "AUI/Thread/AEventLoop.h"
#include "AUI/IO/AFileOutputStream.h"
#include "AUI/IO/AFileInputStream.h"
#include "AUI/Image/png/PngImageLoader.h"
#include "util/await_synchronously.h"

#include <gmock/gmock.h>

using namespace testing;

// ---------------------------------------------------------------------------
// Helper: streaming response with plain text content
// ---------------------------------------------------------------------------
static AArc<IOpenAIChat::StreamingResponse> makeStreamingTextResponse(AString content) {
    IOpenAIChat::Message msg;
    msg.role = IOpenAIChat::Message::Role::ASSISTANT;
    msg.content = std::move(content);

    auto result = _new<IOpenAIChat::StreamingResponse>();
    result->response.raw = {
        .choices = {
            IOpenAIChat::Response::Choice{
                .index = 0,
                .message = std::move(msg),
                .finish_reason = "stop",
            },
        },
        .usage = { .prompt_tokens = 10, .completion_tokens = 5, .total_tokens = 15 },
    };
    result->completed.supplyValue();
    return result;
}

// ===========================================================================
// llmui::image – Unsupported media type (null image)
// ===========================================================================
TEST(LlmuiImageTest, UnsupportedMediaType) {
    auto openAI = _new<OpenAIMock>();
    // No chat calls expected — image loading fails first
    EXPECT_CALL(*openAI, chatStreaming(testing::_, testing::_)).Times(0);

    IOpenAIChat::Session ctx;
    auto result = util::await_synchronously(llmui::image(ctx, *openAI, "/nonexistent/path/to/image.jpg", "photo"));

    EXPECT_EQ(result, "<photo description>\nThis media type is not supported\n</photo>");
}

// ===========================================================================
// llmui::image – Cache hit returns cached content
// ===========================================================================
TEST(LlmuiImageTest, CacheHit) {
    auto openAI = _new<OpenAIMock>();
    EXPECT_CALL(*openAI, chatStreaming(testing::_, testing::_)).Times(0);

    // Create a dummy image file so image loading succeeds
    auto imagePath = TEST_DATA / "llmui_image_test_dummy.png";
    {
        AImage img({16, 16}, APixelFormat::RGB);
        PngImageLoader::save(AFileOutputStream{imagePath}, img);
    }

    // Create a cache entry
    static constexpr auto CACHED_CONTENT = "Cached response";
    APath cacheDir = APath("cache") / "images";
    cacheDir.makeDirs();
    APath cacheFile = cacheDir / "llmui_image_test_dummy.png.md";
    AFileOutputStream(cacheFile) << CACHED_CONTENT;

    IOpenAIChat::Session ctx;
    auto result = util::await_synchronously(llmui::image(ctx, *openAI, imagePath, "photo"));

    EXPECT_EQ(result, "<photo description>\n{}\n</photo>"_format(CACHED_CONTENT));

    // Cleanup
    imagePath.removeFile();
    cacheFile.removeFile();
}

// ===========================================================================
// llmui::image – Successful description via OpenAI
// ===========================================================================
TEST(LlmuiImageTest, SuccessWithContext) {
    auto openAI = _new<OpenAIMock>();

    // Prepare a dummy image
    auto imagePath = TEST_DATA / "llmui_image_test_dummy2.png";
    {
        AImage img({32, 32}, APixelFormat::RGB);
        PngImageLoader::save(AFileOutputStream{imagePath}, img);
    }

    EXPECT_CALL(*openAI, chatStreaming(testing::_, testing::_))
        .Times(1)
        .WillOnce(Return(makeStreamingTextResponse("A test image with a cute cat.")));

    IOpenAIChat::Session ctx = {
        { .role = IOpenAIChat::Message::Role::USER, .content = "This is context." },
    };
    auto result = util::await_synchronously(llmui::image(ctx, *openAI, imagePath, "photo"));

    EXPECT_EQ(result, "<photo description>\nA test image with a cute cat.\n</photo>");

    // Cleanup cache file created by the function
    APath cacheFile = APath("cache") / "images" / "llmui_image_test_dummy2.png.md";
    if (cacheFile.isRegularFileExists()) {
        cacheFile.removeFile();
    }
    imagePath.removeFile();
}

// ===========================================================================
// llmui::image – Custom XML tag
// ===========================================================================
TEST(LlmuiImageTest, CustomXmlTag) {
    auto openAI = _new<OpenAIMock>();

    auto imagePath = TEST_DATA / "llmui_image_test_dummy3.png";
    {
        AImage img({16, 16}, APixelFormat::RGB);
        PngImageLoader::save(AFileOutputStream{imagePath}, img);
    }

    EXPECT_CALL(*openAI, chatStreaming(testing::_, testing::_))
        .Times(1)
        .WillOnce(Return(makeStreamingTextResponse("A scenic view.")));

    IOpenAIChat::Session ctx;
    auto result = util::await_synchronously(llmui::image(ctx, *openAI, imagePath, "screenshot"));

    EXPECT_EQ(result, "<screenshot description>\nA scenic view.\n</screenshot>");

    APath cacheFile = APath("cache") / "images" / "llmui_image_test_dummy3.png.md";
    if (cacheFile.isRegularFileExists()) {
        cacheFile.removeFile();
    }
    imagePath.removeFile();
}

TEST(LlmuiImageTest, BoundsContextAndOutputWithoutForwardingPreviousImages) {
    auto& cfg = const_cast<Config&>(config());
    const auto previous = cfg;
    AUI_DEFER { cfg = previous; };
    cfg.visionMaxContextMessages = 2;
    cfg.visionMaxOutputTokens = 123;
    auto openAI = _new<OpenAIMock>();
    const auto path = TEST_DATA / "vision_context_limits.png";
    const auto cache = APath("cache") / "images" / "vision_context_limits.png.md";
    AImage image({ 16, 16 }, APixelFormat::RGB);
    PngImageLoader::save(AFileOutputStream { path }, image);
    AUI_DEFER {
        path.removeFile();
        if (cache.isRegularFileExists())
            cache.removeFile();
    };
    IOpenAIChat::Session context {
        { .role = IOpenAIChat::Message::Role::USER, .content = "old message to omit" },
        { .role = IOpenAIChat::Message::Role::USER, .content = "previous photo <kuni_embedding>old-base64</kuni_embedding> caption" },
        { .role = IOpenAIChat::Message::Role::USER, .content = "recent question" },
    };
    EXPECT_CALL(*openAI, chatStreaming(testing::_, testing::_)).WillOnce([](auto params, auto messages) {
        EXPECT_EQ(params.maxOutputTokens, 123);
        const auto& content = messages.first().content;
        EXPECT_FALSE(content.contains("old message to omit"));
        EXPECT_FALSE(content.contains("old-base64"));
        EXPECT_TRUE(content.contains("previous photo [image] caption"));
        EXPECT_TRUE(content.contains("recent question"));
        EXPECT_TRUE(content.contains("data:image/jpg;base64,"));
        return makeStreamingTextResponse("limited description");
    });
    EXPECT_TRUE(
        util::await_synchronously(llmui::image(context, *openAI, path, "photo")).contains("limited description"));
}

TEST(LlmuiImageTest, WhitespaceOnlyDescriptionsStopAfterThreeAttempts) {
    auto openAI = _new<OpenAIMock>();
    const auto path = TEST_DATA / "vision_empty_output.png";
    const auto cache = APath("cache") / "images" / "vision_empty_output.png.md";
    AImage image({ 16, 16 }, APixelFormat::RGB);
    PngImageLoader::save(AFileOutputStream { path }, image);
    AUI_DEFER {
        path.removeFile();
        if (cache.isRegularFileExists())
            cache.removeFile();
    };
    EXPECT_CALL(*openAI, chatStreaming(testing::_, testing::_)).Times(3).WillRepeatedly([](auto, auto) {
        return makeStreamingTextResponse(" \n\t\r");
    });
    EXPECT_EQ(
        util::await_synchronously(llmui::image({}, *openAI, path, "photo")),
        "<photo description>\nThis media type is not supported\n</photo>");
    EXPECT_FALSE(cache.isRegularFileExists());
}
