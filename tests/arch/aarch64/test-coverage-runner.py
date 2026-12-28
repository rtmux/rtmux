#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Reject false-positive coverage evidence, including truncated/contradictory runs."""
import importlib.util
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[3]
SPEC = importlib.util.spec_from_file_location('coverage', ROOT / 'scripts/check-pi3-coverage.py')
COVERAGE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(COVERAGE)
RUNNER = COVERAGE.runner


class CoverageTests(unittest.TestCase):
    def validate(self, data, actual=0, **kwargs):
        return RUNNER.validate_output('fixture', data, actual, require_summary=True, **kwargs)

    def test_control_characters_from_tcflow(self):
        result = self.validate(b'\x13\x11  PASS  tcflow\r\n=== Results: 1 tests, 1 passed, 0 failed, 0 gap, 0 skipped ===\r\n')
        self.assertEqual(result['passed_assertions'], ['tcflow'])

    def test_banner_or_truncated_output(self):
        for data in (b'=== RTMux Syscall Conformance Test Suite ===', b'  PASS  first\n'):
            with self.assertRaises(RuntimeError):
                self.validate(data)

    def test_failure_despite_zero_exit(self):
        with self.assertRaises(RuntimeError):
            self.validate(b'=== Results: 2 tests, 1 passed, 1 failed, 0 gap, 0 skipped ===')

    def test_missing_assertions(self):
        with self.assertRaises(RuntimeError):
            self.validate(b'  PASS  one\n=== Results: 2 tests, 2 passed, 0 failed, 0 gap, 0 skipped ===')

    def test_nonzero_exit_despite_success_text(self):
        with self.assertRaises(RuntimeError):
            self.validate(b'  PASS  one\n=== Results: 1 tests, 1 passed, 0 failed, 0 gap, 0 skipped ===', actual=1)

    def test_trace_control_records_are_not_syscall_coverage(self):
        control = b'tracelogger: buf 0 ev 0 header=0x401 d=0,0,0\ntracelogger: PASS\n'
        with self.assertRaises(RuntimeError):
            RUNNER.validate_output('trace', control, 0, required_trace_classes=[2])
        kcall = b'tracelogger: buf 0 ev 1 header=0x881 d=1,2,3\n'
        r = RUNNER.validate_output('trace', control + kcall, 0, required_trace_classes=[2])
        self.assertEqual(r['trace_class_counts'], {'2': 1})

    def test_gap_and_skip_are_not_passes(self):
        for suffix in (b'1 gap, 0 skipped', b'0 gap, 1 skipped'):
            with self.assertRaises(RuntimeError):
                self.validate(b'  PASS  one\n=== Results: 1 tests, 1 passed, 0 failed, ' + suffix + b' ===')

    def test_only_declared_platform_skips(self):
        data = (b'  PASS  one\n  SKIP  rename on ext4 (no LKL ext4 mount)\n'
                b'=== Results: 1 tests, 1 passed, 0 failed, 0 gap, 1 skipped ===')
        allowed = COVERAGE.conformance()['allowed_skips']
        self.validate(data, allowed_skips=allowed)
        pci = data.replace(b'rename on ext4 (no LKL ext4 mount)', b'pci_owner (no /dev/pci)')
        self.validate(pci, allowed_skips=allowed)
        with self.assertRaises(RuntimeError):
            self.validate(pci.replace(b'no /dev/pci', b'no PCI bridge enumerated'), allowed_skips=allowed)
        with self.assertRaises(RuntimeError):
            self.validate(data)
        with self.assertRaises(RuntimeError):
            self.validate(data.replace(b'rename on ext4', b'native mmap'), allowed_skips=allowed)
        with self.assertRaises(RuntimeError):
            self.validate(data.replace(b'1 skipped', b'0 skipped'), allowed_skips=allowed)

    def test_devmem_skips_only_above_4g(self):
        data = (b'  PASS  one\n'
                b'  SKIP  /dev/mem over RAM above 4 GiB is refused (no RAM above 4 GiB)\n'
                b'  SKIP  /dev/mem size covers RAM above 4 GiB (no RAM above 4 GiB)\n'
                b'=== Results: 1 tests, 1 passed, 0 failed, 0 gap, 2 skipped ===')
        allowed = COVERAGE.conformance()['allowed_skips']
        self.validate(data, allowed_skips=allowed)
        with self.assertRaises(RuntimeError):
            self.validate(data.replace(b'over RAM above 4 GiB', b'over the kernel image'), allowed_skips=allowed)
        with self.assertRaises(RuntimeError):
            self.validate(data.replace(b'no RAM above 4 GiB', b'no /dev/mem'), allowed_skips=allowed)

    def test_numbered_serial_input(self):
        data = b'serial-inject: 0 78\r\nserial-inject: 1 04\r\n'
        self.assertEqual(RUNNER.serial_bytes(data, 0), b'x\x04')
        self.assertEqual(RUNNER.serial_bytes(data, 1), b'\x04')
        self.assertEqual(RUNNER.serial_bytes(data, 2), b'')
        self.assertEqual(RUNNER.serial_bytes(data[:-1], 0), b'x')
        self.assertEqual(RUNNER.serial_bytes(b'login: ' + data, 0), b'x\x04')
        with self.assertRaises(RuntimeError):
            RUNNER.serial_bytes(b'serial-inject: 1 78\n', 0)

    def test_getty_echo_waits_for_the_whole_request(self):
        data = (b'getty retake begin\r\nserial-inject: 10 72\r\n'
                b'serial-inject: 11 6f\r\nserial-inject: 12 04\r\n')
        for end in range(len(data)):
            self.assertEqual(RUNNER.serial_bytes(data[:end], 10), b'')
        self.assertEqual(RUNNER.serial_bytes(data, 10), b'ro\x04')
        self.assertEqual(RUNNER.serial_bytes(data + b'ro', 13), b'')
        with self.assertRaises(RuntimeError):
            RUNNER.serial_bytes(data.replace(b'serial-inject: 11 6f\r\n', b''), 10)

    def test_getty_missing_eof_request(self):
        data = (b'getty retake begin\r\nserial-inject: 10 72\r\n'
                b'serial-inject: 11 6f\r\nserial-rinject: 12 04\r\n')
        self.assertEqual(RUNNER.serial_bytes(data, 10), b'')
        with self.assertRaises(RuntimeError):
            RUNNER.serial_bytes(data + b'getty retake end\r\n', 10)
        with self.assertRaises(RuntimeError):
            RUNNER.serial_bytes(data + b'getty retake end\r\nserial-inject: 12 04\r\n', 10)

    def test_no_quarantine_remains(self):
        forbidden = COVERAGE.conformance()['forbidden']
        data = b'  PASS  one\n=== Results: 1 tests, 1 passed, 0 failed, 0 gap, 0 skipped ===\n'
        self.validate(data, forbidden=forbidden)
        with self.assertRaises(RuntimeError):
            self.validate(data + b'  SKIP  spawn_concurrent (old quarantine)\n', forbidden=forbidden)


if __name__ == '__main__':
    unittest.main()
