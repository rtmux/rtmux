#!/usr/bin/env python3
"""Run the shared native RISC-V regression contracts on AArch64 QEMU."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('pi3_runner', ROOT / 'scripts/run-pi3.py')
runner = importlib.util.module_from_spec(spec)
spec.loader.exec_module(runner)

SUITES = ('timers', 'sync', 'printf', 'setjmp', 'signals', 'notifications',
          'capgate', 'trace-negative', 'user-ptr-negative', 'vfs',
          'posix-options', 'gauges')
COVERAGE_CONFIG = {b'CONFIG_ARCH_AARCH64=y', b'CONFIG_PROCESSORS_MAX=4',
                   b'CONFIG_INSTRUMENTATION=y', b'CONFIG_DEBUG_INJECT=y'}
TRACE_PROBES = ('trace-ring', 'syscall-trace', 'irq-trace-latency')

def probe(name, line, *expected, timeout=180, allow_skips=False):
    forbidden = [r'(?m)^  FAIL  ', r'(?m)^[-\w]+: FAIL\b']
    if not allow_skips:
        forbidden.append(r'\bSKIP\b')
    return dict(name=name, line=line, expected=expected, limit=timeout,
                forbidden=forbidden, require_summary='syscall_testing' in line)

def conformance(path='/bin/syscall_testing'):
    # A non-interactive parent matches userland/init on RISC-V. The suite's
    # setsid test must start as a non-process-group-leader.
    step = probe('syscall-conformance', f'/bin/sh -c {path}',
                 *[f'\n[{suite}]\r\n' for suite in SUITES],
                 '  PASS  /dev/mem over the kernel image is refused',
                 "  PASS  /dev/mem over another process's frame is refused",
                 timeout=900, allow_skips=True)
    # Both boards place all RAM below 4 GiB and have no PCI server or LKL ext4.
    step['allowed_skips'] = ('/dev/mem over RAM above 4 GiB is refused (no RAM above 4 GiB)',
                             '/dev/mem size covers RAM above 4 GiB (no RAM above 4 GiB)',
                             'pci_owner (no /dev/pci)',
                             'rename on ext4 (no LKL ext4 mount)',
                             'vi save on ext4 (no LKL ext4 mount)')
    return step



def serial_probe():
    step = probe('serial-unblock',
        "/bin/syscall_testing --serial-unblock-driver /bin/dev-serial-pl011",
        'dev-serial-pl011: READY', 'serial_unblock replacement got the injected byte',
        '0 failed, 0 gap, 0 skipped ===')
    step['serial_input'] = True
    return step

def trace_probe(name, line, classes):
    step = probe(name, line, 'tracelogger: PASS')
    step['required_trace_classes'] = classes
    return step

def native_probes():
    return [
        probe('pi3-registers-runtime', '/bin/pi3-runtime-test', 'pi3-runtime: PASS'),
        probe('fault-recovery', '/bin/syscall_testing --fault-recovery', '0 failed, 0 gap, 0 skipped ==='),
        probe('loader-negative', '/bin/syscall_testing --loader-negative', '0 failed, 0 gap, 0 skipped ==='),
        probe('disconnect-allocation-failure', '/bin/syscall_testing --disconnect-alloc-failure', '0 failed, 0 gap, 0 skipped ==='),
        probe('posix-cap-boundary', '/bin/syscall_testing --posix-cap-boundary', '0 failed, 0 gap, 0 skipped ==='),
        probe('shell-posix', '/bin/sh /bin/sh-posix-test', 'sh-posix: PASS'),
        probe('toolbox', '/bin/sh /bin/toolbox-test', 'toolbox: PASS'),
        probe('lock-rank', '/bin/lock-rank-stress 100', 'lock-rank-stress:'),
        probe('rcu', '/bin/rcu-lookup-measure 100', 'rcu-lookup-measure:'),
        probe('revoke', '/bin/revoke-stress 2 8 1', 'revoke-stress:'),
        probe('preemption', '/bin/preempt-latency', 'preempt-latency: PASS'),
        probe('ipc-contention', '/bin/ipc-contention', 'ipc-contention: PASS'),
        probe('rt-latency', '/bin/rt-latency 100 1000000 60', 'rt-latency:'),
        probe('timer-jitter', '/bin/timer-jitter 50 60', 'timer-jitter:'),
        probe('ipc-roundtrip', '/bin/ipc-roundtrip 500', 'ipc-roundtrip:'),
        probe('priority-inheritance', '/bin/pi-inversion-xfail', 'pi-inversion-xfail: PASS'),
        probe('ipc-priority-donation', '/bin/ipc-priority-donation', 'A_donated=40 B_donated=40'),
        probe('namespace', '/bin/namespace-roundtrip 25', 'namespace-roundtrip:'),
        probe('no-linux-domains', '/bin/lkl-gate', 'lkl-gate: absent-domain'),
        probe('tickless', '/bin/tickless-idle', 'tickless-idle: PASS'),
        probe('monotonic-time', '/bin/monotonic-time', 'monotonic-time: PASS'),
        probe('rr-fairness', '/bin/rr-fairness', 'rr-fairness: PASS'),
        probe('sporadic-budget', '/bin/sporadic-budget', 'sporadic-budget: PASS'),
        probe('mutex-wake', '/bin/mutex-wake', 'mutex-wake:'),
        probe('mutex-uncontended', '/bin/mutex-uncontended', 'mutex-uncontended:'),
        probe('irq-notification', '/bin/irq-notify', 'outcomes ok=100 early=0 timeout=0', 'irq-notify: PASS'),
        probe('irq-suppression-negative', '/bin/irq-notify --suppress-one',
              'outcomes ok=99 early=0 timeout=1', 'irq-notify: PASS'),
        trace_probe('trace-ring', '/bin/tracelogger', [4, 7]),
        trace_probe('syscall-trace', '/bin/tracelogger 32 2 kcall', [2]),
        probe('irq-trace-latency', '/bin/irq-latency', 'irq-latency: PASS'),
        probe('memory-admission', '/bin/mem-pressure', 'hog_enomem=1', 'canary_ok=1', timeout=300),
        serial_probe(),
        probe('shell-after-pressure', 'echo coverage_shell_alive', '\ncoverage_shell_alive\r\n'),
    ]

def check_virt(out, qemu):
    # virt has a PL011 SPI but no BCM2835 compare timer. Drive a real
    # peripheral IRQ through the serial driver on a separate MTTCG boot.
    evidence = out / 'arm64-virt-coverage'
    native = runner.command(out, qemu, icount='')
    runner.check(native, evidence / 'serial', 30, [serial_probe()])
    shift = os.environ.get('EMU_ICOUNT') or '1'
    suite = runner.command(out, qemu, icount=shift)
    cmdline = probe('icount', '/bin/cat /sys/cmdline', f'rtmux.icount={shift}')
    runner.check(suite, evidence / 'suite', 30, [cmdline, conformance()])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, default=Path('build'))
    parser.add_argument('--qemu', default=os.environ.get('QEMU_AARCH64', 'qemu-system-aarch64'))
    parser.add_argument('--virt', action='store_true',
                        help='Check PL011 interrupts and syscall conformance on QEMU virt')
    parser.add_argument('--repeat', type=int)
    parser.add_argument('--suite-only', action='store_true',
                        help='Run conformance only, for the POSIX profile matrix')
    parser.add_argument('--probes-only', action='store_true',
                        help='Run native probes only, for focused regression checks')
    parser.add_argument('--syslog-wrap', action='store_true',
                        help='Run the shared 4 KiB log-ring wrap/overflow fixture')
    args = parser.parse_args()
    out = args.out.resolve()
    if args.virt:
        if args.repeat is not None or args.probes_only or args.suite_only or args.syslog_wrap:
            parser.error('--virt runs the serial and conformance checks together')
        config = (out / 'build.config').read_bytes().splitlines()
        if (not COVERAGE_CONFIG.issubset(config) or b'CONFIG_LKL_SERVERS=y' in config
                or b'CONFIG_ARM64_VIRT=y' not in config):
            parser.error('Build with configs/arm64_virt_coverage_defconfig')
        check_virt(out, args.qemu)
        return 0
    if args.repeat is None:
        args.repeat = 3
    if args.repeat < 1:
        parser.error('--repeat must be positive')
    if sum((args.suite_only, args.probes_only, args.syslog_wrap)) > 1:
        parser.error('--suite-only, --probes-only and --syslog-wrap are mutually exclusive')
    evidence = out / 'pi3-coverage'
    evidence.mkdir(parents=True, exist_ok=True)
    report = {'status': 'FAIL', 'scope': 'native RTMux on QEMU raspi3b',
              'shared_suites': [] if args.probes_only or args.syslog_wrap else SUITES,
              'mode': 'syslog-wrap' if args.syslog_wrap else 'probes-only' if args.probes_only else 'suite-only' if args.suite_only else 'full',
              'runs': [],
              'platform_equivalents': {'block/VFS': 'RAM block + native romfs',
                                      'IRQ alarm': 'BCM2835 timer compare 3'},
              'not_claimed': ['NVMe/PCI hardware driver', 'FU740 GPIO/IOMMU',
                              'Linux/LKL (including ext4 rename and vi-save tests)', 'physical Pi3', 'eight-CPU scaling'],
              'upstream_quarantines': []}
    try:
        config = (out / 'build.config').read_bytes()
        if (not COVERAGE_CONFIG.issubset(config.splitlines()) or b'CONFIG_LKL_SERVERS=y' in config
                or b'CONFIG_ARM64_VIRT=y' in config.splitlines()):
            raise RuntimeError('Build with configs/pi3_coverage_defconfig; coverage requires IRQ tracing and fault injection, without Linux domains')
        if args.syslog_wrap and b'CONFIG_ROOTTASK_SYSLOG_SIZE=4096' not in config.splitlines():
            raise RuntimeError('--syslog-wrap requires CONFIG_ROOTTASK_SYSLOG_SIZE=4096')
        report['build_config_sha256'] = hashlib.sha256(config).hexdigest()
        native_command = runner.command(out, args.qemu, icount='')
        suite_command = runner.command(out, args.qemu,
                                       icount=os.environ.get('EMU_ICOUNT') or '1')

        def run_boot(name, commands, command):
            print(f'Pi3 coverage: {name}', flush=True)
            run_dir = evidence / name
            try:
                runner.check(command, run_dir, 30, commands)
            finally:
                if (run_dir / 'results.json').exists():
                    report['runs'].append(json.loads((run_dir / 'results.json').read_text()))

        probes = [step for step in native_probes() if step['name'] not in TRACE_PROBES]
        for i in range(args.repeat):
            if args.syslog_wrap:
                commands = [probe('syslog-wrap', '/bin/syscall_testing --sys-log-wrap', '0 failed, 0 gap, 0 skipped ===')]
            elif args.probes_only:
                commands = probes
            else:
                commands = [conformance()]
                if i == min(1, args.repeat - 1) and not args.suite_only:
                    disk = conformance('/usr/bin/syscall_testing')
                    disk['name'] = 'syscall-conformance-from-block-filesystem'
                    commands.append(disk)
            # Match RV64: instruction-count time for short-burst measurements,
            # separate host threads for the SMP/IRQ probes.
            command = native_command if args.probes_only else suite_command
            run_boot(f'boot-{i + 1}', commands, command)
        if not args.suite_only and not args.syslog_wrap:
            if not args.probes_only:
                run_boot('native-probes', probes, native_command)
            # Match RV64's separate boot modes for consumers of global trace state.
            for step in native_probes():
                if step['name'] in TRACE_PROBES:
                    run_boot(step['name'], [step], native_command)
        report['status'] = 'PASS'
        print(f'Pi3 coverage: PASS ({len(report["runs"])} boots)', flush=True)
        return 0
    except (OSError, RuntimeError) as exc:
        report['error'] = str(exc)
        print(f'Pi3 coverage: FAIL: {exc}', file=sys.stderr)
        return 1
    finally:
        (evidence / 'coverage.json').write_text(json.dumps(report, indent=2) + '\n')

if __name__ == '__main__':
    sys.exit(main())
