#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run board-check.sh on a pty that plays the board's console."""

import fcntl
import os
import pathlib
import pty
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import termios
import threading
import time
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

    def logged(self, data, wait=10):
        """Whether check.log holds just data within wait seconds."""
        log = self.out / "check.log"
        deadline = time.monotonic() + wait
        while time.monotonic() < deadline:
            if log.is_file() and log.read_bytes() == data:
                return True
            time.sleep(0.01)
        return False

    def use_k3(self):
        """Point the test at the K3's list."""
        self.out = self.root / "build/board/k3"
        self.out.mkdir(parents=True)
        (self.out / "qemu-tests.txt").write_text("\n".join(["# header", *NAMES, ""]))
        (self.out / "summary.txt").write_text("stale\n")

    def run_board(self, *chunks, unplug=False, timeout=20, lock=False, cwd=None, env=None,
                  board="duo", send=None):
        """Play chunks once the script listens; return its status and output.
        Each chunk after the first waits until the script has logged the ones
        before, so that it reads them apart; unplug waits for all of them. With
        lock, hold the port's lock as picocom does. With cwd, run there and
        name the port relative to it. env adds to the environment, which has
        PYTHON set to this Python. With send, pass it as --send, and expect
        just that line on the port, before the first chunk: U-Boot prints
        nothing until its booti arrives."""
        master, slave = pty.openpty()
        if lock:
            fcntl.flock(slave, fcntl.LOCK_EX)
            attr = termios.tcgetattr(slave)
        port = os.ttyname(slave)
        proc = subprocess.Popen(
            [self.root / "scripts/board-check.sh", "--timeout", str(timeout),
             *(["--send", send] if send is not None else []), board,
             os.path.relpath(port, cwd) if cwd else port],
            cwd=cwd, env={**os.environ, "PYTHON": sys.executable, **(env or {})},
            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        watchdog = threading.Timer(timeout + 10, proc.kill)
        watchdog.start()
        head = proc.stdout.readline()
        written = b""
        stalled = False
        want = (send + "\r").encode() if send is not None else b""
        sent = b""
        if "listening" in head:
            end = time.monotonic() + 5
            while len(sent) < len(want) and time.monotonic() < end:
                if select.select([master], [], [], 0.1)[0]:
                    sent += os.read(master, len(want) - len(sent))
            for chunk in chunks:
                if written and not self.logged(written):
                    stalled = True
                    proc.kill()
                    break
                os.write(master, chunk.encode())
                written += chunk.encode()
                time.sleep(0.05)
        if unplug:
            if written and not self.logged(written):
                stalled = True
            os.close(master)
        # Not communicate(): it can lose what readline() has read ahead.
        with proc:
            output = head + proc.stdout.read()
        watchdog.cancel()
        changed = lock and termios.tcgetattr(slave) != attr
        reopen = None
        if lock:
            try:
                os.close(os.open(os.ttyname(slave), os.O_RDONLY | os.O_NOCTTY))
            except OSError as e:
                reopen = e
        echo = b""
        if not unplug:
            os.set_blocking(master, False)
            try:
                echo = os.read(master, 65536)
            except BlockingIOError:
                pass
            os.close(master)
        os.close(slave)
        self.assertFalse(stalled, f"the script did not log {written!r}: {output}")
        self.assertFalse(changed, "the script changed the settings of a locked port")
        self.assertIsNone(reopen, "the script left a locked port exclusive")
        if "listening" in head:
            self.assertEqual(sent, want, "the --send line did not come before the console output")
        self.assertEqual(echo, b"", "the script wrote more than --send to the board")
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
        self.assertIn("may be of a.*b [x]: y or a.*b [x]; counted for a.*b [x]: y", output)

    def test_ambiguous_fail_line(self):
        log = PASSES + "  FAIL  a.*b [x]: y: detail\r\n"
        self.exclude("`a.*b [x]: y`")
        self.assert_no_verdict(self.run_board(BEGIN + log + END), "the verdict depends")
        self.exclude("`a.*b [x]: y`", "`a.*b [x]`")
        rc, output = self.run_board(BEGIN + log + END)
        self.assertEqual(rc, 0, output)
        self.assert_counts(6, 0, 1)
        self.assertNotIn("is unused", output)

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
        for row in ("| plain | why | - |\n", "| plain | why | output | - |\n| twice\n",
                    "| plain | why | output | - | extra\n"):
            (self.root / "docs/board-duo-exclusions.md").write_text(TABLE + row)
            self.assert_no_verdict(self.run_board(), "needs 4 filled cells")

    def test_row_without_trailing_pipe(self):
        row = "| plain | why | output | -\n"
        (self.root / "docs/board-duo-exclusions.md").write_text(TABLE + row)
        log = PASSES.replace("  PASS  plain\r\n", "")
        rc, output = self.run_board(BEGIN + log + END)
        self.assertEqual(rc, 0, output)
        self.assert_counts(6, 0, 1)

    def test_row_after_table(self):
        rows = "| plain | why | output | - |\n\n| twice | why | output | - |\n"
        (self.root / "docs/board-duo-exclusions.md").write_text(TABLE + rows)
        self.assert_no_verdict(self.run_board(), ":5: row outside the table")

    def test_exclusion_not_in_list(self):
        self.exclude("plain", "`a.*b [x]: z`")
        self.assert_no_verdict(self.run_board(), ":4: `a.*b [x]: z` is not in")
        self.exclude("twice", "twice", "`twice`")
        self.assert_no_verdict(self.run_board(), ":5: more rows for `twice`")

    def test_unused_exclusion(self):
        self.exclude("plain", "twice", "twice")
        log = PASSES.replace("  PASS  twice\r\n", "", 1)
        rc, output = self.run_board(BEGIN + log + END)
        self.assertEqual(rc, 0, output)
        self.assert_counts(6, 0, 1)
        unused = [line for line in output.splitlines() if "is unused" in line]
        self.assertEqual(unused, [
            f"board-check: {n} passed, so one of its rows in docs/board-duo-exclusions.md is unused"
            for n in ("plain", "twice")])

    def test_skip_and_gap_lines(self):
        log = PASSES.replace("  PASS  plain\r\n", "  SKIP  plain (one (hart))\r\n").replace(
            "  PASS  a.*b [x]\r\n", "  GAP   a.*b [x] (A-1: E)\r\n")
        rc, output = self.run_board(BEGIN + log + "  SKIP  other (r)\r\n" + END)
        self.assertEqual(rc, 1, output)
        self.assertIn("FAIL: plain\n  SKIP  plain (one (hart))\nFAIL: a.*b [x]\n"
                      "  GAP   a.*b [x] (A-1: E)\nboard-check: the suite", output)

    def test_relative_port(self):
        rc, output = self.run_board(BEGIN + PASSES + END, cwd="/dev")
        self.assertEqual(rc, 0, output)

    def test_relative_python(self):
        (self.root / "bin").mkdir()
        (self.root / "bin/python").symlink_to(sys.executable)
        path = f"{self.root / 'bin'}{os.pathsep}{os.environ.get('PATH', '')}"
        for env in ({"PYTHON": "../bin/python"}, {"PYTHON": "python", "PATH": path}):
            rc, output = self.run_board(BEGIN + PASSES + END, cwd=self.root / "build", env=env)
            self.assertEqual(rc, 0, output)

    def test_laps(self):
        for lap in ("lap={} BEGIN\r\n", "lap={} BEGIN --env\r\n"):
            log = "".join(lap.format(n) + PASSES + f"lap={n} PASS\r\n" for n in (1, 2))
            self.assert_no_verdict(self.run_board(BEGIN + log + END), "rtmux.laps is set")
        log = "".join(f"lap={n} could not restore the starting scheduling\r\nlap={n} FAIL\r\n"
                      for n in (1, 2)) + "laps=2 cumulative_failures=2\r\n"
        self.assert_no_verdict(self.run_board(BEGIN + log + END.replace("PASS", "FAIL")),
                               "rtmux.laps is set")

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

    def test_bad_timeout(self):
        bad = [["--timeout", t, "duo", "/dev/null"] for t in ("0", "00", "010", "1s", "")]
        bad += [["duo", "/dev/null", "--timeout"], ["--bogus", "duo", "/dev/null"],
                ["duo", "/dev/null", "extra"]]
        for args in bad:
            (self.out / "summary.txt").write_text("stale\n")
            proc = subprocess.run([self.root / "scripts/board-check.sh", *args],
                                  text=True, capture_output=True, timeout=10)
            self.assertEqual(proc.returncode, 2, proc.stderr)
            self.assertTrue(proc.stderr.startswith("usage:"), proc.stderr)
            self.assertFalse((self.out / "summary.txt").exists(), args)

    def test_bad_board(self):
        proc = subprocess.run([self.root / "scripts/board-check.sh", "vax", "/dev/null"],
                              text=True, capture_output=True, timeout=10)
        self.assertEqual(proc.returncode, 2, proc.stderr)
        self.assertTrue(proc.stderr.startswith("usage:"), proc.stderr)

    def test_k3_rate(self):
        self.use_k3()
        rc, output = self.run_board(BEGIN + PASSES + END, board="k3")
        self.assertEqual(rc, 0, output)
        self.assertIn("at 115200 baud", output)
        self.assert_counts(7, 0, 0)

    def test_send(self):
        self.use_k3()
        line = "booti ${kernel_addr_r} ${ramdisk_addr_r}:${initrd_size} ${fdt_addr_r}"
        rc, output = self.run_board(BEGIN + PASSES + END, board="k3", send=line)
        self.assertEqual(rc, 0, output)
        self.assertIn("sending the boot command", output)
        self.assert_counts(7, 0, 0)

    def test_send_refused(self):
        for args in (["--send"], ["--send", ""], ["--send", "--timeout"], ["--send", "-h"],
                     ["--send", "setenv a b\rbooti"], ["--send", "setenv a b\nbooti"],
                     ["--send", "booti\x03"]):
            proc = subprocess.run([self.root / "scripts/board-check.sh", "duo", "/dev/null",
                                   *args], text=True, capture_output=True, timeout=10)
            self.assertEqual(proc.returncode, 2, proc.stderr)
            self.assertTrue(proc.stderr.startswith("usage:"), proc.stderr)

    def test_no_python(self):
        proc = subprocess.run([self.root / "scripts/board-check.sh", "duo", "/dev/null"],
                              env=dict(os.environ, PYTHON="/nonexistent/python3"),
                              text=True, capture_output=True, timeout=10)
        self.assertEqual(proc.returncode, 2, proc.stderr)
        self.assertIn("no verdict: /nonexistent/python3 not found", proc.stderr)
        self.assertFalse((self.out / "summary.txt").exists())

    def test_port_locked(self):
        self.assert_no_verdict(self.run_board(timeout=1, lock=True), "has the port locked")

    def test_timeout(self):
        self.assert_no_verdict(self.run_board(BEGIN + PASSES, timeout=1), "within 1 s")

    def test_unplugged(self):
        result = self.run_board(BEGIN + PASSES, unplug=True)
        self.assert_no_verdict(result, "no verdict")
        self.assertRegex(result[1], "the device is gone|Input/output error")

    def test_bad_list(self):
        tests = self.out / "qemu-tests.txt"
        for text in ("", "# header\n", "plain\n"):
            tests.write_text(text)
            self.assert_no_verdict(self.run_board(), "needs a '#' header line")
        tests.unlink()
        self.assert_no_verdict(self.run_board(), "No such file")


if __name__ == "__main__":
    unittest.main()
