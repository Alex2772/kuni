#include "ConfigEnvironment.h"

#include <cmath>
#include <limits>

void applyEnvironment(Config& config, const util::Environment& environment) {
    const auto text = [&](std::string_view name, AString& target) {
        if (auto value = environment.get(name))
            target = *value;
    };
    const auto flag = [&](std::string_view name, bool& target) {
        if (environment.get(name))
            target = environment.enabled(name);
    };
    const auto endpoint = [&](std::string_view prefix, EndpointAndModel& target) {
        text(std::string(prefix) + "_URL", target.endpoint.baseUrl);
        text(std::string(prefix) + "_KEY", target.endpoint.bearerKey);
        text(std::string(prefix) + "_MODEL", target.model);
        text(std::string(prefix) + "_API_FORMAT", target.endpoint.apiFormat);
        text(std::string(prefix) + "_ANTHROPIC_VERSION", target.endpoint.anthropicVersion);
    };
    text("KUNI_TELEGRAM_API_HASH", config.telegramApiHash);
    if (auto value = environment.integer<int64_t>("KUNI_TELEGRAM_API_ID"))
        config.telegramApiId = *value;
    if (auto value = environment.integer<int64_t>("KUNI_OWNER_CHAT_ID"))
        config.papikChatId = *value;
    flag("KUNI_TELEGRAM_ENABLED", config.telegramEnabled);
    flag("KUNI_TELEGRAM_INTERACTIVE_AUTH", config.telegramInteractiveAuth);
    flag("KUNI_TELEGRAM_USE_TEST_DC", config.telegramUseTestDc);
    text("KUNI_TELEGRAM_DATABASE_DIRECTORY", config.telegramDatabaseDirectory);
    text("KUNI_TELEGRAM_FILES_DIRECTORY", config.telegramFilesDirectory);
    text("KUNI_TELEGRAM_PROXY_SERVER", config.telegramProxyServer);
    text("KUNI_TELEGRAM_PROXY_USER", config.telegramProxyUser);
    text("KUNI_TELEGRAM_PROXY_PASSWORD", config.telegramProxyPassword);
    endpoint("KUNI_LLM", config.llm);
    endpoint("KUNI_EMBEDDING", config.embedding);
    endpoint("KUNI_VISION", config.llmImageToText);
    endpoint("KUNI_AUDIO", config.llmAudioToText);
    text("KUNI_SD_URL", config.sdEndpoint.baseUrl);
    text("KUNI_SD_KEY", config.sdEndpoint.bearerKey);
    text("KUNI_WEB_KEY", config.webSearchOllamaKey);
    text("KUNI_TTS_KEY", config.recordVoiceOpenAIKey);
    text("KUNI_ELEVENLABS_KEY", config.recordVoiceElevenLabsKey);
    flag("KUNI_FILE_LOGS_ENABLED", config.fileLogsEnabled);
    flag("KUNI_PROXY_LOGS_ENABLED", config.proxyLogsEnabled);
}

void validateConfig(const Config& config, bool requireTelegramCredentials) {
    if (requireTelegramCredentials && config.telegramEnabled &&
        (config.telegramApiId <= 0 || config.telegramApiId > std::numeric_limits<int32_t>::max() ||
         config.telegramApiHash.empty()))
        throw AException("Configure a positive Telegram API ID and API hash (TOML or KUNI_TELEGRAM_API_ID/HASH)");
    if (config.telegramDatabaseDirectory.empty())
        throw AException("telegram.database_directory must not be empty");
    if (config.telegramAuthTimeoutSecs.count() < 1 || config.telegramAuthTimeoutSecs.count() > 3600)
        throw AException("telegram.auth_timeout_secs must be between 1 and 3600");
    if (config.telegramProxyPort < 1 || config.telegramProxyPort > 65535 ||
        (config.telegramProxyType != "socks5" && config.telegramProxyType != "http"))
        throw AException("Telegram proxy requires a port in 1..65535 and type socks5 or http");
    if (config.proxyPort < 1 || config.proxyPort > 65535 || config.proxyBindAddress.empty())
        throw AException("Proxy bind address must not be empty and port must be in 1..65535");
    if (config.tuiMode != "auto" && config.tuiMode != "plain" && config.tuiMode != "color")
        throw AException("misc.tui_mode must be auto, plain, or color");
    if (config.requestTimeoutSecs.count() < 1 || config.requestTimeoutSecs.count() > 3600 ||
        config.llmRetryInitialDelay.count() < 0 || config.llmRetryMaxDelay.count() < 0 ||
        config.llmRetryMaxAttempts < 1 || config.llmRetryMaxAttempts > 20 ||
        !std::isfinite(config.llmRetryMultiplier) || config.llmRetryMultiplier < 1.f)
        throw AException("Request timeout must be 1..3600, retry attempts 1..20, delays nonnegative and multiplier finite >= 1");
    if (config.llmMaxOutputTokens <= 0 || config.visionMaxOutputTokens <= 0 ||
        config.editedMessageMaxAgeSecs.count() < 0 || config.workerCount < 1 || config.workerCount > 64)
        throw AException("Output tokens and worker count must be positive, worker count <= 64 and edited message age nonnegative");
    if (!std::isfinite(config.suggestIgnoreChance) || config.suggestIgnoreChance < 0 || config.suggestIgnoreChance > .98f)
        throw AException("misc.suggest_ignore_chance must be finite and between 0 and 0.98");
    for (const auto* endpoint : { &config.llm.endpoint, &config.embedding.endpoint, &config.llmImageToText.endpoint,
                                 &config.llmImageToTextCheap.endpoint, &config.llmAudioToText.endpoint, &config.sdEndpoint }) {
        if (endpoint->apiFormat != "openai_chat" && endpoint->apiFormat != "anthropic_messages")
            throw AException("Endpoint api_format must be openai_chat or anthropic_messages");
        if (endpoint->baseUrl.empty() ||
            (!endpoint->baseUrl.startsWith("https://") && !endpoint->baseUrl.startsWith("http://")))
            throw AException("Endpoint baseUrl must use http:// or https://");
        for (const auto* header : { &endpoint->bearerKey, &endpoint->anthropicVersion })
            if (header->contains('\r') || header->contains('\n'))
                throw AException("Endpoint headers must not contain line breaks");
    }
}
