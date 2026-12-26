#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run board-check.sh on a pty that plays the board's console."""

import os
import pathlib
import pty
import shutil
import signal
import subprocess
import tempfile
import threading
import time
import tty
import unittest

SCRIPT = pathlib.Path(__file__).with_name("board-check.sh")
NAMES = ["plain", "twice", "a.*b [x]: y", "twice", "a.*b [x]", "flow", "trailing "]
BEGIN = "\r\nRTMux syscall-testing: BEGIN\r\n"
PASSES = "".join(f"  PASS  {n}\r\n" for n in NAMES).replace("  PASS  flow", "\x13\x11  PASS  flow")
END = "RTMux syscall-testing: PASS\r\n"
TABLE = "| case | reason | failing output | PB-ID |\n| --- | --- | --- | --- |\n"


class BoardCheckTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = pathlib.Path(tmp.name)
        self.out = self.root / "build/board/duo"
        self.out.mkdir(parents=True)
        (self.root / "scripts").mkdir()
        (self.root / "docs").mkdir()
        shutil.copy(SCRIPT, self.root / "scripts")
        (self.out / "qemu-tests.txt").write_text("\n".join(["# header", *NAMES, ""]))
        (self.out / "summary.txt").write_text("stale\n")

    def exclude(self, *cases):
        rows = "".join(f"| {c} | why | output | - |\n" for c in cases)
        (self.root / "docs/board-duo-exclusions.md").write_text(TABLE + rows)

    def run_board(self, *chunks, unplug=False, timeout=20):
        """Play chunks once the script listens; return its status and output."""
        master, slave = pty.openpty()
        tty.setraw(slave)
        proc = subprocess.Popen(
            [self.root / "scripts/board-check.sh", "--timeout", str(timeout), "duo",
             os.ttyname(slave)],
            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        watchdog = threading.Timer(timeout + 10, proc.kill)
        watchdog.start()
        head = proc.stdout.readline()
        if "listening" in head:
            for chunk in chunks:
                os.write(master, chunk.encode())
                time.sleep(0.05)
        if unplug:
            os.close(master)
        # Not communicate(): it can lose what readline() has read ahead.
        with proc:
            output = head + proc.stdout.read()
        watchdog.cancel()
        os.close(slave)
        if not unplug:
            os.close(master)
        self.assertNotEqual(proc.returncode, -signal.SIGKILL, f"no exit within {timeout + 10} s")
        return proc.returncode, output

    def summary(self):
        return (self.out / "summary.txt").read_text().splitlines()

    def assert_counts(self, passed, failed, excluded):
        self.assertEqual(self.summary()[-1],
                         f"total 7 pass {passed} fail {failed} excluded {excluded}")

    def assert_no_verdict(self, result, reason):
        self.assertEqual(result[0], 2, result[1])
        self.assertIn(reason, result[1])
        self.assertFalse((self.out / "summary.txt").exists())

    def test_pass(self):
        rc, output = self.run_board(BEGIN + PASSES + END)
        self.assertEqual(rc, 0, output)
        self.assertEqual(self.summary(), [f"{n.rstrip()} PASS" for n in NAMES]
                         + ["total 7 pass 7 fail 0 excluded 0"])
        self.assertEqual((self.out / "check.log").read_bytes(), (BEGIN + PASSES + END).encode())

    def test_split_marker(self):
        self.assertEqual(self.run_board(BEGIN + PASSES + END[:20], END[20:])[0], 0)

    def test_missing_pass_line(self):
        for name in ("plain", "twice"):
            log = PASSES.replace(f"  PASS  {name}\r\n", "", 1)
            self.assertEqual(self.run_board(BEGIN + log + END)[0], 1)
            self.assert_counts(6, 1, 0)

    def test_fail_line_beats_pass_lines(self):
        log = PASSES + "  FAIL  a.*b [x]: y: detail: more\r\n"
        rc, output = self.run_board(BEGIN + log + END)
        self.assertEqual(rc, 1, output)
        self.assertIn("a.*b [x]: y FAIL", self.summary())
        self.assert_counts(6, 1, 0)

    def test_fail_line_without_detail(self):
        rc, output = self.run_board(BEGIN + PASSES + "  FAIL  plain: \r\n" + END)
        self.assertEqual(rc, 1, output)
        self.assert_counts(6, 1, 0)

    def test_marker_inside_line(self):
        log = (PASSES + "  FAIL  other: RTMux syscall-testing: BEGIN\r\n"
               "  FAIL  other: RTMux syscall-testing: PASS\r\n  FAIL  plain: x\r\n")
        rc, output = self.run_board(BEGIN + log + END)
        self.assertEqual(rc, 1, output)
        self.assert_counts(6, 1, 0)

    def test_unlisted_failure_does_not_count(self):
        log = PASSES + "  FAIL  other: detail\r\n" + END.replace("PASS", "FAIL")
        rc, output = self.run_board(BEGIN + log)
        self.assertEqual(rc, 0, output)
        self.assertIn("  FAIL  other: detail", output)

    def test_exclusion_covers_one_occurrence(self):
        log = PASSES.replace("  PASS  twice\r\n", "")
        self.exclude("`twice`")
        self.assertEqual(self.run_board(BEGIN + log + END)[0], 1)
        self.assert_counts(5, 1, 1)
        self.exclude("`twice`", "twice")
        self.assertEqual(self.run_board(BEGIN + log + END)[0], 0)
        self.assert_counts(5, 0, 2)

    def test_surplus_fail_beats_exclusion(self):
        self.exclude("plain")
        log = PASSES.replace("  PASS  plain\r\n", "  FAIL  plain: a\r\n  FAIL  plain: b\r\n")
        self.assertEqual(self.run_board(BEGIN + log + END)[0], 1)
        self.assert_counts(6, 1, 0)

    def test_malformed_exclusions(self):
        (self.root / "docs/board-duo-exclusions.md").write_text(TABLE + "| plain | why | - |\n")
        self.assert_no_verdict(self.run_board(), "needs 4 filled cells")

    def test_reboot_during_suite(self):
        result = self.run_board(BEGIN + "  PASS  plain\r\n" + BEGIN + PASSES + END)
        self.assert_no_verdict(result, "started 2 times")

    def test_unexpected_error(self):
        (self.out / "check.log").mkdir()
        self.assert_no_verdict(self.run_board(), "IsADirectoryError")

    def test_summary_is_directory(self):
        (self.out / "summary.txt").unlink()
        (self.out / "summary.txt").mkdir()
        rc, output = self.run_board()
        self.assertEqual(rc, 2, output)
        self.assertIn("IsADirectoryError", output)

    def test_no_verdict(self):
        self.assert_no_verdict(self.run_board(PASSES + END), "already running")

    def test_timeout(self):
        self.assert_no_verdict(self.run_board(BEGIN + PASSES, timeout=1), "within 1 s")

    def test_unplugged(self):
        result = self.run_board(BEGIN + PASSES, unplug=True)
        self.assert_no_verdict(result, "no verdict")

    def test_bad_list(self):
        tests = self.out / "qemu-tests.txt"
        for text in ("", "# header\n", "plain\n"):
            tests.write_text(text)
            self.assert_no_verdict(self.run_board(), "needs a '#' header line")
        tests.unlink()
        self.assert_no_verdict(self.run_board(), "No such file")


if __name__ == "__main__":
    unittest.main()
