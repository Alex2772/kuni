# Fork integration audit

The integration is based on `Alex2772/kuni:master` at
`3bbf87d6fc37091758e00b8f1834ff3b2ae6c1f0`. Fork changes were reviewed by branch and by
unique commit, then adapted to the current multiworker implementation. Historical branches are retained.

| Fork source | Disposition |
| --- | --- |
| `feat/standalone-proxy`, PR #1 | Already implemented upstream through `telegram_enabled` and standalone proxy startup. |
| `feat/macos-support`, `pr-macos-support`, PR #2 | Useful platform and portable-test changes already incorporated by upstream PR #63. Keep current upstream timer and lifetime handling. |
| `feat/macos-native-fsevents`, PR #3 | Native FSEvents watcher and CoreServices linkage already present upstream. |
| `test-workflow-hot-reload`, PR #4 | Linux inotify mapping and hot-reload CI test already present upstream. |
| `fix/telegram-login`, upstream PR #66 | Ported nonblocking full-line credential input, owner-loop TDLib calls, client lifetime and weak callbacks. Invalid credentials allow another prompt. PR #66 was closed without merge. |
| `master` | Ported strict HTTP payloads and auth changes. Upstream already disables random ignore behavior in unit tests. |
| `fix/openai-429-backoff` | Ported configurable bounded backoff, HTTP diagnostics and wrapped transport-exception handling. A received SSE event prevents replay. |
| `fix/ollama-crashes` | Ported message/tool serialization, image URL objects, history restoration, vision limits, edited-message notifications, log controls, sticker validation and Stable Diffusion errors. |
| `fix/tdlib-bag` | Useful auth/retry/schema behavior is covered above. Kept upstream array forwarding and enabled CI tests. |
| `fix/bounded-context-voice`, PR #5, head `509f5aa` | Ported context compaction, one-call synthesized voice notes, resilient chat search, notification-action lifetime and reconsideration of pending replies after follow-up messages. |

PR #5 was authored by Makar (`mabogma`). Its six original commits are `14ed8b6`, `fe27d9e`,
`34cc516`, `37951b0`, `53e15ea` and `509f5aa`. Their behavior was adapted to upstream workers
instead of replacing the current architecture with the older fork implementation.

## Compatibility preserved

- Strict tool schemas, nullable properties, array items and forwarding multiple messages.
- Multiworker priorities, chat pins and lifetime of active notification actions.
- `usage: null` handling, accumulation of fragmented function names and retention of response metadata.
- Independent `reasoning` and `reasoning_content` values. No fabricated reasoning text.
- Provider `extra_content`, including opaque Gemini thought signatures, round-trips unchanged through tool history.
- Standard AUI multipart transcription. The older fork workaround is unnecessary on AUI rc.33.
- Compiler access checks remain enabled; the fork's global `-fno-access-control` workaround is excluded.

Gemini requires returning thought signatures unchanged:
https://ai.google.dev/gemini-api/docs/generate-content/thought-signatures

## Deferred terminal/LXC prototype

The prototype remains in its historical commits (`dccc658`, `711d3e0`, `98bd4d6`,
`89f602f`, `be95247`) and is excluded from the integrated application. Its setup was not executed.
The reviewed implementation exposes a world-writable socket/directory, lacks peer authentication,
permits unsafe Git arguments and does not reliably time out descendant processes. The privileged setup
also changes host firewall/container state. It needs a separate implementation and verification of
socket permissions, authenticated peers, Git/config/hook restrictions, filesystem/environment isolation
and process-tree timeouts before it can be enabled.

## Validation

Build the application and test target in Release mode with C++20, GCC 15+ and AUI v8.0.0-rc.33.
Run local tests from the build's `bin` directory:

```sh
./Tests '--gtest_filter=-*Integration*'
```

The local suite includes loopback HTTP/SSE checks for bounded retries, error bodies, connection loss
before/after output, malformed and fragmented events, strict provider payloads, embedding image stripping,
proxy tool exchanges and disabled JSON logging. It also covers compaction, single-call voice delivery,
edit-tracker eviction/revisions and recoverable tool failures.

Live Telegram authentication, external paid LLM/TTS APIs and macOS execution require their respective
environments. Linux builds and local mocks do not establish those outcomes.

Sources: [fork PR #5](https://github.com/kosar33/kunitestcompiling/pull/5),
[upstream PR #63](https://github.com/Alex2772/kuni/pull/63),
[upstream PR #66](https://github.com/Alex2772/kuni/pull/66).
