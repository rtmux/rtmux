#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare assertion identities in two successful native conformance transcripts."""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import sys

NO_PCI = 'pci_owner (no /dev/pci)'


def assertions(path):
    data = path.read_bytes()
    summary = re.search(rb'=== Results: (\d+) tests, (\d+) passed, (\d+) failed, (\d+) gap, (\d+) skipped ===', data)
    if not summary:
        raise ValueError(f'{path}: missing summary')
    total, passed, failed, gap, skipped = map(int, summary.groups())
    if not total or failed or gap or total != passed:
        raise ValueError(f'{path}: first suite did not pass')
    platform_skips = {
        NO_PCI,
        'rename on ext4 (no LKL ext4 mount)',
        'vi save on ext4 (no LKL ext4 mount)',
    }
    skips = [s.decode().strip() for s in re.findall(
        rb'(?m)^.*\bSKIP\b(.*?)\r?$', data[:summary.start()])]
    if len(skips) != skipped or any(s not in platform_skips for s in skips):
        raise ValueError(f'{path}: unexpected skipped test')
    names = Counter(s.decode() for s in re.findall(rb'(?m)  PASS  (.*?)\r?$', data[:summary.start()]))
    if sum(names.values()) != passed:
        raise ValueError(f'{path}: assertion labels disagree with summary')
    return names, skips, hashlib.sha256(data).hexdigest()


def comparison_labels(names, other_skips):
    names = names.copy()
    # FDT is optional, and opening a reaped process depends on whether its
    # teardown has finished. Report these observations without claiming parity.
    conditional = {name: names.pop(name) for name in (
        'the fdt entry exists', 'the fdt entry ends with its last byte',
        'proc wait opened after reap') if name in names}
    for name in list(names):
        if NO_PCI in other_skips and name.startswith('pci_owner '):
            conditional[name] = names.pop(name)
            continue
        if re.fullmatch(r'dup2 open race: \d+ busy, opener took newfd \d+ times', name):
            names['dup2 open race'] += names.pop(name)
    return names, conditional


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('baseline', type=Path)
    parser.add_argument('candidate', type=Path)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    report = {'status': 'FAIL', 'baseline': str(args.baseline), 'candidate': str(args.candidate)}
    try:
        base, base_skips, base_hash = assertions(args.baseline)
        candidate, candidate_skips, candidate_hash = assertions(args.candidate)
        report.update(baseline_passed=sum(base.values()), candidate_passed=sum(candidate.values()),
                      baseline_log_sha256=base_hash, candidate_log_sha256=candidate_hash)
        base, base_conditional = comparison_labels(base, candidate_skips)
        candidate, candidate_conditional = comparison_labels(candidate, base_skips)
        report.update(baseline_conditional=base_conditional,
                      candidate_conditional=candidate_conditional,
                      common_assertions=sum(base.values()),
                      only_baseline=dict(base - candidate), only_candidate=dict(candidate - base))
        if base != candidate:
            raise ValueError('Assertion inventories differ; compare equivalent configurations')
        report['status'] = 'PASS'
        print(f'Native parity: PASS ({sum(base.values())} shared passing assertions; conditional checks reported separately)')
        return 0
    except (ValueError, OSError) as exc:
        report['error'] = str(exc)
        print(f'Native parity: FAIL: {exc}', file=sys.stderr)
        return 1
    finally:
        args.out.write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    sys.exit(main())
