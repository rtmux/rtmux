#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise the allocator control and two successful-allocation mutations."""

import argparse
import os
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'lib/libc/alloc/malloc-core.c'
BUCKET_OLD = 'while (nbytes > amt - sizeof(*op)) {'
BUCKET_NEW = 'while (nbytes >= amt - sizeof(*op)) {'
SPACING_OLD = '((char *) op + sz)'
SPACING_NEW = '((char *) op + sz / 2)'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cc', default=os.environ.get('HOST_CC', 'cc'))
    args = parser.parse_args()
    source = SOURCE.read_text()
    if source.count(BUCKET_OLD) != 1 or source.count(SPACING_OLD) != 2:
        raise RuntimeError('allocator mutation anchors changed; review the fixture')
    with tempfile.TemporaryDirectory(prefix='fdmem-allocation-') as tmp:
        tmp = Path(tmp)
        bucket = tmp / 'bucket' / 'malloc-core.c'
        spacing = tmp / 'spacing' / 'malloc-core.c'
        bucket.parent.mkdir()
        spacing.parent.mkdir()
        bucket.write_text(source.replace(BUCKET_OLD, BUCKET_NEW))
        spacing.write_text(source.replace(SPACING_OLD, SPACING_NEW))
        for name, allocator, expected in [
                ('reference', SOURCE, None),
                ('changed-bucket', bucket, 'unexpected usable-size class'),
                ('changed-spacing', spacing, 'documented 256-byte spacing')]:
            exe = tmp / name
            subprocess.run([*shlex.split(args.cc), '-Wall', '-Wextra', '-O2', '-pthread',
                            '-D__hidden=', '-DMALLOC_HOST_TEST',
                            '-DCONFIG_ROOTTASK_HEAP_SIZE=2097152',
                            '-I', str(ROOT / 'lib/common'),
                            '-I', str(ROOT / 'lib/libc/alloc'),
                            '-I', str(ROOT / 'servers/roottask/include'),
                            '-idirafter', str(ROOT / 'include'),
                            str(ROOT / 'tests/host/test-fdmem-allocation.c'),
                            str(allocator), str(ROOT / 'servers/roottask/sys/heap.c'),
                            '-o', str(exe)], check=True)
            result = subprocess.run([str(exe)], text=True, stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, check=False)
            if expected is None and result.returncode != 0:
                raise RuntimeError(f'reference allocator failed: {result.stderr}')
            if expected is not None and (result.returncode == 0 or
                                         expected not in result.stderr):
                raise RuntimeError(f'{name} passed or failed for another reason')
            print(f'fdmem-allocation: {name}: ok')
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, RuntimeError, subprocess.CalledProcessError) as e:
        print(f'fdmem-allocation: {e}', file=sys.stderr)
        sys.exit(1)
