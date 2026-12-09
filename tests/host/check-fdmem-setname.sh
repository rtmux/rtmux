#!/bin/sh
# Compile the real function and confirm the old unlock order is rejected.
# SPDX-License-Identifier: Apache-2.0
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d "${TMPDIR:-/tmp}/fdmem-setname.XXXXXX")
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
ulimit -c 0
"${PYTHON:-python3}" - "$root/servers/roottask/mem/vm-fd.c" "$tmp" <<'PY'
import pathlib, sys
source = pathlib.Path(sys.argv[1]).read_text()
start = source.index('int vm_fd_setname(')
end = source.index('\n}', start) + 2
function = source[start:end] + '\n'
wrappers = ''
if '    fdmem_unlock();' in function:
    for name in ('fdmem_lock', 'fdmem_unlock'):
        wrapper_start = source.index('static inline void ' + name + '(void)')
        wrapper_end = source.index('\n}', wrapper_start) + 2
        wrappers += source[wrapper_start:wrapper_end] + '\n'
unlock = ('    fdmem_unlock();' if '    fdmem_unlock();' in function
          else '    pthread_mutex_unlock(&fdmem_mutex);')
fixed = unlock + '\n    memobj_unlock(obp);'
old = '    memobj_unlock(obp);\n' + unlock
if function.count(fixed) != 1:
    raise SystemExit('unexpected vm_fd_setname body')
out = pathlib.Path(sys.argv[2])
(out / 'fdmem-setname.inc').write_text(wrappers + function)
(out / 'mutant.inc').write_text(wrappers + function.replace(fixed, old))
PY
${HOST_CC:-cc} -std=c11 -Wall -Wextra -Werror -pthread -I"$tmp" \
    "$root/tests/host/test-fdmem-setname.c" -o "$tmp/test"
"$tmp/test"
cp "$tmp/mutant.inc" "$tmp/fdmem-setname.inc"
${HOST_CC:-cc} -std=c11 -Wall -Wextra -Werror -pthread -I"$tmp" \
    "$root/tests/host/test-fdmem-setname.c" -o "$tmp/mutant"
"${PYTHON:-python3}" - "$tmp/mutant" <<'PYMUTANT'
import signal, subprocess, sys
result = subprocess.run([sys.argv[1]], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
if result.returncode != -signal.SIGABRT or b"setname nested lock failed" not in result.stderr:
    raise SystemExit('fdmem setname: old-order negative control failed unexpectedly')
PYMUTANT
echo 'fdmem setname old-order negative control: PASS'
