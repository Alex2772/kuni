# Terminal streaming

Kuni prints an append-only transcript of the first response choice. Reasoning, answers, tool names and tool arguments
have separate labels. Reasoning is grey and tools are cyan/yellow on a compatible color terminal. Answer text uses the
terminal's normal foreground color. The renderer does not move the cursor, clear the screen, change terminal input mode
or maintain a fullscreen interface.

Tool fields are labelled by their stream index. A fragmented name such as `get_` followed by `weather` is rendered in
full. Arguments can arrive before the name. When several calls interleave, each resumed field gets its own label; text
already printed is not repeated. These blocks describe the model's proposed calls, not successful tool execution.

## Output modes

The renderer accepts `auto`, `plain` and `color`:

| Mode | Behavior |
| --- | --- |
| `auto` | Color only when the output is a TTY, ANSI is supported, `TERM` is present and not `dumb`, and `NO_COLOR` is empty or absent. |
| `plain` | Labels and text with no renderer ANSI sequences. |
| `color` | Explicitly enables colors on an ANSI-capable TTY, overriding `TERM` and `NO_COLOR`. Redirected output remains plain. |

The nonempty `NO_COLOR` rule follows [no-color.org](https://no-color.org/); even `NO_COLOR=0` disables automatic color.
On Windows the renderer checks the native console and enables virtual terminal processing if available; a native
console without `TERM` is recognized as a console. UTF-8 output requires a UTF-8-capable terminal/code page. Unknown
`std::ostream` sinks default to plain output. Tests and embedding callers can inject an explicit terminal environment.

The optional time to first visible field appears only on a TTY. Empty responses produce no transcript and no success
message. A failed request can leave a partial transcript; the caller reports its error separately.

## Renderer API and integration

`TuiStreamingPrinter` keeps its existing default constructor and `update(response)`/`finish()` calls. It also accepts
`Options`, an `std::ostream&`, or both:

```cpp
const auto mode = util::terminal::parseMode(modeString);
if (!mode) {
    throw std::invalid_argument("tui mode must be auto, plain or color");
}
TuiStreamingPrinter printer(std::cout, TuiStreamingPrinter::Options{
    .mode = *mode,
    .showReasoning = true,
    .showTiming = true,
});
printer.update(response); // accumulated snapshot, not a raw delta
printer.finish();
```

`finish()` is idempotent; updates after it are ignored. The destructor finishes an interrupted stream without throwing.
Explicit finish can report an output-device failure through the stream's exception policy. The caller must keep the
stream alive and serialize operations on each printer. Concurrent printers and ordinary log writers targeting one
stream still need coordination by the application.

The application can map `misc.tui_mode` and `misc.tui_show_reasoning` to `Options::mode` and `Options::showReasoning`.
The renderer does not read configuration. Validate the mode while loading configuration; `parseMode` returns an empty
optional for unknown values. `showReasoning=false` suppresses both reasoning fields from this terminal transcript; it
does not change provider requests, persisted responses or other logging.

## Text integrity and resource bounds

The pinned AUI v8.0.0-rc.33 `AString` owns UTF-8 bytes and exposes them through `bytes()`. The renderer reads a
non-owning byte view only during the update and keeps a byte cursor per field. It never converts or copies the whole
accumulated string. Ordinary runs go directly to the ostream. A UTF-8 code point split between updates waits for its
remaining bytes; an incomplete final code point becomes U+FFFD. Invalid UTF-8 is replaced, rather than sent as raw bytes.

Newlines and tabs are preserved. Other C0 controls, DEL, C1 controls and Unicode bidirectional formatting controls become
visible escapes such as `\x1B`, `\x0D` and `\u009B`. This applies to all model-controlled fields, including tool names.
Escaping the escape introducer prevents CSI/OSC/DCS sequences, clipboard writes and terminal cursor control, including
sequences split across updates. Sanitization applies in plain mode too. It does not interpret Markdown or JSON, execute
tools, or authenticate textual labels contained in model output.

Tool indexes outside `[0, 1023]` are omitted with one warning per response, matching the stream collector's supported
range. State is allocated only for tool calls with visible fields, using a bounded sparse map; an untrusted index cannot
resize a giant vector. Empty sparse slots are ignored. Long valid model responses are streamed in full.

Fields normally grow monotonically. A shorter snapshot gets a labelled `stream restarted` block. This renderer cannot
revise already printed text or detect same-length/longer prefix rewrites without rereading old bytes. Use a fresh printer
for each request and pass accumulated responses from the existing collector. Only the first choice is displayed.

## Regression coverage

The dedicated `TuiStreaming` and `TuiTerminal` unit tests cover policy independently of environment variables, ostream
injection, repeated updates, all byte boundaries in multilingual UTF-8, incomplete and invalid encodings, terminal
controls, fragmented tools, arguments before names, interleaved/sparse calls, invalid indexes, hidden reasoning, shortened
snapshots, empty completion, exception unwinding and idempotent finish. Run them with the existing test target:

```sh
./Tests --gtest_filter='TuiStreaming.*:TuiTerminal.*'
```

Native TTY detection and the Windows console branch also need platform-level integration checks; simulated policy
tests do not establish native console behavior.

## Application command/status integration

The current entry point has a background `std::cin.get()` that treats Enter or EOF as shutdown. For service execution,
only start an input loop when stdin is an interactive terminal. Use explicit `/quit` for shutdown and keep process
signals available for service mode. Telegram authentication also uses stdin, so hand control to an operator command loop
only after authentication has completed.

A small `/help`, `/status`, `/quit` loop fits the current append-only interface. `/status` can report Telegram/network
readiness, model, request/tool phase and uptime using application-owned state. `onResponseAssembling` identifies the
inference phase and `toolCallFired` provides actual tool-start events; rendering a model proposal alone cannot report
execution success. Enqueue stateful actions onto the application event loop. If input prompts or a status line are added,
route logs and model output through one output coordinator so text cannot overwrite an in-progress prompt. These are
caller recommendations; the streaming renderer owns neither application commands nor lifecycle state.
