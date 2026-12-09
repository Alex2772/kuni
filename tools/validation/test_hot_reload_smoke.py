import json
from pathlib import Path
import sys
import tempfile
import unittest

from hot_reload_smoke import run_smoke, SmokeFailure


FAKE_APP = r'''
from pathlib import Path
import threading
import sys
import time
config = Path("config.toml")
assert "telegram_enabled = false" in config.read_text()
print("config.toml loaded", flush=True)
print("Bot is up and running.", flush=True)
done = threading.Event()
def wait_input():
    sys.stdin.readline()
    done.set()
threading.Thread(target=wait_input, daemon=True).start()
while not done.wait(0.01):
    if "KuniReloaded" in config.read_text():
        print("config.toml updated - reloading", flush=True)
        print("config.toml loaded", flush=True)
        done.wait()
'''


class HotReloadSmokeTests(unittest.TestCase):
    def test_real_child_readiness_reload_and_graceful_exit(self):
        with tempfile.TemporaryDirectory() as directory:
            report = run_smoke([sys.executable, "-u", "-c", FAKE_APP], Path(directory), 2, 1)
            self.assertEqual(report["status"], "passed")
            self.assertEqual(report["exit_code"], 0)
            self.assertEqual(report["cleanup"], "stdin-newline")
            self.assertIn("reloading", (Path(directory) / "hot-reload.log").read_text())

    def test_early_crash_is_a_failure(self):
        with tempfile.TemporaryDirectory() as directory:
            with self.assertRaises(SmokeFailure):
                run_smoke([sys.executable, "-c", "raise SystemExit(23)"], Path(directory), 1, 0.2)
            report = json.loads((Path(directory) / "hot-reload.json").read_text())
            self.assertEqual(report["status"], "failed")
            self.assertEqual(report["exit_code"], 23)

    def test_missing_reload_times_out_and_reaps_child(self):
        with tempfile.TemporaryDirectory() as directory:
            command = [sys.executable, "-u", "-c",
                       'print("Bot is up and running.", flush=True); input()']
            with self.assertRaisesRegex(SmokeFailure, "successful configuration reload"):
                run_smoke(command, Path(directory), 0.25, 1)
            report = json.loads((Path(directory) / "hot-reload.json").read_text())
            self.assertIsInstance(report["exit_code"], int)
            self.assertEqual(report["cleanup"], "stdin-newline")

    def test_reload_error_does_not_count_as_success(self):
        broken = FAKE_APP.replace('print("config.toml loaded", flush=True)\n        done.wait()',
                                 'print("invalid config", flush=True)\n        done.wait()')
        with tempfile.TemporaryDirectory() as directory:
            with self.assertRaisesRegex(SmokeFailure, "successful configuration reload"):
                run_smoke([sys.executable, "-u", "-c", broken], Path(directory), 0.25, 1)

    def test_unresponsive_child_is_terminated_and_is_failure(self):
        with tempfile.TemporaryDirectory() as directory:
            with self.assertRaisesRegex(SmokeFailure, "application readiness"):
                run_smoke([sys.executable, "-c", "import time; time.sleep(60)"],
                          Path(directory), 0.2, 0.2)
            report = json.loads((Path(directory) / "hot-reload.json").read_text())
            self.assertEqual(report["cleanup"], "terminated")
            self.assertIsInstance(report["exit_code"], int)


if __name__ == "__main__":
    unittest.main()
