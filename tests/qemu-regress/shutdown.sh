#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# A suite PASS followed by an early QEMU exit cannot establish QMP shutdown.
set -eu
root=$(CDPATH='' cd -- "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
work=$(CDPATH='' cd -- "$work" && pwd)
trap 'rm -rf "$work"' EXIT
mkdir "$work/scripts"
for script in qemu-regress.sh qemu-modes.txt qemu-headless.sh crash-signatures.sh; do
    cp "$root/scripts/$script" "$work/scripts/"
done
cat > "$work/scripts/emu.sh" <<'GUEST'
#!/bin/sh
echo 'RTMux syscall-testing: BEGIN'
echo 'RTMux syscall-testing: PASS'
exit 0
GUEST
chmod +x "$work/scripts/emu.sh"
cd "$work"
export TMPDIR="$work"
unset QEMU_REGRESS_LOG_DIR EMU_QEMU_OPTS TEST_DUMPS RTMUX_TIMEOUT_SCALE
export QEMU_REGRESS_GDB_ON_TIMEOUT=0 QEMU_REGRESS_DUMP_EVERY=0
scripts/qemu-regress.sh --mode syscall-testing --keep-logs --timeout 5 >ordinary.log
grep -Fq 'PASS     RTMux syscall-testing: PASS' ordinary.log
if QEMU_REGRESS_DUMP_EVERY=300 scripts/qemu-regress.sh --gdb-on-timeout \
        --mode syscall-testing --timeout 5 >diagnostic.log; then
    echo 'diagnostic runner accepted a verdict without a shutdown observation' >&2
    exit 1
fi
grep -Fq 'ended without observing shutdown' diagnostic.log
echo 'PASS: diagnostic syscall-testing requires shutdown evidence'

# A guest verdict precedes poweroff. Serve real QMP queries over the socket
# selected by the runner and keep the guest running through its first query.
cat > scripts/emu.sh <<'GUEST'
#!/usr/bin/env python3
import json
import os
import signal
import socket

opts = os.environ["EMU_QEMU_OPTS"].split()
address = opts[opts.index("-qmp") + 1].split(",")[0]
with socket.socket(socket.AF_UNIX) as server:
    server.bind(address.split(":", 1)[1])
    server.listen()
    print("RTMux syscall-testing: BEGIN", flush=True)
    print("RTMux syscall-testing:", os.environ["GUEST_VERDICT"], flush=True)
    queries = 0
    while True:
        conn, _ = server.accept()
        queries += 1
        ready = os.path.exists("second-dump") if os.environ.get("TEST_DUMPS") else queries > 1
        status = "shutdown" if ready else "running"
        with conn, conn.makefile("rwb") as stream:
            stream.write(b'{"QMP":{}}\n')
            stream.flush()
            for name, reply in (("qmp_capabilities", {}), ("query-status", {"status": status})):
                if json.loads(stream.readline()).get("execute") != name:
                    raise ValueError("expected QMP command " + name)
                if name == "query-status":
                    # The runner may stop the guest as soon as it has the
                    # reply: hold that off until the reply is on record.
                    signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGTERM})
                stream.write(json.dumps({"return": reply}).encode() + b"\n")
                stream.flush()
                if name == "query-status":
                    # Recorded only once the reply has left.
                    with open("qmp-status", "a") as trace:
                        print(status, file=trace)
                    signal.pthread_sigmask(signal.SIG_UNBLOCK, {signal.SIGTERM})
        if ready:
            break
    signal.pause()
GUEST
printf 'running\nshutdown\n' > expected-status
for verdict in PASS FAIL; do
    : > qmp-status
    rc=0
    GUEST_VERDICT="$verdict" QEMU_REGRESS_DUMP_EVERY=300 scripts/qemu-regress.sh \
        --mode syscall-testing --gdb-on-timeout --timeout 15 >"$verdict.log" || rc=$?
    cmp expected-status qmp-status
    grep -Fq 'syscall-testing: QMP reported shutdown' "$verdict.log"
    case "$verdict" in
        PASS) test "$rc" -eq 0 && grep -Fq 'PASS     RTMux syscall-testing: PASS' "$verdict.log" ;;
        FAIL) test "$rc" -eq 1 && grep -Fq 'FAIL     syscall-testing reported guest failure' "$verdict.log" ;;
    esac || exit 1
done
echo 'PASS: diagnostic runner observes shutdown and preserves the guest verdict'

# A shutdown answer which arrives after the deadline is a timeout. Stand in for
# the runner's query itself: each one reports shutdown after 4.2 s, inside its
# own 5 s limit and not before a 4 s deadline, whenever it was sent.
mkdir shim
cat > shim/python3 <<SHIM
#!/bin/sh
if [ "\$1 \$2" = '-I -' ]; then
    cat >/dev/null
    sleep 4.2
    echo shutdown >>'$work/late-queries'
    exit 0
fi
exec '$(command -v python3)' "\$@"
SHIM
chmod +x shim/python3
rc=0
PATH="$work/shim:$PATH" GUEST_VERDICT=PASS GDB=false QEMU_REGRESS_DUMP_EVERY=300 \
    scripts/qemu-regress.sh --mode syscall-testing --gdb-on-timeout --timeout 4 >late.log || rc=$?
test "$rc" -eq 1
grep -Fxq shutdown late-queries
grep -Fq 'FAIL     syscall-testing timed out after 4s' late.log
if grep -Fq 'syscall-testing: QMP reported shutdown' late.log; then
    echo 'diagnostic runner accepted a shutdown reported after its deadline' >&2
    exit 1
fi
echo 'PASS: a shutdown reported after the deadline fails the run'

# Boot 2 passed the suite and powered off, but its second live dump failed.
cat > fake-gdb <<'GDB'
#!/bin/sh
if [ -f first-dump ]; then
    touch second-dump
    echo 'partial thread rows'
    exit 0
fi
touch first-dump
echo 'DUMP COMPLETE'
GDB
chmod +x fake-gdb
rc=0
TEST_DUMPS=1 GUEST_VERDICT=PASS GDB="$work/fake-gdb" QEMU_REGRESS_DUMP_EVERY=1 \
    scripts/qemu-regress.sh --mode syscall-testing --gdb-on-timeout --timeout 15 >dumps.log || rc=$?
test "$rc" -eq 1
grep -Fq 'syscall-testing: QMP reported shutdown' dumps.log
grep -Fq '1 of 2 live dumps incomplete' dumps.log
echo 'PASS: an incomplete live dump fails a successful guest shutdown run'
