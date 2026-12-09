#!/usr/bin/env python3
"""Run one GoogleTest suite; reject empty/local all-skipped false positives."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import sys
import xml.etree.ElementTree as ET


GATES = (
    "KUNI_TEST_TELEGRAM", "KUNI_TEST_TELEGRAM_MUTATIONS", "KUNI_TEST_OPENAI",
    "KUNI_TEST_VISION", "KUNI_TEST_EMBEDDING", "KUNI_TEST_AUDIO", "KUNI_TEST_SD", "KUNI_TEST_WEB",
)


def read_result(path: Path, mode: str) -> int:
    cases = list(ET.parse(path).getroot().iter("testcase"))
    if not cases:
        raise ValueError("GoogleTest selected zero tests")
    if any(case.find("failure") is not None or case.find("error") is not None for case in cases):
        raise ValueError("GoogleTest XML contains failures")
    executed = [case for case in cases if case.find("skipped") is None and case.get("status") != "notrun"]
    skipped = len(cases) - len(executed)
    print(f"Verified GoogleTest XML: {len(executed)} executed, {skipped} skipped, {len(cases)} selected")
    if executed:
        return 0
    if mode == "live":
        print("Live suite skipped: no enabled service test executed")
        return 77
    raise ValueError("All local GoogleTests were skipped")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=("local", "live"), required=True)
    parser.add_argument("--executable", type=Path, required=True)
    parser.add_argument("--xml", type=Path, required=True)
    parser.add_argument("--filter", required=True)
    parser.add_argument("--timeout", type=float, default=170)
    arguments = parser.parse_args()
    if arguments.timeout <= 0:
        parser.error("--timeout must be positive")
    environment = os.environ.copy()
    if arguments.mode == "local":
        environment.update({key: "0" for key in GATES})
        environment["KUNI_ENV_FILE"] = ""
    elif not any(environment.get(key) in ("1", "true") for key in GATES):
        print("Live suite skipped: explicitly set a service KUNI_TEST_* gate to 1")
        return 77
    arguments.xml.parent.mkdir(parents=True, exist_ok=True)
    command = [str(arguments.executable.resolve(strict=True)), f"--gtest_filter={arguments.filter}",
               f"--gtest_output=xml:{arguments.xml.resolve()}"]
    result = subprocess.run(command, env=environment, timeout=arguments.timeout)
    if result.returncode:
        return result.returncode if result.returncode > 0 else 1
    return read_result(arguments.xml, arguments.mode)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, ET.ParseError, subprocess.TimeoutExpired) as error:
        print(f"GoogleTest validation failed: {error}", file=sys.stderr)
        sys.exit(1)
