#!/usr/bin/env python3
"""Exercise soak trace clock-wrap correlation and incomplete-capture reporting."""

import pathlib
import importlib.util
import subprocess
import sys
import tempfile
import unittest

SCRIPT = pathlib.Path(__file__).with_name("soak-trace-correlate.py")
BASE = """init_qtime: cycles_per_sec=10000000
init_cpuinfo: 1 CPUs, rv64, 10 MHz timebase
smp: 1 harts online
tracelogger: anchor mono_ns=100000000000 rdtime_before=4294967286 rdtime_after=4294967290 slow_ticks=5
critical-task phase=start pid=1 priority=60 period_ns=1000000 budget_ns=115000000
soak: time origin mono_ns=99999000500
lap=1 suite=vfs phase=start mono_ns=99999998000
lap=1 suite=vfs phase=end mono_ns=100000010000
tracelogger: buf 0 ev 0 header=0x401 d=0xfffffff6,0,0xfffffff5
tracelogger: buf 0 ev 1 header=0x88b d=0xfffffffb,0x10001,0x8
tracelogger: buf 1 ev 0 header=0x401 d=0x2,1,1
tracelogger: buf 1 ev 1 header=0x88c d=0x4,0x20001,0xa
soak critical: late episode t_ms=1 deadline_ns=100000000500 worst_ns=5000 periods=3
soak critical: episodes=1
critical-task phase=continuing pid=1 periods=10 misses=0 max_ns=5000 mono_ns=100003000000
tracelogger: capture stopping mono_ns=100004000000
tracelogger: PASS
"""


class CorrelationTest(unittest.TestCase):
    def run_log(self, log):
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "log"
            path.write_text(log)
            return subprocess.run([sys.executable, str(SCRIPT), str(path)], text=True,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def test_wrap_and_uncertainty(self):
        result = self.run_log(BASE)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("completeness unknown", result.stdout)
        self.assertIn("can silently select the wrong epoch", result.stdout)
        self.assertIn("anchor bracket=4 ticks", result.stdout)
        self.assertIn("observed trace timestamps: 99999999500..100000001401 ns", result.stdout)
        self.assertIn("episode loose upper bound=100000000500..100002005500 ns", result.stdout)
        self.assertIn("suite candidate: lap=1 name=vfs", result.stdout)
        self.assertIn("kcall candidate: num=11", result.stdout)
        self.assertIn("kcall candidate: num=12", result.stdout)

    def test_leak_settle_interval_is_a_separate_candidate(self):
        log = BASE.replace(
            "lap=1 suite=vfs phase=end mono_ns=100000010000\n",
            "lap=1 suite=vfs phase=end mono_ns=99999999000\n"
            "lap=1 suite=leak-after-vfs phase=start mono_ns=99999999500\n"
            "lap=1 suite=leak-after-vfs phase=end mono_ns=100003000000\n")
        result = self.run_log(log)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("suite candidate: lap=1 name=vfs\n", result.stdout)
        self.assertIn("observer settle candidate: lap=1 name=leak-after-vfs", result.stdout)

    def test_corrupt_settle_boundary_warns(self):
        log = BASE.replace("lap=1 suite=vfs phase=end mono_ns=100000010000",
                           "lap=1 suite=vfs phase=end mono_ns=100000010000interleaved")
        result = self.run_log(log)
        self.assertEqual(result.returncode, 1)
        self.assertIn("malformed suite boundary", result.stdout)

    def test_trailing_corruption_fails(self):
        for prefix in ("tracelogger: anchor ", "soak: time origin ", "soak critical: late ",
                       "soak critical: episodes=", "critical-task phase=start ",
                       "critical-task phase=continuing ", "tracelogger: capture stopping "):
            line = next(l for l in BASE.splitlines() if l.startswith(prefix))
            result = self.run_log(BASE.replace(line + "\n", line + "interleaved\n"))
            self.assertNotEqual(result.returncode, 0, prefix)

    def test_pass_before_stop_marker_fails(self):
        stop = "tracelogger: capture stopping mono_ns=100004000000\n"
        result = self.run_log(BASE.replace(stop + "tracelogger: PASS\n",
                                           "tracelogger: PASS\n" + stop))
        self.assertEqual(result.returncode, 1)
        self.assertIn("PASS precedes its stop marker", result.stdout)

    def test_loss_and_missing_pass_fail(self):
        for line in ("tracelogger: FAIL lost 1 buffers", "INSTR: dropped 2 events!",
                     "INSTR: dropped 1 buffers!", "tracelogger: FAIL drain did not finish",
                     "tracelogger: FAIL lost 0 buffers before they were drained, "
                     "1 records to a full store"):
            result = self.run_log(BASE + line + "\n")
            self.assertEqual(result.returncode, 1)
            self.assertIn(line, result.stdout)
        result = self.run_log(BASE.replace("tracelogger: PASS\n", ""))
        self.assertEqual(result.returncode, 1)
        self.assertIn("PASS missing", result.stdout)

    def test_invalid_or_unknown_clock_fails(self):
        for log in (BASE.replace("cycles_per_sec=10000000", "cycles_per_sec=0"),
                    BASE.replace("rdtime_after=4294967290", "rdtime_after=1"),
                    BASE.replace("header=0x88b", "header=0x100088b"),
                    BASE.replace("d=0xfffffffb,0x10001,0x8", "d=0xfffffffb,0x10001,0x4"),
                    BASE.replace("phase=end mono_ns=100000010000",
                                 "phase=end mono_ns=99999997000"),
                    BASE + "tracelogger: anchor mono_ns=1 rdtime_before=1 "
                           "rdtime_after=2 slow_ticks=1\n",
                    BASE.replace("d=0xfffffffb,0x10001", "d=0x7ffffff5,0x10001"),
                    BASE.replace("tracelogger: buf 0 ev 0 header=0x401",
                                 "tracelogger: buf 0 ev 0 header=0x400")):
            self.assertEqual(self.run_log(log).returncode, 2)

    def test_anchor_must_precede_critical_start(self):
        lines = BASE.splitlines(keepends=True)
        lines[3], lines[4] = lines[4], lines[3]
        result = self.run_log("".join(lines))
        self.assertEqual(result.returncode, 2)
        self.assertIn("anchor does not precede", result.stderr)

    def test_rt_abuse_start_is_not_a_soak_start(self):
        log = BASE + ("critical-task phase=start pid=9 priority=60 period_ns=1000000 "
                      "periods=3000 budget_ns=115000000\n")
        result = self.run_log(log)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_requires_one_configured_and_online_hart(self):
        for log in (BASE.replace("init_cpuinfo: 1 CPUs", "init_cpuinfo: 2 CPUs"),
                    BASE.replace("smp: 1 harts online", "smp: 2 harts online"),
                    BASE.replace("init_cpuinfo: 1 CPUs, rv64, 10 MHz timebase\n", "")):
            result = self.run_log(log)
            self.assertEqual(result.returncode, 2)
            self.assertIn("one configured hart", result.stderr)
        result = self.run_log(BASE.replace("smp: 1 harts online\n", ""))
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_tracer_must_cover_critical_task(self):
        end = ("critical-task phase=continuing pid=1 periods=10 misses=0 "
               "max_ns=5000 mono_ns=100003000000\n")
        log = BASE.replace(end, "tracelogger: PASS\n" + end).replace(
            "tracelogger: capture stopping mono_ns=100004000000\ntracelogger: PASS\n",
            "tracelogger: capture stopping mono_ns=100004000000\n")
        result = self.run_log(log)
        self.assertEqual(result.returncode, 1)
        self.assertIn("tracer ended before", result.stdout)
        result = self.run_log(BASE.replace("capture stopping mono_ns=100004000000",
                                           "capture stopping mono_ns=100002000000"))
        self.assertEqual(result.returncode, 1)
        self.assertIn("trace stopped before", result.stdout)
        result = self.run_log(BASE.replace("capture stopping mono_ns=100004000000",
                                           "capture stopping mono_ns=100003000000"))
        self.assertEqual(result.returncode, 0, result.stdout)
        result = self.run_log(BASE.replace("tracelogger: capture stopping mono_ns=100004000000\n",
                                           ""))
        self.assertEqual(result.returncode, 1)
        self.assertIn("trace stop timestamp missing", result.stdout)
        result = self.run_log(BASE.replace("tracelogger: capture stopping mono_ns=100004000000\n",
                                           "tracelogger: capture stopping mono_ns=100004000000\n"
                                           "tracelogger: capture stopping mono_ns=100004000000\n"))
        self.assertEqual(result.returncode, 1)
        self.assertIn("multiple trace stop markers", result.stdout)

    def test_episode_deadline_must_be_inside_capture(self):
        for deadline in (99999999999, 100004000001):
            result = self.run_log(BASE.replace("deadline_ns=100000000500",
                                               f"deadline_ns={deadline}"))
            self.assertEqual(result.returncode, 1, result.stdout)
            self.assertIn("episode deadline outside the marked capture window", result.stdout)
        result = self.run_log(BASE.replace("worst_ns=5000 periods=3",
                                          "worst_ns=4000000 periods=3"))
        self.assertEqual(result.returncode, 1)
        self.assertIn("episode wake is later than the critical task end", result.stdout)

    def test_episode_time_matches_origin(self):
        result = self.run_log(BASE.replace("t_ms=1 deadline_ns=", "t_ms=2 deadline_ns="))
        self.assertEqual(result.returncode, 1)
        self.assertIn("episode time does not match", result.stdout)
        result = self.run_log(BASE.replace("soak: time origin mono_ns=99999000500\n", ""))
        self.assertEqual(result.returncode, 2)
        self.assertIn("missing soak time origin", result.stderr)
        result = self.run_log(BASE.replace("soak: time origin mono_ns=99999000500",
                                           "soak: time origin mono_ns=99999000500\n"
                                           "soak: time origin mono_ns=99999000500"))
        self.assertEqual(result.returncode, 2)
        self.assertIn("multiple soak time origins", result.stderr)
        # A pre-origin delta of -0.5 ms truncates to zero in C, not -1.
        result = self.run_log(BASE.replace("mono_ns=99999000500", "mono_ns=100000500500")
                              .replace("t_ms=1 deadline_ns=", "t_ms=0 deadline_ns="))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        result = self.run_log(BASE.replace("mono_ns=99999000500", "mono_ns=100002500500")
                              .replace("t_ms=1 deadline_ns=", "t_ms=-2 deadline_ns="))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_unwrap_requires_control_at_wrap(self):
        spec = importlib.util.spec_from_file_location("soak_trace_correlate", SCRIPT)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        self.assertEqual(module.unwrap(0xc0000000, 0x10), 0xc0000000)
        self.assertEqual(module.unwrap(4, 0x100000001), 0x100000004)
        with self.assertRaises(ValueError):
            module.unwrap(4, 0xfffffff5)

    def test_missing_data_reports_failure(self):
        result = self.run_log(BASE.replace("soak critical: episodes=1", "soak critical: episodes=2"))
        self.assertEqual(result.returncode, 1)
        self.assertIn("episode list incomplete", result.stdout)
        episode = ("soak critical: late episode t_ms=1 deadline_ns=100000000500 "
                   "worst_ns=5000 periods=3\n")
        capped = BASE.replace(episode, episode * 32).replace("soak critical: episodes=1",
                                                              "soak critical: episodes=33")
        result = self.run_log(capped)
        self.assertEqual(result.returncode, 1)
        self.assertIn("reported=33 printed=32", result.stdout)
        result = self.run_log(BASE.replace("lap=1 suite=vfs phase=end mono_ns=100000010000\n", ""))
        self.assertEqual(result.returncode, 1)
        self.assertIn("suite has no end", result.stdout)
        self.assertIn("suite candidate: lap=1 name=vfs", result.stdout)
        result = self.run_log(BASE + "tracelogger: buf incomplete\n")
        self.assertEqual(result.returncode, 1)
        self.assertIn("malformed trace record", result.stdout)
        result = self.run_log(BASE.replace("rdtime_before=4294967286 rdtime_after=4294967290",
                                           "rdtime_before=16 rdtime_after=20")
                              .replace("d=0xfffffff6,0,0xfffffff5", "d=0x11,0,0x10")
                              .replace("d=0xfffffffb,0x10001,0x8",
                                       "d=0xc0000000,0x10001,0x8"))
        self.assertEqual(result.returncode, 1)
        self.assertIn("ordering is ambiguous", result.stdout)
        result = self.run_log(BASE.replace("d=0x2,1,1", "d=0xfffffff7,0,0xfffffff6")
                              .replace("tracelogger: buf 1 ev 1 header=0x88c "
                                       "d=0x4,0x20001,0xa\n", ""))
        self.assertEqual(result.returncode, 1)
        self.assertIn("after the next control", result.stdout)
        result = self.run_log(BASE.replace("lap=1 suite=vfs phase=end",
                                           "lap=1 suite=vfs phase=start mono_ns=99999999000\n"
                                           "lap=1 suite=vfs phase=end"))
        self.assertEqual(result.returncode, 1)
        self.assertIn("duplicate suite start", result.stdout)

    def test_missing_and_duplicate_markers_fail(self):
        cases = (
            (BASE.replace("tracelogger: anchor mono_ns=100000000000 rdtime_before=4294967286 "
                          "rdtime_after=4294967290 slow_ticks=5\n", ""), 2),
            (BASE.replace("critical-task phase=start pid=1 priority=60 period_ns=1000000 "
                          "budget_ns=115000000\n", ""), 2),
            (BASE.replace("tracelogger: buf 0 ev 0 header=0x401 "
                          "d=0xfffffff6,0,0xfffffff5\n", ""), 2),
            (BASE.replace("soak critical: episodes=1\n",
                          "soak critical: episodes=1\nsoak critical: episodes=1\n"), 2),
            (BASE.replace("worst_ns=5000 periods=3", "worst_ns=5000 periods=0"), 2),
            (BASE + "tracelogger: PASS\n", 1),
            (BASE.replace("critical-task phase=continuing pid=1 periods=10 misses=0 "
                          "max_ns=5000 mono_ns=100003000000\n", ""), 1),
            (BASE.replace("cycles_per_sec=10000000", "cycles_per_sec=3000000"), 2),
            (BASE.replace("critical-task phase=start pid=1 priority=60 period_ns=1000000 "
                          "budget_ns=115000000\n",
                          "critical-task phase=start pid=1 priority=60 period_ns=1000000 "
                          "budget_ns=115000000\n" * 2), 2),
            (BASE.replace("critical-task phase=continuing pid=1 periods=10 misses=0 "
                          "max_ns=5000 mono_ns=100003000000\n",
                          "critical-task phase=continuing pid=1 periods=10 misses=0 "
                          "max_ns=5000 mono_ns=100003000000\n" * 2), 1),
        )
        for log, expected in cases:
            with self.subTest(expected=expected, log=log):
                self.assertEqual(self.run_log(log).returncode, expected)

    def test_control_order_and_anchor_distance(self):
        log = BASE.replace("d=0x2,1,1", "d=0x2,0,1")
        result = self.run_log(log)
        self.assertEqual(result.returncode, 1)
        self.assertIn("control timestamps went backwards", result.stdout)
        # The first control can be well-formed yet implausibly far from the anchor.
        log = BASE.replace("d=0xfffffff6,0,0xfffffff5", "d=0xfffffff6,0,0xcffffff5")
        result = self.run_log(log)
        self.assertEqual(result.returncode, 1)
        self.assertIn("clock anchor differ by over 60 seconds", result.stdout)

    def test_multiple_episodes_and_nonoverlap(self):
        later = ("soak critical: late episode t_ms=3 deadline_ns=100002500500 "
                 "worst_ns=5000 periods=1\n")
        log = BASE.replace("soak critical: episodes=1\n",
                           later + "soak critical: episodes=2\n")
        result = self.run_log(log)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        first, second = result.stdout.split("episode 2:", 1)
        self.assertIn("kcall candidate:", first)
        self.assertNotIn("kcall candidate:", second)
        self.assertIn("no observed candidate", second)

    def test_sparse_capture_and_missing_suite_are_explicit(self):
        without_episode = BASE.replace(
            "soak critical: late episode t_ms=1 deadline_ns=100000000500 "
            "worst_ns=5000 periods=3\n", "").replace(
                "soak critical: episodes=1", "soak critical: episodes=0")
        result = self.run_log(without_episode)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("no printed late episodes", result.stdout)

        no_suite = BASE.replace("lap=1 suite=vfs phase=start mono_ns=99999998000\n", "")
        result = self.run_log(no_suite)
        self.assertEqual(result.returncode, 1)
        self.assertIn("suite end without start", result.stdout)
        no_suites = BASE.replace("lap=1 suite=vfs phase=start mono_ns=99999998000\n", "")
        no_suites = no_suites.replace("lap=1 suite=vfs phase=end mono_ns=100000010000\n", "")
        result = self.run_log(no_suites)
        self.assertEqual(result.returncode, 1)
        self.assertIn("no suite boundaries were recorded", result.stdout)
        no_suites_no_episodes = no_suites.replace(
            "soak critical: late episode t_ms=1 deadline_ns=100000000500 "
            "worst_ns=5000 periods=3\n", "")
        no_suites_no_episodes = no_suites_no_episodes.replace(
            "soak critical: episodes=1", "soak critical: episodes=0")
        result = self.run_log(no_suites_no_episodes)
        self.assertEqual(result.returncode, 1)
        self.assertIn("no suite boundaries were recorded", result.stdout)

        sparse = BASE.replace("t_ms=1 deadline_ns=100000000500",
                              "t_ms=3 deadline_ns=100002100000")
        result = self.run_log(sparse)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("episode extends outside observed trace timestamps", result.stdout)
        self.assertIn("no observed candidate", result.stdout)


if __name__ == "__main__":
    unittest.main()
