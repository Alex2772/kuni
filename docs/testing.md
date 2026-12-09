# Build and validation matrix

This document describes the checks that are expected to fail when the relevant
contract is broken. A green configure step is not a test result.

## AUI rc.33 and CTest

The project pins AUI `v8.0.0-rc.33`. Its `aui_enable_tests(kuni)` macro imports
GoogleTest, creates the `Tests` executable from `tests/*.cpp`, and enables
CTest, but its `gtest_add_tests` call is intentionally commented out. Kuni
therefore registers one explicit CTest driver in `cmake/KuniCTest.cmake`. The
driver writes a GoogleTest XML result and rejects an empty selection or a local
run in which every test was skipped.

The `local` suite sets every service gate (`KUNI_TEST_TELEGRAM`,
`KUNI_TEST_TELEGRAM_MUTATIONS`, `KUNI_TEST_OPENAI`, `KUNI_TEST_VISION`,
`KUNI_TEST_EMBEDDING`, `KUNI_TEST_AUDIO`, `KUNI_TEST_SD`, and `KUNI_TEST_WEB`)
to `0` and clears `KUNI_ENV_FILE`. Network tests are excluded with
`--gtest_filter=-*Integration*`. This is a default-deny policy, not a claim that
the external services are healthy.

The `live` suite selects `*Integration*` only. It is not registered unless
`-DKUNI_ENABLE_LIVE_TESTS=ON` is used, and the Python driver returns CTest's
skip code (77) when none of the explicit `KUNI_TEST_*` gates is set to `1`.
The live tests additionally require explicit endpoint/model variables (for
example `KUNI_LLM_URL` and `KUNI_LLM_MODEL`) and bound their event-loop and
request timeouts. Set only the service gates and credentials intended for that
run; do not commit them or put them in an implicit `.env` file.

The optional `kuni.telegram-availability` test is not a TDLib authentication
test and does not prove that an account can log in. With
`KUNI_TEST_TELEGRAM_PROBE=1`, it performs one bounded DNS/TCP or TLS connection
to the explicitly supplied `KUNI_TELEGRAM_PROBE_HOST` and
`KUNI_TELEGRAM_PROBE_PORT` (default port `443`; transport defaults to `tls`).
It performs no TDLib handshake, API request, database creation, or credential
read. Without the probe gate, CTest records a skip (`77`) and opens no socket.
The report contains only status, endpoint, transport, timing, and a stable
error class; raw resolver/TLS/socket messages are intentionally omitted.

```sh
cmake --preset release -DKUNI_ENABLE_LIVE_TESTS=ON
KUNI_TEST_TELEGRAM_PROBE=1 \
KUNI_TELEGRAM_PROBE_HOST=example.telegram-dc.invalid \
ctest --test-dir build/release -R kuni.telegram-availability --output-on-failure
```

Use the actual Telegram/TDLib DC host or an approved proxy endpoint for a
transport check. A successful TLS connection is evidence only for that host,
port, route, and time; a failure does not distinguish Telegram outage from
local DNS, firewall, proxy, or certificate policy without additional public
diagnostics.

`.env.example` lists supported variable names without credential values. Keep a
filled copy outside Git and point `KUNI_ENV_FILE` at it explicitly.

## Presets and local commands

Presets use Ninja and put each mode in a separate `build/<preset>` directory:

```sh
cmake --preset release
cmake --build --preset release
ctest --preset local
```

Useful opt-in modes are:

```sh
cmake --preset asan-ubsan
cmake --build --preset asan-ubsan
ctest --preset asan-ubsan

cmake --preset tsan
cmake --build --preset tsan
ctest --preset tsan

cmake --preset coverage
cmake --build --preset coverage
ctest --preset coverage

cmake --preset portable
cmake --build --preset portable
ctest --preset portable
```

Sanitizers and coverage are target-scoped and must use separate build trees.
They do not instrument AUI.Boot's cached third-party libraries. Address plus
Undefined Behavior Sanitizer uses `-fno-sanitize-recover=all` and frame
pointers; the CTest preset requests LeakSanitizer (`detect_leaks=1`) where the
platform runtime provides it. ThreadSanitizer is a separate mode and is not
combined with ASan. A Darwin toolchain that does not ship LeakSanitizer will
report that limitation rather than silently turning leak checks into a pass.
The full application enters through AUI's desktop wrapper; for a fully clean
application sanitizer run, configure the AUI dependency itself with
`AUI_CATCH_UNHANDLED=OFF` rather than treating a target flag as retroactive
instrumentation of an already-built cached AUI library. The portable target
does not compile this signal handler.

## Windows boundary

Windows CI runs `KuniPortableTests`, which links real Kuni unit sources for
JSON, Unicode/time formatting, retry/SSE decoding, message tracking, and the
environment parser. Windows additionally sets `AUIB_NO_PRECOMPILED=ON` so AUI
and GoogleTest are built with the runner's MSVC toolset; otherwise a cached
binary built by a different MSVC STL can fail at link time on `__std_*` symbols.
It is a genuine C++ target and CTest run, not a configure probe. The full desktop target deliberately fails at configure time on Windows
until `util/FileWatcher` has a native implementation and the unconditional
`AUI/Platform/unix/UnixIoThread.h` dependency is removed. The workflow records
this as a full-build gap instead of turning unsupported code into a decorative
pass. No full Windows application artifact is published.

## Hot-reload smoke

`tools/validation/hot_reload_smoke.py` starts the actual executable in a
temporary directory, waits for the readiness log, edits `config.toml` in
place, requires both the watcher marker and a subsequent successful config
load, then sends a newline for the application's normal shutdown. It limits
the log to 8 MiB, bounds readiness/reload/cleanup, records JSON plus the log,
and terminates the process group on timeout. It never uses a shell pipeline or
an unconditional `kill -9`; a forced kill is only the last bounded cleanup
fallback after SIGTERM fails. The harness itself has tests for success, early
crash, missing reload, malformed reload output, and an unresponsive process.

```sh
python3 -B -m unittest discover -s tools/validation -p 'test_*.py' -v
python3 -B tools/validation/hot_reload_smoke.py \
  --executable build/bin/kuni \
  --artifact-dir build/validation/hot-reload
```

## Allocation and timing evidence

The optional `allocation-evidence` preset builds two copies of the actual
`util::OpenAIEventDecoder` workload. `KuniSseAllocation` counts C++ `new`/
`delete` calls, requested bytes, and requested peak/live bytes. `KuniSseTiming`
has no allocation hooks. Both consume bounded runtime input and verify event
count plus a checksum; `collect_sse_evidence.py` repeats chunk sizes 1, 17,
and 1024 and stores binary/source hashes and JSON results.

```sh
cmake --preset allocation-evidence
cmake --build --preset allocation-evidence
python3 -B tools/validation/collect_sse_evidence.py \
  --allocation build/allocation-evidence/bin/KuniSseAllocation \
  --timing build/allocation-evidence/bin/KuniSseTiming \
  --output build/allocation-evidence/sse-evidence.json
```

The counters are not malloc/realloc counts, syscall counts, copy-byte counts,
RSS, or a leak proof. `realloc_calls` and `copy_bytes` are intentionally
reported as `null`; no universal speedup is claimed. Compare separate timing
runs only when the same input, binary, host, and build settings are recorded.
