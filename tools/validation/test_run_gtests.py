from pathlib import Path
import tempfile
import unittest

from run_gtests import read_result


class GTestResultTests(unittest.TestCase):
    def result(self, body: str, mode: str = "local") -> int:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "gtest.xml"
            path.write_text(f"<testsuites><testsuite>{body}</testsuite></testsuites>", encoding="utf-8")
            return read_result(path, mode)

    def test_success_has_executed_cases(self):
        self.assertEqual(self.result('<testcase name="checked" status="run"/>'), 0)

    def test_empty_suite_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "zero tests"):
            self.result("")

    def test_all_local_skipped_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "All local"):
            self.result('<testcase name="gated"><skipped/></testcase>')

    def test_all_live_skipped_is_ctest_skip(self):
        self.assertEqual(self.result('<testcase name="gated"><skipped/></testcase>', "live"), 77)

    def test_failure_and_error_are_rejected(self):
        for kind in ("failure", "error"):
            with self.assertRaisesRegex(ValueError, "failures"):
                self.result(f'<testcase name="bad"><{kind}/></testcase>')


if __name__ == "__main__":
    unittest.main()
