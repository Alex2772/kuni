# Provider API compatibility

Kuni selects the wire format explicitly for each endpoint. Existing configurations
default to `openai_chat`; the URL and model name never select a different protocol.

| `api_format` | Chat route appended to `baseUrl` | Authentication | Other routes |
| --- | --- | --- | --- |
| `openai_chat` (default) | `chat/completions` | `Authorization: Bearer <bearerKey>` | `embeddings`, `audio/transcriptions` |
| `anthropic_messages` | `messages` | `x-api-key: <bearerKey>` and `anthropic-version: <anthropic_version>` | Embeddings and audio transcription fail explicitly before HTTP |

`baseUrl` is the API prefix, including its trailing slash. The native Anthropic
prefix is `https://api.anthropic.com/v1/`. An endpoint pointing at a compatible
gateway can use its corresponding prefix. No additional `/v1/` is inserted.
`bearerKey` retains its existing configuration name; for the Anthropic format its
value is sent in the native `x-api-key` header. The version header defaults to
`2023-06-01` and can be changed for an explicitly compatible server/version.

For example, the LLM configuration can contain:

```toml
[general.llm]
model = "your-messages-model"

[general.llm.endpoint]
baseUrl = "https://api.anthropic.com/v1/"
bearerKey = "your-api-key"
api_format = "anthropic_messages"
anthropic_version = "2023-06-01"
```

Keep the embedding and hearing endpoints on `openai_chat`. The same explicit
format setting also applies to the vision and secondary chat endpoints. The
OpenAI proxy server currently requires an `openai_chat` upstream; it does not
translate arbitrary incoming proxy traffic into native Messages requests.

The Messages adapter supports system text, user/assistant text, image content,
client function tools, assistant tool calls, and tool results. It maps OpenAI
`image_url` blocks to native URL or base64 image sources. The application's
embedded `data:image/jpg;base64,...` images are normalized to `image/jpeg`.
JPEG, PNG, GIF and WebP sources are accepted; unsupported media types fail
explicitly. Multiple adjacent tool results become `tool_result` blocks in one
user message. The adapter carries tool schemas through as `input_schema` and
maps tool choice and parallel-tool controls when present in a JSON request.

Both JSON and streaming responses normalize to the application's internal
`choices`/function-call representation. The streaming adapter handles
`message_start`, `content_block_start`, text/tool-input/thinking/signature deltas,
`content_block_stop`, `message_delta`, `message_stop`, and ping events. Tool-call
indices are dense even when text or thinking precedes a tool-use block. It checks
the content-block sequence, validates completed tool argument JSON, and requires
`message_stop`; a truncated successful HTTP body is an error. Native API error
events preserve their error message.

Native assistant content is retained in `message.extra_content.anthropic_content`
so that the next native Messages request reuses the original block order and
thinking signatures. This also preserves redacted thinking blocks. The adapter
does not enable an extended-thinking request mode, server-side tools, citations,
documents/PDFs, audio inputs, or OpenAI Responses. Unsupported native block/delta
types and unsupported request parameters fail explicitly. In particular,
OpenAI-specific `seed`, `min_p`, presence/repetition penalties, response formats
and log-probability controls cannot be sent through this adapter. Unset optional
sampling parameters are omitted. Anthropic `top_k`, when configured, must be an
integer. Model-specific parameter constraints still apply at the server.

`end_turn` and `stop_sequence` map to `stop`, `max_tokens` to `length`, and
`tool_use` to `tool_calls`. Unsupported stop reasons fail explicitly rather than
appearing as a normal completed answer. Native input/cache-read/cache-creation
tokens contribute to internal prompt token totals; cumulative output-token
updates replace earlier counts. The Messages API has no creation timestamp, so
the normalized JSON response uses `created = 0`.

The existing retry policy applies to both formats. Retryable HTTP failures and
transport loss before a normalized event may retry within the configured limit.
Once a normalized event has been delivered, a failed stream cannot replay.
In-stream native errors and malformed events are reported immediately.
Session identity stays in `x-session-id` and is not sent as a custom body field.

Local coverage uses JSON fixtures, every byte split of a CRLF SSE fixture, and a
loopback HTTP server. It exercises headers, route selection, image and multi-tool
roundtrips, signatures, token accounting, retry limits, error propagation and
truncation. No test needs a paid provider, external network access or real keys.

The protocol mapping follows the official [Messages API](https://docs.anthropic.com/en/api/messages/create),
[streaming events](https://docs.anthropic.com/en/api/messages-streaming),
[tool-use flow](https://docs.anthropic.com/en/docs/build-with-claude/tool-use),
[image sources](https://docs.anthropic.com/en/docs/build-with-claude/vision),
and [cache token accounting](https://platform.claude.com/docs/en/build-with-claude/prompt-caching).
