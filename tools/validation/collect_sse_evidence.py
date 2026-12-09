#!/usr/bin/env python3
"""Collect bounded decoder allocation and separate timing results as reproducible JSON."""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import platform
import subprocess


def digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run_probe(executable: Path, mode: str, events: int, repeats: int, chunk: int, seed: int) -> dict:
    command = [str(executable), str(events), str(repeats), str(chunk), str(seed)]
    result = subprocess.run(command, capture_output=True, text=True, check=True, timeout=60)
    data = json.loads(result.stdout)
    expected = repeats * (events * seed + events * (events - 1) // 2)
    if data["mode"] != mode or data["checksum"] != expected or data["decoded_events"] != events * repeats:
        raise ValueError("Probe reported a mismatched mode, count, or checksum")
    return {"command": command, "result": data}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--allocation", type=Path, required=True)
    parser.add_argument("--timing", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--events", type=int, default=64)
    parser.add_argument("--repeats", type=int, default=100)
    parser.add_argument("--seed", type=int, default=2026)
    arguments = parser.parse_args()
    allocation = arguments.allocation.resolve(strict=True)
    timing = arguments.timing.resolve(strict=True)
    source = Path(__file__).resolve().parents[2]
    revision = subprocess.run(["git", "rev-parse", "HEAD"], cwd=source, capture_output=True,
                              text=True, check=True, timeout=5).stdout.strip()
    evidence = {
        "schema": 1, "created_utc": datetime.now(timezone.utc).isoformat(),
        "platform": platform.platform(), "machine": platform.machine(), "git_revision": revision,
        "source_sha256": {name: digest(source / name) for name in (
            "src/util/OpenAIEventDecoder.h", "tools/validation/sse_allocation.cpp",
            "cmake/KuniAllocationBenchmark.cmake")},
        "binary_sha256": {"allocation": digest(allocation), "timing": digest(timing)},
        "scope": "OpenAIEventDecoder + AJson in a single-thread synthetic SSE workload",
        "limits": ["C++ allocation hooks are not malloc/realloc or syscall counts",
                   "No copy-byte measurement; input bytes are not a copy count",
                   "Requested live bytes are not RSS and do not prove absence of leaks",
                   "Timing uses a different binary without allocation hooks",
                   "No previous implementation or universal speedup is claimed"],
        "runs": [],
    }
    for chunk in (1, 17, 1024):
        evidence["runs"].append(run_probe(allocation, "allocation", arguments.events,
                                           arguments.repeats, chunk, arguments.seed))
        for _ in range(3):
            evidence["runs"].append(run_probe(timing, "timing", arguments.events,
                                               arguments.repeats, chunk, arguments.seed))
    arguments.output.parent.mkdir(parents=True, exist_ok=True)
    arguments.output.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
    print(f"Verified {len(evidence['runs'])} decoder runs; evidence: {arguments.output}")


if __name__ == "__main__":
    main()
