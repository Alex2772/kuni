#!/usr/bin/env python3
"""Exercise the real FileWatcher with a bounded child process and isolated config."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import tempfile
import time
from typing import Sequence


class SmokeFailure(RuntimeError):
    pass


def _wait_for(process: subprocess.Popen, log: Path, predicate, timeout: float, phase: str) -> str:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if log.stat().st_size > 8 * 1024 * 1024:
            raise SmokeFailure("Application exceeded the 8 MiB smoke log limit")
        text = log.read_text(encoding="utf-8", errors="replace")
        if process.poll() is not None:
            raise SmokeFailure(f"Application exited during {phase}: {process.returncode}")
        if predicate(text):
            return text
        time.sleep(0.05)
    raise SmokeFailure(f"Timed out waiting for {phase}")


def _shutdown(process: subprocess.Popen, timeout: float) -> str:
    if process.poll() is not None:
        process.stdin.close()
        return "already-exited"
    try:
        process.stdin.write(b"\n")
        process.stdin.flush()
        process.stdin.close()
        process.wait(timeout=timeout)
        return "stdin-newline"
    except (BrokenPipeError, OSError, subprocess.TimeoutExpired):
        process.stdin.close()
        if process.poll() is not None:
            return "already-exited"
    try:
        if os.name == "posix":
            os.killpg(process.pid, signal.SIGTERM)
        else:
            process.terminate()
    except ProcessLookupError:
        process.wait(timeout=2)
        return "already-exited"
    try:
        process.wait(timeout=2)
        return "terminated"
    except subprocess.TimeoutExpired:
        if os.name == "posix":
            os.killpg(process.pid, signal.SIGKILL)
        else:
            process.kill()
        process.wait(timeout=2)
        return "killed"


def run_smoke(command: Sequence[str], artifact_dir: Path, timeout: float = 30,
              shutdown_timeout: float = 8) -> dict:
    if timeout <= 0 or shutdown_timeout <= 0:
        raise ValueError("Timeouts must be positive")
    artifact_dir = artifact_dir.resolve()
    artifact_dir.mkdir(parents=True, exist_ok=True)
    log = artifact_dir / "hot-reload.log"
    report = {"command": list(command), "status": "failed", "timeout_seconds": timeout}
    # A smoke check must not pick up the caller's configured service credentials.
    env = {key: value for key, value in os.environ.items() if not key.startswith("KUNI_")}
    env.update({"KUNI_ENV_FILE": "", "KUNI_TEST_TELEGRAM": "0", "KUNI_TEST_OPENAI": "0",
                "KUNI_TEST_SD": "0", "KUNI_TEST_WEB": "0"})
    failure = None
    with tempfile.TemporaryDirectory(prefix="kuni-hot-reload-") as directory:
        workdir = Path(directory)
        config = workdir / "config.toml"
        config.write_text('[general]\ntelegram_enabled = false\ncharacter_name = "KuniSmoke"\n'
                          '[capabilities.proxy]\nenabled = false\n', encoding="utf-8")
        with log.open("wb") as output:
            process = subprocess.Popen(command, cwd=workdir, env=env, stdin=subprocess.PIPE,
                                       stdout=output, stderr=subprocess.STDOUT,
                                       start_new_session=os.name == "posix")
            report["pid"] = process.pid
            try:
                before = _wait_for(process, log, lambda text: "Bot is up and running." in text,
                                   timeout, "application readiness")
                text = config.read_text(encoding="utf-8")
                changed, count = re.subn(r'^character_name\s*=.*$', 'character_name = "KuniReloaded"',
                                         text, flags=re.MULTILINE)
                if count != 1:
                    raise SmokeFailure("Expected exactly one character_name in generated config")
                # Update the watched inode in place; atomic replacement is a different contract.
                with config.open("w", encoding="utf-8") as stream:
                    stream.write(changed)
                    stream.flush()
                    os.fsync(stream.fileno())

                def reloaded(text: str) -> bool:
                    update = text[len(before):]
                    marker = update.find("config.toml updated - reloading")
                    return marker >= 0 and "config.toml loaded" in update[marker:]

                _wait_for(process, log, reloaded, timeout, "successful configuration reload")
            except Exception as error:
                failure = str(error)
            finally:
                report["cleanup"] = _shutdown(process, shutdown_timeout)
                report["exit_code"] = process.returncode
            if failure is None and (report["cleanup"] != "stdin-newline" or process.returncode != 0):
                failure = f"Application did not shut down cleanly: {report['cleanup']}, exit {process.returncode}"
    if failure:
        report["error"] = failure
    else:
        report["status"] = "passed"
    (artifact_dir / "hot-reload.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    if failure:
        raise SmokeFailure(f"{failure}; log: {log}")
    return report


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--executable", type=Path, required=True)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    parser.add_argument("--timeout", type=float, default=30)
    arguments = parser.parse_args()
    executable = arguments.executable.resolve(strict=True)
    print(json.dumps(run_smoke([str(executable)], arguments.artifact_dir, arguments.timeout), indent=2))


if __name__ == "__main__":
    main()
