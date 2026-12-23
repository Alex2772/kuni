#include "config.h"

#include <toml.hpp>
#include <fstream>
#include <iterator>
#include <sstream>
#include <stdexcept>

#include "AUI/IO/APath.h"
#include "AUI/Logging/ALogger.h"
#include "util/FileWatcher.h"
#include "AUI/Platform/unix/UnixIoThread.h"
#include "AUI/Util/kAUI.h"

TOML11_DEFINE_CONVERSION_NON_INTRUSIVE(Endpoint, baseUrl, bearerKey)
TOML11_DEFINE_CONVERSION_NON_INTRUSIVE(EndpointAndModel, endpoint, model)

template <>
struct toml::from<AString> {
    static AString from_toml(const toml::value& v) { return v.as_string(); }
};

template <>
struct toml::into<AString> {
    template <typename T>
    static toml::basic_value<T> into_toml(const AString& str) {
        return str.toStdString();
    }
};

template <typename T>
struct toml::from<AOptional<T>> {
    static AOptional<T> from_toml(const toml::value& v) {
        if (v.is_string()) {
            if (v.as_string() == "none") {
                return std::nullopt;
            }
        }
        return toml::get<T>(v);
    }
};

template <typename T>
struct toml::into<AOptional<T>> {
    template <typename V>
    static toml::basic_value<V> into_toml(const AOptional<T>& v) {
        if (!v) {
            return "none";
        }
        return *v;
    }
};

template <>
struct toml::from<Config::LockdownMode> {
    static Config::LockdownMode from_toml(const toml::value& v) {
        const auto& str = v.as_string();
        if (str == "none")
            return Config::LockdownMode::NONE;
        if (str == "contacts_only")
            return Config::LockdownMode::CONTACTS_ONLY;
        if (str == "papik_only")
            return Config::LockdownMode::PAPIK_ONLY;
        throw AException("Invalid lockdown mode: {}"_format(toml::format(v)));
    }
};

template <>
struct toml::into<Config::LockdownMode> {
    template <typename T>
    static toml::basic_value<T> into_toml(Config::LockdownMode mode) {
        switch (mode) {
            case Config::LockdownMode::NONE:
                return "none";
            case Config::LockdownMode::CONTACTS_ONLY:
                return "contacts_only";
            case Config::LockdownMode::PAPIK_ONLY:
                return "papik_only";
        }
        throw AException("bad");
    }
};

template <>
struct toml::from<Config::TTSBackend> {
    static Config::TTSBackend from_toml(const toml::value& v) {
        const auto& str = v.as_string();
        if (str == "elevenlabs")
            return Config::TTSBackend::ELEVENLABS;
        if (str == "openai")
            return Config::TTSBackend::OPENAI;
        throw AException("Invalid TTS backend: {}"_format(toml::format(v)));
    }
};

template <>
struct toml::into<Config::TTSBackend> {
    template <typename T>
    static toml::basic_value<T> into_toml(Config::TTSBackend backend) {
        switch (backend) {
            case Config::TTSBackend::ELEVENLABS:
                return "elevenlabs";
            case Config::TTSBackend::OPENAI:
                return "openai";
        }
        throw AException("bad");
    }
};

// Comments are set separately in config::get(), after toml is parsed.
static const std::unordered_map<AStringView, AStringView> CONFIG_COMMENTS = {
    {
      "general.character_name",
      "Used by system and other prompts, defines character name.\n"
      "\n"
      "Character's phylosophy and appearance can be adjusted in character_base.md and\n"
      "character_appearance.md, respectively.",
    },
    { "general.character_nickname", "Character nickname in Telegram." },
    { "general.papik_name",
      "Used by system and other prompts, defines instance owner name.\n"
      "Should match with papik_chat_id account name." },
    {
      "general.papik_chat_id",
      "User id of the instance owner.\n"
      "Kuni's kernel gives several benefits to the \"instance owner user\":\n"
      "- Kuni can't ban instance owner\n"
      "- Messages from instance owner are prioritized (processed ASAP)\n"
      "- A message from instance owner wakes up Kuni if she sleeps\n"
      "\n"
      "Your user id can be obtained by @getmyid_bot, @raw_data_bot or @userinfobot.",
    },
    {
      "general.telegram_api_id",
      "tdlib API key, see\n"
      "https://core.telegram.org/api/obtaining_api_id\n"
      "Если ты русский и получаешь ошибку ERROR, смотри\n"
      "https://habr.com/ru/articles/923168/",
    },
    {
      "general.telegram_enabled",
      "Whether to enable the Telegram bot. If set to false, Kuni will run in standalone mode\n"
      "(useful if you only want to use the proxy server without a Telegram account).",
    },
    {
      "general.telegram_api_hash",
      "tdlib API hash, acquired on the same page as telegram_api_id.",
    },
    {
      "general.llm",
      "Main LLM endpoint. Can be text-only.\n"
      "\n"
      "- local ollama instance: \"http://localhost:11434/v1/\",\n"
      "- openrouter: \"https://openrouter.ai/api/v1/\",\n"
      "- specify bearerKey for 3rdparty services,\n"
      "\n"
      "Generally, deepseek-v4-flash is cheap and fine enough. Local models sub 26b are stupid.",
    },
    {
      "general.llm_diary",
      "LLM endpoint used for diary lookups. Can be text-only.\n"
      "Generally, local/cheap models are fine enough.",
    },
    {
      "general.embedding",
      "Embeddings endpoint. Used for RAG. A local qwen3-embedding is good enough.\n"
      "You should specify an **embedding** model specifically.",
    },
    {
      "general.lockdown",
      "Whether other users can access Kuni.\n"
      "Restricted users will be ignored.\n"
      "LLM will see allowed chats only.\n"
      "\n"
      "- \"none\" Kuni will be publicly available (everyone can access her)\n"
      "- \"contacts_only\" only Kuni's contacts can access her\n"
      "- \"papik_only\" papik_chat_id is the only one who can access her",
    },
    {
      "capabilities.take_photo.enabled",
      "Whether Kuni can generate new photos. Requires `vision` capability.",
    },
    {
      "capabilities.take_photo.sd.endpoint",
      "Address to stable-diffusion deployment (from docker-compose.yml)",
    },
    {
      "capabilities.take_photo.sd.checkpoint",
      "Stable diffusion checkpoint. https://civitai.com/models/376130/nova-anime-xl",
    },
    {
      "capabilities.web_search.enabled",
      "Whether Kuni can use web search.",
    },
    {
      "capabilities.vision.enabled",
      "Whether Kuni can see images/stickers. You should use a vision-capable LLM here.\n"
      "Images/stickers are transcribed to text via LLM and passed to main LLM. Transcriptions are cached.",
    },
    {
      "misc.can_write_to_a_new_person",
      "Allows Kuni to text a completely new person Kuni didn't have a prior dialog with.\n"
      "This defaults to false to avoid using Kuni as spam bot.",
    },
    {
      "capabilities.use_stickers.enabled",
      "Allows Kuni to save and send stickers. Requires `vision` capability.",
    },
    {
      "capabilities.hearing.enabled",
      "Whether Kuni can listen to voice messages if telegram premium is not available.",
    },
    {
      "misc.wake_up_on_pinned_chat",
      "If true, the pinned chats will wake up Kuni as soon as a message receives. If set to false, only the\n"
      "PAPIK_CHAT_ID will be able to do so.\n"
      "\n"
      "The instance owner (also known as PAPIK) can pin chats from Kuni's Telegram account with his friends so Kuni's\n"
      "tokens preservation mechanisms (sleep) are not applied to them.",
    },
    {
      "misc.randomly_go_sleep_chance",
      "If greater than zero, Kuni will randomly go to sleep after some time of inactivity to save LLM tokens.\n"
      "While sleeping, Kuni won't respond to messages (except from papik_chat_id).\n",
    },
    {
      "misc.tool_reminder_probability",
      "Probability (0.0-1.0) that Kuni will be reminded about available tools in a given message.\n"
      "Helps prevent Kuni from forgetting she has tools like record audio or photo generation.",
    },
    {
      "misc.diary_token_count_trigger",
      "When the conversation context exceeds this token count, Kuni dumps her memory to the diary\n"
      "and restarts with a clean context. Keeps context window usage under control.\n"
      "Requires context window >= this value + some headroom.",
    },
    {
      "misc.diary_injection_max_entries",
      "How many diary entry cards are injected into the context when a new message arrives\n"
      "(\"what she suddenly remembers\"). Default is 0 - the injection is off: in two A/B rounds on\n"
      "replayed production turns no injected trigger beat no injection; with the entry cards the model\n"
      "made about 38% fewer tool calls per turn, and only about 3% of the entry cards helped the reply.\n"
      "Each card is prepended to the last message of the context (never to the system prompt) and\n"
      "carries the entry id, the relatedness, the entry's first line, up to\n"
      "diary_injection_max_chars of the body and an entry_read pointer. A card lives exactly one\n"
      "turn: the worker removes it from the context before the next injection and before the\n"
      "context is dumped to the diary.",
    },
    {
      "misc.diary_injection_min_relatedness",
      "Minimum relatedness for a diary entry to be injected by the mandatory diary injection. Unlike\n"
      "diary_min_relatedness this is the embedding similarity alone (0.5 = unrelated, 1.0 = the same text),\n"
      "without the keyword boost. Measured 2026-12-10 with qwen3-embedding:0.6b: the entries that answer a\n"
      "short question sit at 0.70-0.75, so 0.8 leaves such a question without a single card, while a bare\n"
      "\"привет\" scores 0.835. The value does not tell a relevant memory from an irrelevant one; it only keeps\n"
      "out the cards for messages far away from the diary's topics. The same bar decides which digests\n"
      "entry_search lists: they are ranked by the embedding alone.",
    },
    {
      "misc.diary_injection_cooldown",
      "The same diary entry is not injected again within this many injections.",
    },
    {
      "misc.diary_injection_max_chars",
      "Body excerpt length (in UTF-8 bytes) per injected diary card.",
    },
    {
      "misc.diary_injection_names",
      "When on (the default), a page whose title or alias the incoming message names - whole words,\n"
      "case-insensitively, Cyrillic included - is injected as a compact <diary_page> card (the beginning of\n"
      "the note and a page_read pointer), at most two pages, in order of first occurrence, before the diary\n"
      "entry cards. Set it to false to turn the trigger off. The card is not a <page> block, so it never\n"
      "counts as an already opened page. A name standing in a tag attribute (a sender name) or inside a\n"
      "<system_reminder> block never triggers. With diary_injection_max_entries = 0 (the default) only page\n"
      "cards are built and no embedding request is made.",
    },
    {
      "misc.diary_injection_name_chars",
      "Page card excerpt length (in characters) for diary_injection_names: the beginning of the page's\n"
      "note, cut to this many Unicode characters - the same codepoint-budgeted formatter the chat-open\n"
      "page injection uses. The page cards are additive to the diary_injection_max_chars budget and\n"
      "bounded by 2 x (diary_injection_name_chars + a fixed per-card overhead).",
    },
    {
      "misc.diary_injection_reasoning",
      "When on, the first assistant message with a non-empty reasoning of the PREVIOUS turn - strictly\n"
      "between the previous user message and the incoming one - is embedded, and the most related diary\n"
      "entry rides along as one extra card, before the message-probe cards, when its relatedness reaches\n"
      "diary_injection_reasoning_min_relatedness. Off by default. Measured on production logs: the\n"
      "previous turn's reasoning clearly helps on 46% of the turns where memory was needed. The reasoning\n"
      "is never mixed into the message probe's query: it is the model's own train of thought, not what\n"
      "was said. An entry the message probe already selected is not repeated by the reasoning probe.",
    },
    {
      "misc.diary_injection_reasoning_min_relatedness",
      "Minimum relatedness for the reasoning probe of the mandatory diary injection - the same relatedness\n"
      "unit as diary_injection_min_relatedness.",
    },
    {
      "misc.diary_injection_max_age_days",
      "When not 0, an entry card of the mandatory diary injection (the message probe and the reasoning\n"
      "probe; page cards are unaffected) is built only for an entry whose age is at most this many days.\n"
      "The entry's date is the one its note name carries (the YYYY-MM-DD HH-MM-SS prefix, else the numeric\n"
      "id as unix seconds); an entry dated in the future passes, an entry whose date cannot be determined\n"
      "is left out. 0 (the default) means no limit. A filtered candidate is skipped, not a stop: a younger\n"
      "lower-ranked entry can take its place.",
    },
    {
      "misc.diary_injection_short_aliases",
      "When on (the default), a page whose title or alias of 3-4 characters (codepoints) the incoming message\n"
      "names - whole words, case-insensitively, Cyrillic included - is injected as a <diary_page> card too,\n"
      "but only when the page also ranks inside the diary_injection_short_alias_top_k closest pages to the\n"
      "message by the embedding similarity. A short ordinary word matched alone is wrong about 40% of the\n"
      "time (measured on 300 real turns: 12 of 31 alias turns read the word in its ordinary meaning); the\n"
      "ranking gate is what separates a nickname reading from an ordinary-word one, and with the gate the\n"
      "measured precision was 1.00 at k = 10 (17 of 17 pairs) and the recall 36% of the genuine nickname\n"
      "mentions. Names shorter than 3 characters never match. It costs one embedding request on about 10% of\n"
      "the turns (the turns that carry a short name) and a one-time background warm-up of the page vectors.\n"
      "With the flag off no embedding request is made and no page vector is written (byte-identical\n"
      "behaviour). The ranking needs the vector of every page of the vault (stored in the embedding sidecar,\n"
      "invalidated when the page is edited); a turn never waits for the whole set: while the page vectors are\n"
      "warming up in the background, the confirmation is skipped for the turn.",
    },
    {
      "misc.diary_injection_short_alias_top_k",
      "How close a page must rank to the incoming message (by the embedding similarity against every page of the\n"
      "vault) for its 3-4 character alias to inject the page card - see diary_injection_short_aliases. Measured\n"
      "2026-12 on 300 real turns: precision 1.00 at k = 10 (17 of 17 pairs), recall 36% of the genuine nickname\n"
      "mentions.",
    },
    {
      "misc.diary_injection_semantic_pages",
      "When on (the default), a strong topical match by cosine similarity can inject a page without\n"
      "mentioning its name. For weaker matches the pages named in working memory are ranked using a second\n"
      "embedding about the character's own life. Topical matches must also rank among the first 40 pages.\n"
      "For broad questions, a cached semantic intent check distinguishes the character from other people\n"
      "before permitting a weaker current-page match.\n"
      "At most two cards, after the name triggers, through the same cooldown and opened-page guards.\n"
      "Warm page vectors are required.",
    },
    {
      "misc.page_injection_max_chars",
      "Budget (in characters) for the pages injected when a chat is opened: the page of the chat itself, the pages\n"
      "of up to 3 distinct senders (in groups), and pages matched by name. Each note is truncated to the remaining\n"
      "budget. 0 disables the injection (the spoofing warning is still shown).",
    },
    {
      "misc.linkify_page_aliases",
      "Code-added links wrap exact page titles only. True also wraps unambiguous page aliases\n"
      "as [[<title>|<alias>]] — in the save path, the digest builder and kuni diary-linkify.",
    },
    {
      "misc.diary_plagiarism_threshold",
      "Cosine similarity threshold (0.0-1.0) above which a new diary entry is considered a duplicate\n"
      "of an existing one and will not be saved. Prevents redundant diary entries.",
    },
    {
      "misc.diary_min_relatedness",
      "Minimum cosine similarity (0.0-1.0) for a diary entry to be injected into context.\n"
      "Higher values = only very relevant memories are recalled.",
    },
    {
      "misc.diary_lexical_weight",
      "Weight (0.0-1.0+) of lexical keyword overlap when scoring diary search results for\n"
      "text-based queries (Diary::query(AString, ...)). Blended with embedding similarity so that\n"
      "entries literally mentioning the query's keywords/names rank higher, reducing unrelated\n"
      "results that happen to have a close embedding.",
    },
    {
      "misc.grep_colines_cap",
      "Cap on the co-occurrence bonus of entry_grep: at most this many lines per note count as lines that\n"
      "carry every matched term of the query. 0 (or a negative value) counts every such line, as before -\n"
      "a positive value saturates the bonus the way BM25 saturates the term frequency, so a digest that\n"
      "mentions a name on fifty lines stops outranking the entry that states a fact once.",
    },
    {
      "misc.grep_truncation_hint",
      "When true, a truncated entry_grep result (shown smaller than notes_matched) ends with one extra line:\n"
      "how many of the matching notes are shown and that titles_by_day=true lists every matching entry as a\n"
      "dated index, one line each. Off by default: the result ends with the usual footer and nothing else.",
    },
    {
      "misc.tools_dedup",
      "When on (the default), the diary tools do not repeat what the conversation context already holds: a\n"
      "reader (entry_read, page_read, digest_read) called for a note whose complete content an earlier read\n"
      "already put into the context answers with a one-line reference instead of the content, an identical\n"
      "repeat of a marked tool call (the diary readers and searches) is answered by a stub naming the tool,\n"
      "and a hit card of an already opened note in entry_grep or entry_search shrinks to its heading and one\n"
      "reference line (the dated index is untouched) - hundreds of tokens saved a turn. Set it to false and\n"
      "every tool output stays byte-identical to the ungated one.",
    },
    {
      "misc.search_inflection",
      "Exact-text search matches a term as it is spelled and (on by default) also its inflected forms in\n"
      "entry_grep and in the passages of entry_search: a letters-only term of at least 5 codepoints (in any\n"
      "script) also matches its stems - the term without its last 1 or 2 codepoints, at least 4 remaining -\n"
      "as the beginning of a longer word (\"картотека\" finds \"картотеку\"). Terms shorter than 5 codepoints and\n"
      "terms carrying a digit or a separator never get stems; the exact spelling keeps matching either way.\n"
      "The lexical boost of Diary::query matches the inflected forms of the query's words too. Measured: with\n"
      "the inflection the four carriers of a reference fact sit at ranks 1, 2, 9 and 16 of the search results\n"
      "where one of them was first; it costs about 0.1 s per call. Set it to false to match the exact spelling\n"
      "only.",
    },
    {
      "misc.search_card_lines",
      "How many lines at most the passage of an entry_search card of the main list shows (a page's\n"
      "attached-entries tail always shows one). A value below 1 means the default of 3.",
    },
    {
      "misc.search_card_chars",
      "The passage of an entry_search card of the main list is cut to about this many codepoints before the\n"
      "bolding, so ** never dangles (a page's attached-entries tail is cut to 200). A value below 1 means the\n"
      "default of 400.",
    },
    {
      "misc.search_page_head_chars",
      "How a page named by an entry_search query is shown. 0 (the default) shows the page's whole note as the\n"
      "head block, as before. A value of 1 or more shows the page as a compact card instead: the heading, its\n"
      "aliases and the passage of the page's lines around the query's words, cut at this many codepoints, then\n"
      "an (open with #page_read) hint.",
    },
    {
      "misc.search_page_tail_cards",
      "How many of a page's remaining attached entries an entry_search result lists after its main cards (best\n"
      "first; the newest-first list is page_read's). A negative value means the default of 10; 0 lists no tail\n"
      "cards for that page.",
    },
    {
      "misc.chat_max_history_length",
      "Maximum number of characters loaded per chat loaded.\n"
      "Older messages beyond this limit are omitted.",
    },
    {
      "misc.llm_temperature",
      "LLM sampling temperature. Higher = more creative/random, lower = more deterministic.\n"
      "\"none\" to use the model's default.",
    },
    {
      "misc.llm_top_p",
      "LLM nucleus sampling (top-p). Limits token selection to the top cumulative probability mass.\n"
      "\"none\" to use the model's default.",
    },
    {
      "misc.llm_top_k",
      "LLM top-k sampling. Limits token selection to the k most likely tokens.\n"
      "\"none\" to use the model's default.",
    },
    {
      "misc.llm_min_p",
      "LLM min-p sampling. Filters tokens below a minimum probability relative to the top token.\n"
      "\"none\" to use the model's default.",
    },
    {
      "misc.presence_penalty",
      "LLM presence penalty. Positive values discourage the model from repeating topics already mentioned.\n"
      "\"none\" to use the model's default.",
    },
    {
      "misc.repetition_penalty",
      "LLM repetition penalty. Values > 1.0 penalize repeated tokens.\n"
      "\"none\" to use the model's default.",
    },
    {
      "misc.anti_repeat_trigger_max",
      "Maximum cosine similarity threshold for the anti-repeat mechanism.\n"
      "If the new response is too similar to a recent one (above this threshold), it is regenerated.",
    },
    {
      "misc.anti_repeat_trigger_avg",
      "Average cosine similarity threshold for the anti-repeat mechanism.\n"
      "Works together with anti_repeat_trigger_max to detect repetitive responses.",
    },
    {
      "misc.anti_repeat_max_history",
      "Number of recent responses kept in history for the anti-repeat similarity check.",
    },
    {
      "misc.request_timeout_secs",
      "HTTP request timeout (in seconds) for all outgoing requests made by Kuni's kernel\n"
      "(LLM, embedding, TTS, stable diffusion, transcription, etc).\n"
      "Increase this if your LLM backend is slow to respond (e.g. big local models on weak hardware).",
    },
    {
      "misc.video_max_frames",
      "Maximum number of frames sampled from a video/GIF/video-sticker for captioning.\n"
      "Frames are spread evenly across the video duration. Higher values give the LLM more context\n"
      "about the video but cost more tokens/time to caption.",
    },
    {
      "misc.video_min_step_ms",
      "Minimum interval (in milliseconds) between two sampled video frames.\n"
      "Prevents oversampling short videos - effectively caps frame count so consecutive frames are\n"
      "never closer together than this value, regardless of video_max_frames.",
    },
    {
      "capabilities.web_search.ollama_bearer_key",
      "Bearer key for the Ollama web search integration.\n"
      "Ollama provides a free web search API key. Leave empty to disable web search via Ollama.",
    },
    {
      "capabilities.vision.llm_image_to_text",
      "LLM endpoint and model used to transcribe images/stickers to text.\n"
      "Should be a vision-capable model. Transcriptions are cached to save tokens.",
    },
    {
      "capabilities.vision.llm_image_to_text_cheap",
      "LLM endpoint and model used to transcribe videos to text.\n"
      "Same as llm_image_to_text but provides faster responses at the cost of less accuracy.\n"
      "Should be a vision-capable model. Transcriptions are cached to save tokens.",
    },
    {
      "capabilities.hearing.llm_audio_to_text",
      "LLM endpoint and model used to transcribe voice messages to text.\n"
      "Used when Telegram Premium (native transcription) is not available.",
    },
    {
      "capabilities.record_voice.enabled",
      "Whether Kuni can send voice messages (text-to-speech).\n"
      "Requires configuring a TTS backend (elevenlabs or openai).",
    },
    {
      "capabilities.record_voice.backend",
      "TTS backend to use for voice message generation.\n"
      "- \"elevenlabs\" — ElevenLabs API (high quality, requires key)\n"
      "- \"openai\" — OpenAI TTS API (requires key)/local OpenAI-compatible TTS service",
    },
    {
      "capabilities.record_voice.elevenlabs.key",
      "ElevenLabs API key for TTS. Required when backend is \"elevenlabs\".\n"
      "Get your key at https://elevenlabs.io/",
    },
    {
      "capabilities.record_voice.elevenlabs.voice_id",
      "ElevenLabs voice ID to use for TTS. Find voice IDs in your ElevenLabs account.",
    },
    {
      "capabilities.record_voice.openai.url",
      "OpenAI-compatible TTS API base URL. Can point to a self-hosted TTS service.",
    },
    {
      "capabilities.record_voice.openai.key",
      "API key for the OpenAI TTS endpoint. Required when backend is a non-local service.",
    },
    {
      "capabilities.record_voice.openai.model",
      "OpenAI TTS model name, e.g. \"tts-1\" or \"tts-1-hd\".",
    },
    {
      "capabilities.record_voice.openai.voice",
      "OpenAI TTS voice name, e.g. \"alloy\", \"echo\", \"fable\", \"onyx\", \"nova\", \"shimmer\".",
    },
    {
      "capabilities.record_voice.openai.response_format",
      "TTS audio format requested from the provider. \"mp3\" for standard OpenAI TTS.\n"
      "Some OpenAI-compatible providers (e.g. Gemini via OpenRouter/RouterAI) only return raw\n"
      "PCM; set this to \"pcm\" to transcode it to OGG/Opus (requires ffmpeg).",
    },
    {
      "capabilities.record_voice.openai.pcm_sample_rate",
      "Sample rate (Hz) of the raw PCM stream when response_format = \"pcm\". Gemini via RouterAI uses 24000.",
    },
    {
      "capabilities.proxy.enabled",
      "Whether to enable the built-in OpenAI-compatible proxy server.\n"
      "When enabled, Kuni exposes an API endpoint that forwards requests through her LLM,\n"
      "allowing external tools (e.g. VS Code Copilot) to use Kuni as a model backend.",
    },
    {
      "capabilities.proxy.port",
      "TCP port of the built-in proxy server.",
    },
    {
      "capabilities.proxy.host",
      "Address the built-in proxy server listens on. \"0.0.0.0\" exposes it to the network,\n"
      "\"127.0.0.1\" keeps it local.",
    },
    {
      "capabilities.prometheus.listen",
      "Address and port of the Prometheus metrics endpoint.",
    },
    { "misc.remind_use_ask",
      "Remind to use #ask tool (main RAG fetch) more proactively.\n"
      "Some LLMs forget about using this. If true, the system inserts reminders if LLM doesn't use #ask." },
    {
      "misc.typing_simulation_min_wpm",
      "Minimum simulated typing speed (words per minute) used to delay sending consecutive messages.\n"
      "Lower values make Kuni appear to type slower (bigger delay).",
    },
    {
      "misc.typing_simulation_max_wpm",
      "Maximum simulated typing speed (words per minute) used to delay sending consecutive messages.\n"
      "Higher values make Kuni appear to type faster (smaller delay).",
    },
    {
      "misc.check_chats_on_startup",
      "If set to true, Kuni will put all unread chats to queue on program startup.\n"
      "If set to false, Kuni will check chats if notification was received during program runtime.\n"
      "LLM is still able to call get_telegram_chats and iterate through them \"manually\"\n"
      "This was implemented as a countermeasure to spamming Kuni's DM.",
    },
    {
      "misc.suggest_ignore_chance",
      "A value between 0.0 and 1.0 specifying chance of reading and avoiding action.\n"
      "Greater values will make Kuni tend to read and ignore messages."
      "This was implemented as a countermeasure to spamming Kuni's DM.",
    },
    {
      "misc.chat_notification_filter",
      "In contrast to lockdown mode, controls notifications specifically. You can set lockdown = none and \n"
      "chat_notification_filter = contacts_only to limit notifications to contacts only, but LLM is still\n"
      "able to freely open any chat.\n"
      "This was implemented as a countermeasure to spamming Kuni's DM.",
    },
    {
      "misc.can_join_chats",
      "Whether Kuni chat join a telegram group chat/channel by an invite link (if LLM decides to do so).\n"
      "Recommendation: in telegram privacy settings, prohibit other users to invite Kuni to their chats.\n"
      "Let Kuni herself decide to join.\n",
    },
    {
      "misc.can_leave_chats",
      "Whether Kuni chat leave a telegram group chat/channel.",
    },
    {
      "misc.worker_count",
      "Amount of Kuni's subpersons that process messages. 1 is totally fine.\n"
      "This was implemented as a countermeasure to spamming Kuni's DM.",
    },
    {
      "misc.reasoning_effort",
      "`reasoning_effort` passed to the OpenAI api.\n"
      "- \"none\" - unset (aka by default)\n"
      "- \"off\" - reasoning completely disabled (replaced by \"none\")\n"
      "- \"low\" - low reasoning effort\n"
      "- \"medium\" - medium reasoning effort\n"
      "- \"high\" - high reasoning effort\n",
    },
};

static constexpr auto CONFIG_TOML = "config.toml";
static constexpr auto LOG_TAG = CONFIG_TOML;

/**
 * @brief Apparently, toml11 can't make an extra `\n` right after keys. we'll add these by ourselves to make the toml
 * cleaner.
 */
static constexpr auto REPLACE_ME_WITH_NEWLINE_SHITFIX = "REPLACEMEWITHBLANKLINE";

template <typename T>
static void populate(toml::ordered_value& dst, T defaultValue) {
    if (dst.is_empty()) {
        dst = defaultValue;
    }

    dst.comments().insert(dst.comments().begin(), REPLACE_ME_WITH_NEWLINE_SHITFIX);
}

template <typename T>
static void populateComment(toml::ordered_value& dst, T defaultValue, AStringView comment) {
    if (dst.comments().empty() || (dst.comments().size() == 1 && dst.comments()[0] == REPLACE_ME_WITH_NEWLINE_SHITFIX)) {
        auto stripped = comment;
        while (stripped.startsWith('\n')) stripped = stripped.substr(1);
        while (stripped.endsWith('\n')) stripped = stripped.substr(0, stripped.size() - 1);

        std::vector<std::string> newComments;
        newComments.push_back(REPLACE_ME_WITH_NEWLINE_SHITFIX);
        for (auto line : stripped.split('\n')) {
            line.insert(0, ' ');
            newComments.push_back(std::move(line));
        }
        newComments.push_back(" ");   // blank line
        AString fmt = toml::format(toml::value(defaultValue));
        fmt.replaceAll("\n", "; ");
        newComments.push_back(" default value: {}"_format(fmt));
        dst.comments() = std::move(newComments);
    }
}

static toml::ordered_value& findOrEmplaceEmpty(toml::ordered_value& root, AStringView dottedPath) {
    toml::ordered_value* cur = &root;
    for (auto key : dottedPath.split('.')) {
        cur = &(*cur)[key.toStdString()];
    }
    return *cur;
}

static void formatTable(toml::ordered_value& toml) {
    if (!toml.is_table()) {
        return;
    }
    if (toml.comments().empty()) {
        toml.as_table_fmt().fmt = toml::table_format::dotted;
    }
    for (auto& i : toml.as_table()) {
        formatTable(i.second);
    }
}

static void save(toml::ordered_value toml) {
    for (auto& i : toml.as_table()) {
        // just a stylistic choice to flatten multilayered tables.
        formatTable(i.second);
    }

    AString formatted = toml::format<toml::ordered_type_config>(toml);
    formatted.replaceAll("#{}"_format(REPLACE_ME_WITH_NEWLINE_SHITFIX), "");

    // do not touch the file if nothing changed. Every write triggers a reload in the other running kuni instances
    // (FileWatcher), and since the write is not atomic, they might read a partially written file.
    {
        std::ifstream existing(CONFIG_TOML, std::ios::binary);
        if (existing) {
            std::string current((std::istreambuf_iterator<char>(existing)), std::istreambuf_iterator<char>());
            if (current == formatted.toStdString()) {
                return;
            }
        }
    }

    // NOTE: we can't write to a temporary file and rename it over config.toml: inotify watches the inode, so the
    // rename would silently break hot reload.
    AFileOutputStream(CONFIG_TOML) << formatted;
}

namespace {
/**
 * @brief Thrown when config.toml is unusable. load() never terminates the process by itself: it may be called from
 * the IO thread (hot reload), and std::exit from a non-main thread deadlocks in static destructors (gEventLoop's
 * condition variable is destroyed while the main thread is waiting on it).
 */
struct ConfigError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
}   // namespace

static void scanUnaccessedValues(const toml::ordered_table& table) {
    for (const auto& [k, v] : table) {
        if (!v.accessed()) {
            auto location = v.location();
            ALogger::warn(LOG_TAG) << toml::format_error(
                "an unexpected key \"{}\""_format(k), location, "will be ignored");
        }
    }
}

/**
 * @brief Populates defaults and comments into the parsed TOML tree, reads the values out of it and
 * warns about unknown keys. Shared by the file loader and the test hook.
 */
static Config parseConfig(toml::ordered_value& toml) {
#define X(cppType, cppName, cppDefaultValue, tomlPath) \
    populate<cppType>(findOrEmplaceEmpty(toml, tomlPath), cppDefaultValue);
    CONFIG_MODEL
#undef X

#define X(cppType, cppName, cppDefaultValue, tomlPath)                         \
    if (auto it = CONFIG_COMMENTS.find(tomlPath); it != CONFIG_COMMENTS.end()) \
        populateComment<cppType>(findOrEmplaceEmpty(toml, tomlPath), cppDefaultValue, it->second);
    CONFIG_MODEL
#undef X

    toml.at("general").comments() = std::vector<std::string> {
        R"(# Kuni kernel project, https://github.com/alex2772/kuni/
# WARNING - SENSITIVE DATA! DO NOT SHARE NOR COMMIT THIS FILE!!!
#
# This file contains all the settings available in Kuni's kernel.
# To adjust prompts, go to prompts/ directory.
# If kuni is running, it will autoreload changes to this file and prompts automatically.
# Setting up [general] section is mandatory, everything else is optional.
#
# ВНИМАНИЕ - ЗДЕСЬ ХРАНЯТСЯ ТВОИ КЛЮЧИ/СЕКРЕТЫ! НИКОМУ НЕ ДАВАЙ ДОСТУП К ЭТОМУ ФАЙЛУ!!!
#
# В этом файле содержатся все настройки, которые доступны в ядре Куни.
# Если хочешь поменять промпты, сходи в папку prompts/.
# Если kuni уже запущено, оно само перезагрузит изменения в этот файл и промпты.
# Тебе обязательно нужно настроить секцию [general] под себя, остальное неважно.
)"
    };
    toml.at("capabilities").comments() = std::vector<std::string> { " Optional builtin modules" };
    toml.at("misc").comments() = std::vector<std::string> { " Technical stuff you probably don't want to adjust" };

    Config out;
#define X(cppType, cppName, cppDefaultValue, tomlPath)    \
    {                                                     \
        auto keys = AString(tomlPath).split('.');         \
        toml::ordered_value* v = &toml;                   \
        for (auto& k : keys) v = &v->at(k.toStdString()); \
        out.cppName = toml::get<cppType>(*v);             \
    }
    CONFIG_MODEL
#undef X

    scanUnaccessedValues(toml.as_table());
    return out;
}

#ifdef AUI_TESTS_MODULE
Config configLoadFromString(AStringView tomlText) {
    auto stream = std::istringstream(AString(tomlText).toStdString());
    toml::ordered_value toml = toml::parse<toml::ordered_type_config>(stream);
    return parseConfig(toml);
}
#endif

static Config load(bool saveBack = false) {
    // if (!APath(CONFIG_TOML).isRegularFileExists()) {
    //     // config.toml does not exist - so we create one.
    //     save(toml::value(Config {}));
    //     ALogger::info(LOG_TAG) << "Created fresh config file";
    // }
    bool aNewFile = false;
    if (auto file = APath(CONFIG_TOML); !file.isRegularFileExists()) {
        if (!saveBack) {
            // hot reload: the file is being replaced/removed by someone; keep the current config.
            throw ConfigError("{} does not exist"_format(CONFIG_TOML).toStdString());
        }
        file.touch();
        ALogger::info(LOG_TAG) << "Created fresh config file";
        aNewFile = true;
    }
    toml::ordered_value toml = toml::parse<toml::ordered_type_config>(CONFIG_TOML);
    Config out = parseConfig(toml);

#ifndef AUI_TESTS_MODULE
    if (aNewFile) {
        save(toml);
        ALogger::err(LOG_TAG) << R"(
########################################################################################################################
#                                                      IMPORTANT                                                       #
#                                            Please populate config.toml                                               #
#                                                     and restart                                                      #
########################################################################################################################
)";
        throw ConfigError("fresh config file created, please populate it");
    }
#endif

    // save back: if an instance owner updates kuni kernel, new fields will be added here
    if (saveBack) {
        save(toml);
    }

#ifndef AUI_TESTS_MODULE
    // validation
    if (out.telegramEnabled) {
        {
            const auto& value = toml["general"]["telegram_api_id"];
            if (value.as_integer() == 0) {
                throw ConfigError(toml::format_error((toml::make_error_info(
                    "general.telegram_api_id should be populated", value, "the actual value is 0"))));
            }
        }
        {
            const auto& value = toml["general"]["telegram_api_hash"];
            if (value.as_string().empty()) {
                throw ConfigError(toml::format_error((toml::make_error_info(
                    "general.telegram_api_hash should be populated", value, "the actual string is empty"))));
            }
        }
        {
            const auto& value = toml["misc"]["suggest_ignore_chance"];
            if (value.as_floating() < 0 || value.as_floating() > 0.98f) {
                throw ConfigError(toml::format_error((toml::make_error_info(
                    "misc.suggest_ignore_chance should be between 0.0 and 1.0",
                    value,
                    "the actual value is out of valid range"))));
            }
        }
    }
#endif
    ALogger::info(LOG_TAG) << CONFIG_TOML << " loaded";
    return out;
}

emits<> gConfigUpdated;

const Config& config() {
    static Config cfg = [] {
        try {
            return load(true);
        } catch (const AException& e) {
            ALogger::err(LOG_TAG) << e;
        } catch (const std::exception& e) {
            ALogger::err(LOG_TAG) << e.what();
        }
        // initial load happens during startup, before any event loop is running - safe to terminate here.
        std::exit(-1);
    }();
    AUI_DO_ONCE {
        static auto watcher = _new<util::FileWatcher>();
        auto h = watcher->addWatch(APath(CONFIG_TOML).absolute(), util::FileWatcher::Mask::MODIFY);
        AObject::connect(watcher->fired, AObject::GENERIC_OBSERVER, [h](const util::FileWatcher::Event& event) {
            if (event.watchDescriptor != h) {
                return;
            }
            ALogger::info(LOG_TAG) << CONFIG_TOML << " updated - reloading";
            try {
                cfg = load();
            } catch (const AException& e) {
                ALogger::err(LOG_TAG) << e << " - keeping the previous config";
                return;
            } catch (const std::exception& e) {
                ALogger::err(LOG_TAG) << e.what() << " - keeping the previous config";
                return;
            }
            *watcher ^ gConfigUpdated();
        });
#ifdef AUI_TESTS_MODULE
        // defaults for unit tests
        cfg.workerCount = 1;
        cfg.antiRepeatMaxHistory = 32;
#endif
    };
    return cfg;
}
