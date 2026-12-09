import json
from pathlib import Path
import socket
import tempfile
import unittest
from unittest.mock import patch

from telegram_probe import ProbeConfigurationError, ProbeTarget, enabled, probe, run_from_environment, target_from_values


class FakeSocket:
    def __init__(self):
        self.closed = False

    def close(self):
        self.closed = True


class FailingTlsContext:
    def __enter__(self):
        raise OSError("private TLS failure details")

    def __exit__(self, *_):
        return False


class TelegramProbeTests(unittest.TestCase):
    def test_gate_is_strict_and_default_denied(self):
        self.assertFalse(enabled(None))
        self.assertFalse(enabled("yes"))
        self.assertTrue(enabled("1"))
        self.assertTrue(enabled(" TRUE "))

    def test_target_rejects_unsafe_or_unbounded_values(self):
        for values in (("", 443, 5, "tls"), ("bad host", 443, 5, "tls"),
                       ("telegram.example", 0, 5, "tls"), ("telegram.example", 443, 0.01, "tls"),
                       ("telegram.example", 443, 5, "udp")):
            with self.assertRaises(ProbeConfigurationError):
                target_from_values(*values)

    def test_tcp_probe_is_read_only_and_closes_connection(self):
        connection = FakeSocket()
        calls = []

        def connector(address, timeout):
            calls.append((address, timeout))
            return connection

        result = probe(target_from_values("dc.example", 443, 2, "tcp"), connector)
        self.assertEqual(result["status"], "available")
        self.assertFalse(result["protocol_handshake"])
        self.assertFalse(result["credentials_used"])
        self.assertEqual(calls, [(('dc.example', 443), 2.0)])
        self.assertTrue(connection.closed)

    def test_dns_or_tcp_failure_is_redacted_to_stable_kind(self):
        def connector(address, timeout):
            raise socket.gaierror("private resolver detail")

        result = probe(target_from_values("dc.example"), connector)
        self.assertEqual(result["status"], "unavailable")
        self.assertEqual(result["error"], "dns-error")
        self.assertNotIn("private resolver", json.dumps(result))

    def test_tls_handshake_failure_closes_raw_socket(self):
        connection = FakeSocket()

        result = probe(target_from_values("dc.example"), lambda *_args, **_kwargs: connection,
                       lambda *_args, **_kwargs: FailingTlsContext())
        self.assertEqual(result["status"], "unavailable")
        self.assertTrue(connection.closed)
        self.assertNotIn("private TLS", json.dumps(result))

    def test_disabled_environment_never_calls_socket(self):
        with patch.dict("os.environ", {}, clear=True), patch("telegram_probe.socket.create_connection") as connector:
            with tempfile.TemporaryDirectory() as directory:
                output = Path(directory) / "report.json"
                self.assertEqual(run_from_environment(output), 77)
                connector.assert_not_called()
                self.assertEqual(json.loads(output.read_text())["status"], "skipped")

    def test_enabled_environment_requires_explicit_host(self):
        with patch.dict("os.environ", {"KUNI_TEST_TELEGRAM_PROBE": "1"}, clear=True):
            with tempfile.TemporaryDirectory() as directory:
                self.assertEqual(run_from_environment(Path(directory) / "report.json"), 1)


if __name__ == "__main__":
    unittest.main()
