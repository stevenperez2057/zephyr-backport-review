"""Checks for the runner. The real C comparison is run separately."""
import hashlib
import io
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import review


class InputTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.cache = Path(temp.name)

    def test_offline_never_opens_network(self):
        with patch("review.urlopen") as fetch:
            with self.assertRaisesRegex(ValueError, "Source missing"):
                review.read_source(self.cache, "base", offline=True)
            fetch.assert_not_called()

    def test_verified_download_then_cache_hit(self):
        content = b"unit test data"
        pin = ("a" * 40, hashlib.sha256(content).hexdigest())
        with patch.dict(review.REVISIONS, {"test": pin}):
            with patch("review.urlopen", return_value=io.BytesIO(content)) as fetch:
                self.assertEqual(review.read_source(self.cache, "test"), content)
                self.assertEqual(review.read_source(self.cache, "test", True), content)
                fetch.assert_called_once_with(
                    f"https://raw.githubusercontent.com/nrfconnect/sdk-zephyr/{pin[0]}/"
                    "subsys/net/lib/websocket/websocket.c", timeout=20)

    def test_bad_download_is_never_cached(self):
        with patch("review.urlopen", return_value=io.BytesIO(b"broken")):
            with self.assertRaisesRegex(ValueError, "Refusing to compile"):
                review.read_source(self.cache, "head")
        self.assertEqual(list(self.cache.iterdir()), [])

    def test_local_cache_is_verified(self):
        sha = review.REVISIONS["fix"][0]
        (self.cache / f"{sha}.c").write_bytes(b"modified")
        with self.assertRaisesRegex(ValueError, "Refusing to compile"):
            review.read_source(self.cache, "fix", offline=True)

    def test_extraction_preserves_text_and_guards(self):
        block = (b"#if !defined(CONFIG_NET_TEST)\nstatic int sendmsg_all(void) {}\n"
                 b"#endif\nstatic int websocket_prepare_and_send(void) {}\n"
                 b"int websocket_send_msg(void) {}\n")
        source = b"/* prefix */\n" + block + b"static uint32_t websocket_opcode2flag(int x)"
        self.assertEqual(review.send_path(source), block)
        for malformed in (source + source, source[35:], source.replace(b"int websocket_send_msg", b"void f")):
            with self.subTest(malformed=malformed), self.assertRaises(ValueError):
                review.send_path(malformed)


class OutputTests(unittest.TestCase):
    def run_text(self, text, code=0):
        return review.parse_run(subprocess.CompletedProcess(["demo"], code, text, ""))

    def setUp(self):
        self.cases = "".join(f"CASE {name} PASS\n" for name in review.CASES)
        self.timing = "SOCKET 41 0 40 -110\n"

    def test_measurements_are_parsed(self):
        cases, metrics, failed = self.run_text(self.cases + self.timing)
        self.assertEqual(metrics["elapsed_ms"], 41)
        self.assertEqual(set(cases), set(review.CASES))
        self.assertEqual(failed, set())

    def test_truncated_duplicate_or_malformed_output_cannot_pass(self):
        for extra in ("", self.timing * 2, "SOCKET x 0 40 -110\n",
                      self.timing + "CASE short_writes PASS\n"):
            with self.subTest(extra=extra), self.assertRaises(ValueError):
                self.run_text(self.cases + extra)
        with self.assertRaises(ValueError):
            self.run_text(self.timing)

    def test_crash_cannot_count_as_an_expected_failure(self):
        output = self.cases.replace("PASS", "FAIL", 1) + self.timing
        with self.assertRaisesRegex(ValueError, "Unexpected process exit"):
            self.run_text(output, code=-11)


if __name__ == "__main__":
    unittest.main()
