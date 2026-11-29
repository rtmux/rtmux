#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# rtmux-events-test.sh: the event-line contract gate (docs/event-format.md).
# The contract check on the tree, the parser on lines captured from a real
# boot and on the edge fixture, and negative cases that must fail.
set -euo pipefail

ROOT=$(cd -- "$(dirname -- "$0")/.." && pwd)
# PYTHON is the Makefile's interpreter, python3 when run by hand.
EV=("${PYTHON:-python3}" "$ROOT/scripts/rtmux-events.py")
T="$ROOT/tests/events"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

fail() { echo "rtmux-events-test: FAIL $*" >&2; exit 1; }

# edit FILE SED-SCRIPT: FILE rewritten in place, without sed -i (whose argument
# GNU and BSD sed spell differently).
edit() {
    sed "$2" "$1" >"$1.new" && mv "$1.new" "$1"
}

"${EV[@]}" check

for log in fault-recovery edge; do
    "${EV[@]}" parse "$T/$log.log" >"$tmp/$log.ndjson"
    "${EV[@]}" raw "$tmp/$log.ndjson" | cmp -s - "$T/$log.log" ||
        fail "$log.log does not round-trip through raw byte for byte"
done
cmp -s "$tmp/edge.ndjson" "$T/edge.ndjson" ||
    { diff "$T/edge.ndjson" "$tmp/edge.ndjson" >&2 || true; fail "edge.log parse changed"; }
"${EV[@]}" summary "$T/fault-recovery.log" | cmp -s - "$T/fault-recovery.summary" ||
    fail "fault-recovery.log summary changed"

# expect_fail NAME PATTERN ARGS...: the check must fail and say PATTERN.
expect_fail() {
    local name="$1" pattern="$2"
    shift 2
    if "${EV[@]}" "$@" check --src "$tmp/src" >"$tmp/out" 2>&1; then
        fail "$name: the check passed"
    fi
    grep -qF -- "$pattern" "$tmp/out" || { cat "$tmp/out" >&2; fail "$name: no '$pattern'"; }
    echo "rtmux-events-test: ok   $name fails"
}

# One copy of the scanned sources; each case edits it and fresh_src undoes that
# (the cases add kernel/new.c and edit kernel/fault/core.c; the one case that
# edits kernel/sched/thread.c restores it itself).
mkdir -p "$tmp/src/arch" "$tmp/src/servers"
cp -r "$ROOT/kernel" "$tmp/src/kernel"
cp -r "$ROOT/arch/riscv" "$tmp/src/arch/riscv"
cp -r "$ROOT/servers/roottask" "$tmp/src/servers/roottask"
fresh_src() {
    rm -f "$tmp/src/kernel/new.c"
    cp "$ROOT/kernel/fault/core.c" "$tmp/src/kernel/fault/core.c"
}

# A new emitted kind with no doc row.
fresh_src
printf 'void f(void) { kprintf("newkind: cpu=%%u\\n", 0); }\n' >"$tmp/src/kernel/new.c"
expect_fail "new kind without a row" "kind 'newkind' with no row"

# New kinds the scanner must still see: through a wrapper macro, after a spin
# budget holding a comma, with positional arguments before the fields, and on
# the second line of a format.
while IFS='|' read -r kind src; do
    fresh_src
    printf '%s\n' "$src" >"$tmp/src/kernel/new.c"
    expect_fail "$kind without a row" "kind '$kind'"
done <<'CASES'
wrapkind|void f(void) { LOGF_I("wrapkind: cpu=%u\n", 0); }
boundkind|void f(void) { kprintf_bounded(budget(1, 2), "boundkind: cpu=%u\n", 0); }
posikind pid|void f(void) { kprintf("posikind pid %d cpu=%u\n", 1, 0); }
linekind|void f(void) { kprintf("irqoff: cpu=%u\nlinekind: y=%d\n", 0, 1); }
CASES

# A wrapper's prefix is part of the line: LOGF_E prints "ERROR: ...".
fresh_src
printf '%s\n' 'void f(void) { LOGF_E("errkind cpu=%u\n", 0); }' >"$tmp/src/kernel/new.c"
expect_fail "prefixed wrapper kind without a row" "kind 'ERROR'"

# A call inside a comment or a string is not an emitter.
fresh_src
printf '%s\n' '/* kprintf("ghostkind: x=%d", 1); */' '// kprintf("ghostkind: x=%d", 1);' \
    'static const char *s = "kprintf(\"ghostkind: x=%d\", 1) /*";' >"$tmp/src/kernel/new.c"
"${EV[@]}" check --src "$tmp/src" >/dev/null || fail "a commented-out call failed the check"
echo "rtmux-events-test: ok   commented and quoted calls are ignored"

# An emitter's name inside a format, with something that is not a literal in
# its "arguments", is text, not a call.
fresh_src
printf '%s\n' 'void f(void) { kprintf("see kprintf(buf) for the reason\n"); }' \
    >"$tmp/src/kernel/new.c"
"${EV[@]}" check --src "$tmp/src" >/dev/null || fail "an emitter named in a literal failed the check"
echo "rtmux-events-test: ok   an emitter named in a literal is ignored"

# kprintf_raw writes bytes already formatted: a buffer passes, a literal (text
# the gate would not read as a format) does not.
fresh_src
printf '%s\n' 'void f(const char *b, size_t n) { kprintf_raw(b, n); }' >"$tmp/src/kernel/new.c"
"${EV[@]}" check --src "$tmp/src" >/dev/null || fail "a raw buffer failed the check"
echo "rtmux-events-test: ok   a raw buffer passes"
fresh_src
printf '%s\n' 'void f(void) { kprintf_raw("rawkind: x=%d\n", 12); }' >"$tmp/src/kernel/new.c"
expect_fail "a raw literal" "kprintf_raw() writes a literal"

# A field added to a frozen kind without its row.
fresh_src
edit "$tmp/src/kernel/fault/core.c" 's/fltno=%d addr=%p ip=%p/fltno=%d addr=%p ip=%p extra=%d/'
expect_fail "new field without its row" "field(s) ['extra']"

# A field added to a frozen row and its source, but not to the baseline.
fresh_src
edit "$tmp/src/kernel/fault/core.c" 's/fltno=%d addr=%p ip=%p/fltno=%d addr=%p ip=%p extra=%d/'
sed 's/^\(| `user fault` | fault | kernel | [^|]*ip\) |/\1, extra |/' \
    "$ROOT/docs/event-format.md" >"$tmp/doc.md"
expect_fail "new field without its baseline entry" "kernel/user fault.extra is not in" \
    --doc "$tmp/doc.md"

# A baseline field renamed in the source.
fresh_src
edit "$tmp/src/kernel/fault/core.c" 's/ signo=%d / sig=%d /'
expect_fail "baseline field renamed" "baseline field kernel/user fault.signo is no longer printed"

# A field dropped from one of several sites of a kind, while another site still
# prints it: thread.c's "__thread_destroy(-1) called by pid= tid=" loses tid,
# which lifecycle.c's FATAL lines still print.
fresh_src
cp "$ROOT/kernel/sched/thread.c" "$tmp/thread.c.orig"
edit "$tmp/src/kernel/sched/thread.c" 's/called by pid=%d tid=%d\\n"/called by pid=%d\\n"/'
grep -q 'called by pid=%d\\n"' "$tmp/src/kernel/sched/thread.c" || fail "thread.c edit did not apply"
expect_fail "field dropped from one site" "no longer prints tid"
cp "$tmp/thread.c.orig" "$tmp/src/kernel/sched/thread.c"

# A baseline kind renamed in the source.
fresh_src
edit "$tmp/src/kernel/fault/core.c" 's/"user fault: pid=/"user trap: pid=/'
expect_fail "baseline kind renamed" "baseline kind 'kernel/user fault' is no longer printed"

# A baseline kind deleted from the doc.
fresh_src
grep -v '^| `user fault` |' "$ROOT/docs/event-format.md" >"$tmp/doc.md"
expect_fail "baseline kind deleted" "baseline kind 'kernel/user fault' is gone" --doc "$tmp/doc.md"

echo "rtmux-events-test: ok"
