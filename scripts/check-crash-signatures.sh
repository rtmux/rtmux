#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# Check the run-ending log signatures of scripts/crash-signatures.sh: no
# strerror() message matches one, and each line a signature exists for does.

set -eu
top="$(cd "$(dirname "$0")/.." && pwd -P)"
. "$top/scripts/crash-signatures.sh"
table="$top/lib/libc/stdio/strerror.c"
fail=0

# Every message of the strerror() table, and the unknown-error format, inside
# the kind of line a test prints.
msgs="$(sed -n 's/^ *return "\(.*\)";$/\1/p' "$table")"
n="$(grep -c . <<<"$msgs")"
if [ "$n" -lt 30 ]; then
    echo "check-crash-signatures: only $n messages read from $table" >&2
    exit 1
fi
while IFS= read -r m; do
    if grep -Eq -- "$RTMUX_BAD_RE" <<<"  FAIL  open: $m"; then
        echo "check-crash-signatures: strerror text matches a signature: $m" >&2
        fail=1
    fi
done <<<"$msgs
Unknown error 999"

# The lines each signature exists for still match, each by exactly one
# alternative of RTMUX_CRASH_RE, and every alternative has a line of its own:
# dropping or breaking any one alternative fails here.
IFS='|' read -ra alts <<<"$RTMUX_CRASH_RE"
used=" " # alternatives with a fixture line, space-separated (Bash 3.2 has no maps)
while IFS= read -r line; do
    hits=()
    for a in "${alts[@]}"; do
        grep -Eq -- "$a" <<<"$line" && hits+=("$a")
    done
    if [ "${#hits[@]}" -ne 1 ]; then
        echo "check-crash-signatures: crash line matched by ${#hits[@]} signatures, want 1: $line" >&2
        fail=1
    fi
    for a in "${hits[@]}"; do used="$used$a "; done
done <<'EOF'
=== CRASH DUMP ===
FATAL: crash requested by debug-inject on hart 1
FATAL ksys_exit: S-mode thread with user tp
RT:CRASH servers/roottask/mem/vm-map.c:120 (roottask halting)
Kernel panic - not syncing: Attempted to kill init!
lkl-host: panic
panic: freeing an object that is still linked
kmem: FREED-ACTIVE object 0x80201000
__kernel_restore bad ptr! a0=0x1000 (expected kernel address)
EOF
for a in "${alts[@]}"; do
    case "$used" in
    *" $a "*) ;;
    *)
        echo "check-crash-signatures: no fixture line for signature: $a" >&2
        fail=1
        ;;
    esac
done
for line in '*** /usr unavailable — dropping to rescue shell ***' \
            'Error relocating /bin/x: Undefined symbol "foo"'; do
    if ! grep -Eq -- "$RTMUX_BAD_RE" <<<"$line"; then
        echo "check-crash-signatures: setup failure not matched: $line" >&2
        fail=1
    fi
done

# crash_signature_report names the first matching line.
log="$(mktemp)"
trap 'rm -f "$log"' EXIT
printf 'boot\nopen: Bad file descriptor\nFATAL: x\nRT:CRASH y\n' >"$log"
report="$(crash_signature_report "$log" "$RTMUX_BAD_RE")"
if ! grep -qx '  first signature, log line 3: FATAL: x' <<<"$report"; then
    echo "check-crash-signatures: report does not name line 3:" >&2
    echo "$report" >&2
    fail=1
fi

# case_progress_report names the suite that started and never ended.
printf 'START timers\nTIME timers 12 ms\nSTART exec\r\n[x] PASS\n' >"$log"
report="$(case_progress_report "$log" 300)"
for want in '  last START  exec (log line 3)' '  last TIME   timers 12 ms (log line 2)' \
            '  elapsed     300s'; do
    if ! grep -qxF -- "$want" <<<"$report"; then
        echo "check-crash-signatures: progress report lacks: $want" >&2
        echo "$report" >&2
        fail=1
    fi
done
printf 'START a\nTIME a 3 ms\n' >"$log"
if grep -q 'last START' <<<"$(case_progress_report "$log" 5)"; then
    echo "check-crash-signatures: progress report names a finished suite" >&2
    fail=1
fi
printf 'boot\n' >"$log"
if [ "$(case_progress_report "$log" 5)" != '  elapsed     5s' ]; then
    echo "check-crash-signatures: progress report of a log without markers" >&2
    fail=1
fi

# A hang inside a suite's sub-cases names the case after the suite.
printf 'START vfs\nSTART exec-case true\nTIME exec-case true 4 ms\n' >"$log"
printf 'START exec-case with-creator\nMARK exec-case with-creator pid=7 a\n' >>"$log"
printf 'MARK exec-case with-creator pid=7 execve entered\n' >>"$log"
report="$(case_progress_report "$log" 300)"
for want in '  last START  vfs (log line 1)' '  last START  exec-case with-creator (log line 4)' \
            '  last MARK   exec-case with-creator pid=7 execve entered (log line 6)' \
            '  last TIME   exec-case true 4 ms (log line 3)'; do
    if ! grep -qxF -- "$want" <<<"$report"; then
        echo "check-crash-signatures: case report lacks: $want" >&2
        echo "$report" >&2
        fail=1
    fi
done
printf 'START vfs\nSTART exec-case true\nTIME exec-case true 4 ms\n' >"$log"
printf 'MARK exec-case true pid=7 late\n' >>"$log"
if grep -q 'last START  exec-case\|last MARK' <<<"$(case_progress_report "$log" 5)"; then
    echo "check-crash-signatures: progress report names a finished case" >&2
    fail=1
fi
# A line of another case is not the open case's progress.
printf 'START exec-case chain\nMARK exec-case with-creator pid=7 stale\n' >>"$log"
if grep -q 'last MARK' <<<"$(case_progress_report "$log" 5)"; then
    echo "check-crash-signatures: progress report names another case's mark" >&2
    fail=1
fi

[ "$fail" -eq 0 ] && echo "check-crash-signatures: ok ($n strerror messages)"
exit "$fail"
