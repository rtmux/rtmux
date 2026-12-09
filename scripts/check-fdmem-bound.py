#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check the built RV64 layout behind the documented fdmem heap ceiling.

The host allocator spacing test is separate. These checks do not prove the
allocation route, attained occupancy, complete mutex ownership, or hardware
latency. A changed premise requires reviewing the evidence and documentation.
"""

import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path


class EvidenceError(Exception):
    pass


def config_heap(text):
    values = re.findall(r'^#define\s+CONFIG_ROOTTASK_HEAP_SIZE\s+(\d+)\s*$',
                        text, re.MULTILINE)
    if len(values) != 1:
        raise EvidenceError('expected exactly one decimal CONFIG_ROOTTASK_HEAP_SIZE')
    return int(values[0])


def elf_is_rv64(header):
    return (len(header) >= 20 and header[:4] == b'\x7fELF' and
            header[4] == 2 and header[5] == 1 and
            struct.unpack_from('<H', header, 18)[0] == 243)


def parse_gdb(output):
    rows = re.findall(r'^FDMEM_BOUND (\d+) (\d+) (\d+) (\d+)$', output,
                      re.MULTILINE)
    if len(rows) != 1:
        raise EvidenceError('missing, ambiguous or malformed GDB values')
    return tuple(map(int, rows[0]))


def validate(values, heap_config):
    obj, header, arena, threshold = values
    if obj != 248:
        raise EvidenceError(f'fd object size {obj}, expected 248; review bound')
    if header != 8:
        raise EvidenceError(f'allocator header {header}, expected 8; review bound')
    if not arena or arena != heap_config:
        raise EvidenceError(f'ELF arena {arena} differs from config {heap_config}')
    if threshold < obj + header:
        raise EvidenceError(f'large threshold {threshold} puts request outside class')


def self_test():
    valid = (248, 8, 2097152, 32768)
    validate(valid, 2097152)
    validate((248, 8, 4194304, 256), 4194304)
    for values, config in [((249, 8, 2097152, 32768), 2097152),
                           ((248, 16, 2097152, 32768), 2097152),
                           ((248, 8, 4194304, 32768), 2097152),
                           ((248, 8, 2097152, 255), 2097152)]:
        try:
            validate(values, config)
        except EvidenceError:
            continue
        raise EvidenceError(f'self-test accepted changed premise {values}')
    if config_heap('#define CONFIG_ROOTTASK_HEAP_SIZE 2097152\n') != 2097152:
        raise EvidenceError('self-test parsed the wrong heap size')
    if parse_gdb('FDMEM_BOUND 248 8 2097152 32768\n') != valid:
        raise EvidenceError('self-test parsed the wrong GDB values')
    for text in ('', '#define CONFIG_ROOTTASK_HEAP_SIZE 1\n' * 2):
        try:
            config_heap(text)
        except EvidenceError:
            continue
        raise EvidenceError('self-test accepted missing or ambiguous config')
    for text in ('', 'FDMEM_BOUND 248 8 2097152\n',
                 'FDMEM_BOUND 248 8 2097152 32768\n' * 2):
        try:
            parse_gdb(text)
        except EvidenceError:
            continue
        raise EvidenceError('self-test accepted incomplete or ambiguous GDB data')
    good_elf = bytearray(20)
    good_elf[:6] = b'\x7fELF\x02\x01'
    struct.pack_into('<H', good_elf, 18, 243)
    if not elf_is_rv64(good_elf) or elf_is_rv64(bytes(20)):
        raise EvidenceError('self-test accepted wrong ELF or rejected RV64')
    print('fdmem-bound: self-test ok')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--self-test', action='store_true')
    ap.add_argument('--roottask', type=Path)
    ap.add_argument('--autoconf', type=Path)
    ap.add_argument('--gdb', default=os.environ.get('GDB') or
                    shutil.which('riscv-none-elf-gdb-py3') or 'gdb-multiarch')
    args = ap.parse_args()
    try:
        if args.self_test:
            self_test()
            return 0
        if not args.roottask or not args.autoconf:
            raise EvidenceError('--roottask and --autoconf are required')
        with args.roottask.open('rb') as f:
            if not elf_is_rv64(f.read(20)):
                raise EvidenceError('roottask is not a little-endian RV64 ELF')
        heap = config_heap(args.autoconf.read_text())
        expression = ('printf "FDMEM_BOUND %lu %lu %lu %lu\\n", '
                      '(unsigned long) sizeof(struct mm_object_fd), '
                      '(unsigned long) sizeof(union overhead), '
                      '(unsigned long) sizeof(roottask_heap), '
                      '(unsigned long) __crt_large_min')
        result = subprocess.run([args.gdb, '-batch', '-nx', '-ex', expression,
                                 str(args.roottask)], text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                env=dict(os.environ, LC_ALL='C'), check=False)
        if result.returncode:
            raise EvidenceError(f'GDB failed: {result.stderr.strip()}')
        values = parse_gdb(result.stdout)
        validate(values, heap)
        print(f'fdmem-bound: RV64 object={values[0]} header={values[1]} '
              f'arena={values[2]} large-threshold={values[3]}')
        if heap == 2 * 1024 * 1024:
            print('fdmem-bound: documented 2 MiB premises match; '
                  'allocation routing and occupancy require separate evidence')
        else:
            print('fdmem-bound: non-2 MiB arena; the documented 2 MiB ceiling '
                  'does not describe this build')
        return 0
    except (EvidenceError, OSError) as e:
        print(f'fdmem-bound: {e}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
