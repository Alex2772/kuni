#!/usr/bin/env python3
"""Bounded, credential-free Telegram transport availability probe.

This deliberately checks only DNS/TCP or TLS reachability of an explicitly
selected endpoint. It does not speak the TDLib protocol, send an API request,
create a database, or perform authentication. The command is default-deny:
without KUNI_TEST_TELEGRAM_PROBE=1 it exits with CTest's skip code (77).
"""

from __future__ import annotations

import argparse
from contextlib import closing
from dataclasses import dataclass
import json
import os
from pathlib import Path
import socket
import ssl
import time
from typing import Callable, ContextManager, Optional, Union


SKIP_RETURN_CODE = 77
_TRUE = frozenset(("1", "true"))


class ProbeConfigurationError(ValueError):
    """An explicit probe setting is invalid."""


@dataclass(frozen=True)
class ProbeTarget:
    host: str
    port: int
    timeout: float
    transport: str


def enabled(value: Optional[str]) -> bool:
    return value is not None and value.strip().lower() in _TRUE


def target_from_values(host: str, port: Union[str, int] = 443, timeout: Union[str, float] = 5,
                       transport: str = "tls") -> ProbeTarget:
    host = str(host).strip()
    if not host or len(host) > 253 or any(char.isspace() for char in host):
        raise ProbeConfigurationError("host must be a non-empty DNS name or address")
    try:
        parsed_port = int(port)
    except (TypeError, ValueError) as error:
        raise ProbeConfigurationError("port must be an integer") from error
    if not 1 <= parsed_port <= 65535:
        raise ProbeConfigurationError("port must be in 1..65535")
    try:
        parsed_timeout = float(timeout)
    except (TypeError, ValueError) as error:
        raise ProbeConfigurationError("timeout must be a number") from error
    if not 0.1 <= parsed_timeout <= 30:
        raise ProbeConfigurationError("timeout must be between 0.1 and 30 seconds")
    if transport not in ("tcp", "tls"):
        raise ProbeConfigurationError("transport must be tcp or tls")
    return ProbeTarget(host, parsed_port, parsed_timeout, transport)


def _error_kind(error: BaseException) -> str:
    # Keep OS error text (which can include local paths or proxy details) out of
    # the report. The type is enough to distinguish DNS, timeout, TCP, and TLS.
    if isinstance(error, socket.gaierror):
        return "dns-error"
    if isinstance(error, (TimeoutError, socket.timeout)):
        return "timeout"
    if isinstance(error, ssl.SSLError):
        return "tls-error"
    if isinstance(error, ConnectionRefusedError):
        return "connection-refused"
    if isinstance(error, OSError):
        return "socket-error"
    return "probe-error"


def probe(target: ProbeTarget,
          connector: Callable[..., socket.socket] = socket.create_connection,
          tls_wrap: Optional[Callable[..., ContextManager[object]]] = None) -> dict:
    """Probe one endpoint with an injected connector suitable for unit tests."""
    started = time.monotonic()
    connection = None
    try:
        connection = connector((target.host, target.port), timeout=target.timeout)
        if target.transport == "tls":
            context = ssl.create_default_context()
            wrap = tls_wrap or context.wrap_socket
            with wrap(connection, server_hostname=target.host):
                pass
        else:
            with closing(connection):
                pass
    except Exception as error:  # report a stable class, never raw exception data
        return {
            "status": "unavailable",
            "transport": target.transport,
            "host": target.host,
            "port": target.port,
            "error": _error_kind(error),
            "elapsed_ms": round((time.monotonic() - started) * 1000, 3),
        }
    finally:
        # A failed TLS handshake occurs before the wrapped socket's context
        # manager is entered. Keep the raw connector socket bounded as well.
        if connection is not None:
            try:
                connection.close()
            except OSError:
                pass
    return {
        "status": "available",
        "transport": target.transport,
        "host": target.host,
        "port": target.port,
        "elapsed_ms": round((time.monotonic() - started) * 1000, 3),
        "protocol_handshake": False,
        "credentials_used": False,
    }


def _skip_report(reason: str) -> dict:
    return {"status": "skipped", "reason": reason, "credentials_used": False,
            "protocol_handshake": False}


def run_from_environment(output: Optional[Path] = None) -> int:
    if not enabled(os.environ.get("KUNI_TEST_TELEGRAM_PROBE")):
        report = _skip_report("KUNI_TEST_TELEGRAM_PROBE is not 1/true")
        print(json.dumps(report, sort_keys=True))
        if output:
            output.parent.mkdir(parents=True, exist_ok=True)
            output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        return SKIP_RETURN_CODE
    try:
        host = os.environ.get("KUNI_TELEGRAM_PROBE_HOST", "")
        target = target_from_values(host, os.environ.get("KUNI_TELEGRAM_PROBE_PORT", "443"),
                                    os.environ.get("KUNI_TELEGRAM_PROBE_TIMEOUT", "5"),
                                    os.environ.get("KUNI_TELEGRAM_PROBE_TRANSPORT", "tls"))
    except ProbeConfigurationError as error:
        report = {"status": "configuration-error", "error": str(error), "credentials_used": False}
        print(json.dumps(report, sort_keys=True))
        if output:
            output.parent.mkdir(parents=True, exist_ok=True)
            output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        return 1
    report = probe(target)
    if output:
        output.parent.mkdir(parents=True, exist_ok=True)
        output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, sort_keys=True))
    return 0 if report["status"] == "available" else 1


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, help="Write the redacted JSON report to this path")
    arguments = parser.parse_args()
    return run_from_environment(arguments.output)


if __name__ == "__main__":
    raise SystemExit(main())
