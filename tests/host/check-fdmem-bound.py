#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compile RV64 fixture ELFs to exercise the fdmem bound evidence check."""

import argparse
import os
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CHECK = ROOT / 'scripts/check-fdmem-bound.py'
SOURCE = '''
struct mm_object_fd { char bytes[OBJECT_BYTES]; };
union overhead { void *p; char bytes[HEADER_BYTES]; };
struct mm_object_fd fd_object;
union overhead allocator_header;
char roottask_heap[ARENA_BYTES];
unsigned long __crt_large_min = LARGE_THRESHOLD;
void _start(void) {}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cc', default=os.environ.get('CC', 'riscv-none-elf-gcc'))
    args = parser.parse_args()
    cases = [
        ('valid', 248, 8, 2097152, 32768, 2097152, True, True, None),
        ('valid-nondefault', 248, 8, 4194304, 32768, 4194304, True, True, None),
        ('object-size', 249, 8, 2097152, 32768, 2097152, True, False, 'fd object size'),
        ('header-size', 248, 16, 2097152, 32768, 2097152, True, False, 'allocator header'),
        ('arena-size', 248, 8, 4194304, 32768, 2097152, True, False, 'differs from config'),
        ('large-threshold', 248, 8, 2097152, 255, 2097152, True, False, 'outside class'),
        ('no-debug', 248, 8, 2097152, 32768, 2097152, False, False,
         'No struct type named mm_object_fd'),
    ]
    with tempfile.TemporaryDirectory(prefix='fdmem-bound-') as tmp:
        path = Path(tmp)
        source = path / 'fixture.c'
        source.write_text(SOURCE)
        config = path / 'autoconf.h'
        for name, obj, hdr, arena, threshold, configured, debug, expected, message in cases:
            config.write_text(f'#define CONFIG_ROOTTASK_HEAP_SIZE {configured}\n')
            elf = path / (name + '.elf')
            compile_cmd = [*shlex.split(args.cc), '-g' if debug else '-g0',
                           '-O0', '-nostdlib', '-march=rv64g',
                           '-mabi=lp64d', '-Wl,-e,_start',
                           f'-DOBJECT_BYTES={obj}', f'-DHEADER_BYTES={hdr}',
                           f'-DARENA_BYTES={arena}', f'-DLARGE_THRESHOLD={threshold}',
                           str(source), '-o', str(elf)]
            subprocess.run(compile_cmd, check=True)
            result = subprocess.run([sys.executable, str(CHECK), '--roottask', str(elf),
                                     '--autoconf', str(config)],
                                    text=True, stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, check=False)
            if (result.returncode == 0) != expected or (message and message not in result.stderr):
                raise RuntimeError(f'{name}: unexpected result {result.returncode}: '
                                   f'{result.stdout}{result.stderr}')
            print(f'fdmem-bound-test: {name}: ok')
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, subprocess.CalledProcessError, RuntimeError) as e:
        print(f'fdmem-bound-test: {e}', file=sys.stderr)
        sys.exit(1)
