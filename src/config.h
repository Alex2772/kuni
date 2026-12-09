#pragma once
#include <chrono>

#include "Endpoint.h"
#include "AUI/Common/ASignal.h"

// clang-format off
#define CONFIG_MODEL \
  X(AString, characterName, "Kuni", "general.character_name") \
  X(AString, characterNickname, "@kunii_chan", "general.character_nickname") \
  X(AString, papikName, "Alex2772", "general.papik_name") \
  X(std::int64_t, papikChatId, 625207005,"general.papik_chat_id") \
  X(std::int64_t, telegramApiId, 0,"general.telegram_api_id") \
  X(AString,telegramApiHash, "", "general.telegram_api_hash") \
  X(bool, telegramEnabled, true, "general.telegram_enabled") \
  X(AString, telegramDatabaseDirectory, "tdlib", "telegram.database_directory") \
  X(AString, telegramFilesDirectory, "", "telegram.files_directory") \
  X(bool, telegramUseTestDc, false, "telegram.use_test_dc") \
  X(bool, telegramInteractiveAuth, true, "telegram.interactive_auth") \
  X(std::chrono::seconds, telegramAuthTimeoutSecs, std::chrono::seconds(120), "telegram.auth_timeout_secs") \
  X(AString, telegramLanguageCode, "en", "telegram.language_code") \
  X(AString, telegramDeviceModel, "Desktop", "telegram.device_model") \
  X(AString, telegramProxyServer, "", "telegram.proxy.server") \
  X(int, telegramProxyPort, 1080, "telegram.proxy.port") \
  X(AString, telegramProxyType, "socks5", "telegram.proxy.type") \
  X(AString, telegramProxyUser, "", "telegram.proxy.username") \
  X(AString, telegramProxyPassword, "", "telegram.proxy.password") \
  X(EndpointAndModel, llm, (EndpointAndModel{.endpoint={"http://localhost:11434/v1/"},.model="deepseek-v4-flash"}), "general.llm") \
  X(EndpointAndModel, embedding, (EndpointAndModel{.endpoint={"http://localhost:11434/v1/"},.model="qwen3-embedding"}), "general.embedding") \
  X(::Config::LockdownMode, lockdown, ::Config::LockdownMode::PAPIK_ONLY, "general.lockdown") \
  X(bool, canWriteToANewPerson, false, "misc.can_write_to_a_new_person") \
  X(bool, wakeUpOnPinnedChat, false, "misc.wake_up_on_pinned_chat") \
  X(bool, randomlyGoSleep, true, "misc.randomly_go_sleep") \
  X(float, toolReminderProbability, 0.02f, "misc.tool_reminder_probability") \
  X(size_t, diaryTokenCountTrigger, 40000, "misc.diary_token_count_trigger") \
  X(size_t, diaryInjectionMaxLength, 0, "misc.diary_injection_max_length") \
  X(float, diaryPlagiarismThreshold, 0.97, "misc.diary_plagiarism_threshold") \
  X(float, diaryMinRelatedness, 0.80, "misc.diary_min_relatedness") \
  X(size_t, chatMaxHistoryLength, 2000, "misc.chat_max_history_length") \
  X(AOptional<float>, llmTemperature, 0.2, "misc.llm_temperature") \
  X(AOptional<float>, llmTopP, std::nullopt, "misc.llm_top_p") \
  X(AOptional<float>, llmTopK, std::nullopt, "misc.llm_top_k") \
  X(AOptional<float>, llmMinP, std::nullopt, "misc.llm_min_p") \
  X(AOptional<float>, llmPresencePenalty, std::nullopt, "misc.presence_penalty") \
  X(AOptional<float>, llmRepetitionPenalty, std::nullopt, "misc.repetition_penalty") \
  X(float, antiRepeatTriggerMax, 0.95, "misc.anti_repeat_trigger_max") \
  X(float, antiRepeatTriggerAvg, 0.85, "misc.anti_repeat_trigger_avg") \
  X(size_t, antiRepeatMaxHistory, 32, "misc.anti_repeat_max_history") \
  X(float, suggestIgnoreChance, 0.1f, "misc.suggest_ignore_chance") \
  X(std::chrono::seconds, requestTimeoutSecs, std::chrono::seconds(30), "misc.request_timeout_secs") \
  X(int, llmMaxOutputTokens, 8192, "misc.llm_max_output_tokens") \
  X(std::chrono::seconds, llmRetryInitialDelay, std::chrono::seconds(2), "misc.llm_retry_initial_delay") \
  X(std::chrono::seconds, llmRetryMaxDelay, std::chrono::seconds(32), "misc.llm_retry_max_delay") \
  X(size_t, llmRetryMaxAttempts, 5, "misc.llm_retry_max_attempts") \
  X(float, llmRetryMultiplier, 2.0f, "misc.llm_retry_multiplier") \
  X(size_t, videoMaxFrames, 16, "misc.video_max_frames") \
  X(size_t, videoMinStepMs, 1000, "misc.video_min_step_ms") \
  X(bool, remindUseAsk, true, "misc.remind_use_ask") \
  X(int, typingSimulationMinWpm, 120, "misc.typing_simulation_min_wpm") \
  X(int, typingSimulationMaxWpm, 150, "misc.typing_simulation_max_wpm") \
  X(bool, checkChatsOnStartup, true, "misc.check_chats_on_startup") \
  X(bool, acceptEditedMessages, true, "misc.accept_edited_messages") \
  X(std::chrono::seconds, editedMessageMaxAgeSecs, std::chrono::seconds(1800), "misc.edited_message_max_age_secs") \
  X(::Config::LockdownMode, chatNotificationFilter, ::Config::LockdownMode::NONE, "misc.chat_notification_filter") \
  X(bool, canJoinChats, false, "misc.can_join_chats") \
  X(bool, canLeaveChats, true, "misc.can_leave_chats") \
  X(size_t, workerCount, 1, "misc.worker_count") \
  X(bool, capabilityWebSearch, false, "capabilities.web_search.enabled") \
  X(AString, webSearchOllamaKey, "", "capabilities.web_search.ollama_bearer_key") \
  X(bool, capabilityVision, false, "capabilities.vision.enabled") \
  X(size_t, visionMaxContextMessages, 2, "capabilities.vision.max_context_messages") \
  X(int, visionMaxOutputTokens, 500, "capabilities.vision.max_output_tokens") \
  X(EndpointAndModel, llmImageToText, (EndpointAndModel{.endpoint={"http://localhost:11434/v1/"},.model="qwen3.5:9b"}), "capabilities.vision.llm_image_to_text") \
  X(EndpointAndModel, llmImageToTextCheap, (EndpointAndModel{.endpoint={"http://localhost:11434/v1/"},.model="ministral-3:8b"}), "capabilities.vision.llm_image_to_text_cheap") \
  X(bool, capabilityUseStickers, false, "capabilities.use_stickers.enabled") \
  X(bool, capabilityTakePhoto, false, "capabilities.take_photo.enabled") \
  X(Endpoint, sdEndpoint, (Endpoint{.baseUrl="http://localhost:7860/"}),"capabilities.take_photo.sd.endpoint") \
  X(AString, sdCheckpoint, "novaAnimeXL_ilV170.safetensors", "capabilities.take_photo.sd.checkpoint") \
  X(bool, capabilityHearing, false, "capabilities.hearing.enabled") \
  X(EndpointAndModel, llmAudioToText, (EndpointAndModel{.endpoint={"http://localhost:9000/v1/"},.model="base"}), "capabilities.hearing.llm_audio_to_text") \
  X(bool, capabilityRecordVoice, false, "capabilities.record_voice.enabled") \
  X(::Config::TTSBackend, recordVoiceBackend, ::Config::TTSBackend::ELEVENLABS, "capabilities.record_voice.backend") \
  X(AString, recordVoiceElevenLabsKey, "", "capabilities.record_voice.elevenlabs.key") \
  X(AString, recordVoiceElevenLabsVoice, "pPdl9cQBQq4p6mRkZy2Z", "capabilities.record_voice.elevenlabs.voice_id") \
  X(AString, recordVoiceOpenAIUrl, "https://api.openai.com/v1/", "capabilities.record_voice.openai.url") \
  X(AString, recordVoiceOpenAIKey, "", "capabilities.record_voice.openai.key") \
  X(AString, recordVoiceOpenAIModel, "tts-1", "capabilities.record_voice.openai.model") \
  X(AString, recordVoiceOpenAIVoice, "alloy", "capabilities.record_voice.openai.voice") \
  X(AString, recordVoiceOpenAIFormat, "mp3", "capabilities.record_voice.openai.response_format") \
  X(int, recordVoiceOpenAIPcmSampleRate, 24000, "capabilities.record_voice.openai.pcm_sample_rate") \
  X(bool, proxyEnabled, false, "capabilities.proxy.enabled") \
  X(AString, proxyBindAddress, "127.0.0.1", "capabilities.proxy.bind_address") \
  X(int, proxyPort, 10434, "capabilities.proxy.port") \
  X(AString, tuiMode, "auto", "misc.tui_mode") \
  X(bool, tuiShowReasoning, true, "misc.tui_show_reasoning") \
  X(bool, fileLogsEnabled, true, "misc.file_logs_enabled") \
  X(bool, proxyLogsEnabled, true, "misc.proxy_logs_enabled")

// clang-format on

struct Config {
    // these are technical constants that are not interesting for consumers
    static constexpr auto SLEEP_MAX_TIME = std::chrono::hours(6);

    enum class LockdownMode {
        NONE, // public
        CONTACTS_ONLY,
        PAPIK_ONLY,
    };

    enum class TTSBackend {
        ELEVENLABS,
        OPENAI,
    };

#define X(cppType, cppName, cppDefaultValue, tomlPath) cppType cppName = cppDefaultValue;
    CONFIG_MODEL
#undef X
};

extern emits<> gConfigUpdated;

const Config& config();
