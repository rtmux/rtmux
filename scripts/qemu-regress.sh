#! /bin/bash

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TOP_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
# The interpreter for every helper script; the Makefile exports its own.
PYTHON=${PYTHON:-python3}
cd "$TOP_DIR" || exit 1
. "$SCRIPT_DIR/qemu-headless.sh"
. "$SCRIPT_DIR/crash-signatures.sh"
AUTOCONF_H=internal/include/generated/autoconf.h

MODE=syscall-testing
TIMEOUT=180
TIMEOUT_SET=0
TIMEOUT_BASE=

# Seconds a run goes on after the pass marker, for the guest to finish, and that
# a gdb dump of every hart may take. RTMUX_TIMEOUT_SCALE stretches both.
PASS_GRACE=20
HANG_DUMP_S="${HANG_DUMP_TIMEOUT:-120}"
REPEAT=1
LAPS=
SLOW_REAP=
PROCS=
SOAK_HOURS=
SOAK_MINUTES=
SOAK_INTERVAL=60
SOAK_INTERVAL_SET=0
CRASH_ITERATIONS=5000
CRASH_ITERATIONS_SET=0
# QEMU_REGRESS_GDB_ON_TIMEOUT=1 is --gdb-on-timeout for a caller (CI) that
# cannot pass the flag through its make targets.
GDB_ON_TIMEOUT=${QEMU_REGRESS_GDB_ON_TIMEOUT:-0}
# QEMU_REGRESS_DUMP_EVERY=N (with --gdb-on-timeout): also dump the running guest
# every N seconds into MODE-idx.live-K.dump, detach and let it run on. The run
# must still pass, so this checks that a dump leaves a guest it caught merely
# slow as it was.
DUMP_EVERY=${QEMU_REGRESS_DUMP_EVERY:-0}
KEEP_LOGS=$GDB_ON_TIMEOUT
REQUIRE_SUPPORTED=0
DISK_SUITE=0
NVME_SMOKE=0
IDLES_AT_LOGIN=0 # boot modes that idle at login: (set per mode below)
STRESS=0
DIFFERENTIAL=0
NET_LOG_DIFF=0
EXTRA_ARGS=()
TIMEOUT_CMD=
NEEDS_LKL_SERVERS=0
NEEDS_INSTRUMENTATION=0
NEEDS_DEBUG_INJECT=0
NEEDS_STALL_DETECTOR=0
NEEDS_SYSLOG_SMALL=0
NEEDS_MACHINE_K3=0
NEEDS_RAM_PA_END=
EMU_BUILD_DIR=
LKL_EXT4_IMG=
IMAGE_DIR=
NVME_IMG=
NVME_PRE_IMG=
NVME_P8_IMG=
RESTORE_CONFIG=0
CONFIG_SAVE=
AUTOCONF_SAVE=
HAD_CONFIG=0
HAD_AUTOCONF=0
http_pid=
udp_pid=
dns_pid=
payload_pid=
poll_pid=
LAST_LOG=
IOMMU_METADATA_DTB=
IOMMU_METADATA_DTS=
IOMMU_METADATA_ERR=
FDT_CPU_DTB=
FDT_CPU_DTS=
FDT_RESV_DTB=
FDT_RESV_DTS=
FDT_INITRD_DTB=
FDT_INITRD_DTS=
FDT_TB_DTB=
FDT_TB_DTS=
MACHINE_CONFIG_TMP=
FDT_CPU_SEEN=
FDT_CPU_BASE_OPTS=

cleanup()
{
    kill "${http_pid:-}" "${udp_pid:-}" "${dns_pid:-}" "${payload_pid:-}" \
        "${poll_pid:-}" 2>/dev/null || true
    rm -f "${IOMMU_METADATA_DTB:-}" "${IOMMU_METADATA_DTS:-}" \
        "${IOMMU_METADATA_ERR:-}" "${FDT_CPU_DTB:-}" "${FDT_CPU_DTS:-}" \
        "${FDT_RESV_DTB:-}" "${FDT_RESV_DTS:-}" "${FDT_INITRD_DTB:-}" \
        "${FDT_INITRD_DTS:-}" "${FDT_TB_DTB:-}" "${FDT_TB_DTS:-}" \
        "${MACHINE_CONFIG_TMP:-}" \
        "${MACHINE_CONFIG_TMP:+$MACHINE_CONFIG_TMP.old}"
    if [ "$RESTORE_CONFIG" -eq 1 ]; then
        if [ "$HAD_CONFIG" -eq 1 ]; then
            cp "$CONFIG_SAVE" .config
        else
            rm -f .config
        fi

        # Always drop autoconf.h rather than restoring a saved copy. Restoring
        # it preserved any .config/autoconf.h mismatch forever, and since the
        # copy lands newer than the restored .config, make considered it
        # up-to-date: a later build then silently used the wrong CONFIG_* set.
        # That is how an instrumented kernel got booted for a non-instrumented
        # mode. Deleting it costs one regeneration and cannot go stale.
        rm -f "$AUTOCONF_H"
        rm -f "$CONFIG_SAVE" "$AUTOCONF_SAVE"
        RESTORE_CONFIG=0
    fi
}

# Clean up once, on the way out. A signal ends the run rather than letting it
# resume after cleanup(), which could then install a half-written .config, and
# is raised again with its handler reset, so that the EXIT trap still runs and a
# calling shell sees the script die by it and stops.
trap cleanup EXIT
trap 'trap - INT; kill -INT $$' INT
trap 'trap - TERM; kill -TERM $$' TERM

find_mkfs_ext4()
{
    if [ -n "${MKFS_EXT4:-}" ]; then
        command -v "$MKFS_EXT4"
        return
    fi
    command -v mkfs.ext4 2>/dev/null ||
        for f in /opt/homebrew/opt/e2fsprogs/sbin/mkfs.ext4 \
                 /usr/local/opt/e2fsprogs/sbin/mkfs.ext4; do
            if [ -x "$f" ]; then
                printf '%s\n' "$f"
                break
            fi
        done
}

find_fsck_ext4()
{
    if [ -n "${FSCK_EXT4:-}" ]; then
        command -v "$FSCK_EXT4"
        return
    fi
    command -v fsck.ext4 2>/dev/null || command -v e2fsck 2>/dev/null ||
        for f in /opt/homebrew/opt/e2fsprogs/sbin/fsck.ext4 \
                 /opt/homebrew/opt/e2fsprogs/sbin/e2fsck \
                 /usr/local/opt/e2fsprogs/sbin/fsck.ext4 \
                 /usr/local/opt/e2fsprogs/sbin/e2fsck \
                 /usr/sbin/fsck.ext4 /usr/sbin/e2fsck \
                 /sbin/fsck.ext4 /sbin/e2fsck; do
            if [ -x "$f" ]; then
                printf '%s\n' "$f"
                break
            fi
        done
}

find_debugfs()
{
    if [ -n "${DEBUGFS:-}" ]; then
        command -v "$DEBUGFS"
        return
    fi
    command -v debugfs 2>/dev/null ||
        for f in /usr/sbin/debugfs /sbin/debugfs \
                 /opt/homebrew/opt/e2fsprogs/sbin/debugfs \
                 /usr/local/opt/e2fsprogs/sbin/debugfs; do
            if [ -x "$f" ]; then
                printf '%s\n' "$f"
                break
            fi
        done
}

resolve_tool()
{
    for t in "$@"; do
        [ -n "$t" ] || continue
        if command -v "$t" >/dev/null 2>&1; then
            echo "$t"
            return 0
        fi
    done
    return 1
}

# Differential FS oracle: extract the ext4 the guest wrote (it lives at sector
# 34 of NVME_IMG, sized like LKL_EXT4_IMG -- see scripts/emu.sh
# refresh_lkl_ext4_partition) and check it with host e2fsprogs.
#
# The guest never cleanly unmounts, so the ext4 journal holds committed but
# uncheckpointed transactions. Replay the journal first on the temp copy (-E
# journal_only, which ONLY replays -- it runs no repair passes, so unlike
# -fy/-fp it cannot silently launder genuine lkl-fsd corruption), so the check
# sees the filesystem a normal mount would observe, then gate on a read-only
# `e2fsck -fn`: exit non-zero on any real structural damage (bad inode, bitmap,
# directory). Verified both directions with e2fsprogs 1.47: the guest image
# passes, and corrupting its inode table makes the -fn pass exit non-zero.
# (journal_only needs a Linux e2fsck; on a host where it errors the replay is a
# no-op and the -fn pass still catches structural damage in the on-disk image.)
differential_fs_check()
{
    local fsck debugfs size sectors work dump rc

    fsck="$(find_fsck_ext4 || true)"
    if [ -z "$fsck" ]; then
        echo "  DIFF     FAIL: fsck.ext4/e2fsck not found; install e2fsprogs" >&2
        return 1
    fi
    debugfs="$(find_debugfs || true)"
    if [ -z "$debugfs" ]; then
        echo "  DIFF     FAIL: debugfs not found; install e2fsprogs" >&2
        return 1
    fi
    if [ ! -f "$NVME_IMG" ] || [ ! -f "$LKL_EXT4_IMG" ]; then
        echo "  DIFF     FAIL: nvme/ext4 image missing for differential check" >&2
        return 1
    fi
    size="$(wc -c <"$LKL_EXT4_IMG")"
    sectors=$(( size / 512 ))
    work="$(mktemp /tmp/rtmux-diff-ext4.XXXXXX)"
    dump="$(mktemp -d /tmp/rtmux-diff-dump.XXXXXX)"
    dd if="$NVME_IMG" bs=512 skip=34 count="$sectors" of="$work" status=none

    echo "  DIFF     replaying journal (e2fsck -E journal_only)"
    "$fsck" -y -E journal_only "$work" >/tmp/rtmux-diff-replay.log 2>&1 || true
    echo "  DIFF     e2fsck -fn on the recovered ext4"
    "$fsck" -fn "$work" >/tmp/rtmux-diff-fsck.log 2>&1
    rc=$?
    if [ "$rc" -ne 0 ]; then
        echo "  DIFF     FAIL: guest-written ext4 not clean under e2fsck (rc=$rc)"
        cat /tmp/rtmux-diff-fsck.log >&2
        rm -rf "$dump" "$work"
        return 1
    fi

    echo "  DIFF     reading recovered ext4 with debugfs"
    if ! "$debugfs" -R "cat /hello.txt" "$work" >"$dump/hello.txt" \
            2>/tmp/rtmux-diff-debugfs.log ||
       ! printf 'hello from lkl-fsd\n' | cmp -s - "$dump/hello.txt"; then
        echo "  DIFF     FAIL: Linux read-back of hello.txt mismatched" >&2
        cat /tmp/rtmux-diff-debugfs.log >&2
        rm -rf "$dump" "$work"
        return 1
    fi
    for f in /moved.txt /touched.txt /pipe.txt; do
        "$debugfs" -R "stat $f" "$work" >"$dump/stat.out" 2>&1 || true
        if ! grep -Eq 'File not found|not found' "$dump/stat.out"; then
            echo "  DIFF     FAIL: removed lkl-fsd-tree scratch file persisted: $f" >&2
            cat "$dump/stat.out" >&2
            rm -rf "$dump" "$work"
            return 1
        fi
    done
    if [ "$MODE" = "lkl-multi" ] || [ "$MODE" = "lkl-multi-stress" ]; then
        if ! "$debugfs" -R "dump /dl.bin $dump/dl.bin" "$work" \
                >/tmp/rtmux-diff-debugfs.log 2>&1; then
            echo "  DIFF     FAIL: could not read dl.bin with debugfs" >&2
            cat /tmp/rtmux-diff-debugfs.log >&2
            rm -rf "$dump" "$work"
            return 1
        fi
        "$PYTHON" - "$dump/dl.bin" <<'PY'
import pathlib
import sys

p = pathlib.Path(sys.argv[1])
want = bytes(i & 0xff for i in range(8192))
if p.read_bytes() != want:
    raise SystemExit(1)
PY
        if [ "$?" -ne 0 ]; then
            echo "  DIFF     FAIL: Linux read-back of dl.bin mismatched" >&2
            rm -rf "$dump" "$work"
            return 1
        fi
    fi
    rm -rf "$dump" "$work"
    echo "  DIFF     PASS: guest-written ext4 is clean and readable by host e2fsprogs"
    return 0
}

# Host oracle for the shutdown-sync pair: the guest wrote an un-fsynced sentinel
# and shut down within a second, so only the roottask sync sweep can have put it
# on the disk. shutdown-sync must find it intact; the negative variant (shutdown
# -n) must not, or the oracle proves nothing.
differential_sync_check()
{
    local fsck debugfs size sectors work dump rc

    fsck="$(find_fsck_ext4 || true)"
    debugfs="$(find_debugfs || true)"
    if [ -z "$fsck" ] || [ -z "$debugfs" ]; then
        echo "  DIFF     FAIL: e2fsck/debugfs not found; install e2fsprogs" >&2
        return 1
    fi
    if [ ! -f "$NVME_IMG" ] || [ ! -f "$LKL_EXT4_IMG" ]; then
        echo "  DIFF     FAIL: nvme/ext4 image missing for differential check" >&2
        return 1
    fi
    size="$(wc -c <"$LKL_EXT4_IMG")"
    sectors=$(( size / 512 ))
    work="$(mktemp /tmp/rtmux-diff-ext4.XXXXXX)"
    dump="$(mktemp -d /tmp/rtmux-diff-dump.XXXXXX)"
    dd if="$NVME_IMG" bs=512 skip=34 count="$sectors" of="$work" status=none

    "$fsck" -y -E journal_only "$work" >/tmp/rtmux-diff-replay.log 2>&1 || true
    "$fsck" -fn "$work" >/tmp/rtmux-diff-fsck.log 2>&1
    rc=$?
    if [ "$rc" -ne 0 ]; then
        echo "  DIFF     FAIL: ext4 not clean under e2fsck (rc=$rc)" >&2
        cat /tmp/rtmux-diff-fsck.log >&2
        rm -rf "$dump" "$work"
        return 1
    fi

    # The guest copied /hello.txt to /sync-sentinel.txt, so a surviving sentinel
    # must match the seed byte for byte.
    "$debugfs" -R "cat /hello.txt" "$work" >"$dump/hello.txt" \
        2>/tmp/rtmux-diff-debugfs.log || true
    "$debugfs" -R "cat /sync-sentinel.txt" "$work" >"$dump/sentinel.txt" \
        2>>/tmp/rtmux-diff-debugfs.log || true
    if [ ! -s "$dump/hello.txt" ]; then
        echo "  DIFF     FAIL: could not read /hello.txt with debugfs" >&2
        cat /tmp/rtmux-diff-debugfs.log >&2
        rm -rf "$dump" "$work"
        return 1
    fi
    if [ "$MODE" = "shutdown-sync" ] || [ "$MODE" = "shutdown-sync-ignore" ]; then
        if ! cmp -s "$dump/hello.txt" "$dump/sentinel.txt"; then
            echo "  DIFF     FAIL: sentinel did not survive shutdown" >&2
            cat /tmp/rtmux-diff-debugfs.log >&2
            rm -rf "$dump" "$work"
            return 1
        fi
        echo "  DIFF     PASS: shutdown flushed the sentinel; ext4 is clean"
    else
        if [ -s "$dump/sentinel.txt" ]; then
            echo "  DIFF     FAIL: sentinel survived 'shutdown -n'; the oracle does not bite" >&2
            rm -rf "$dump" "$work"
            return 1
        fi
        echo "  DIFF     PASS: 'shutdown -n' lost the sentinel as expected; ext4 is clean"
    fi
    rm -rf "$dump" "$work"
    return 0
}

differential_net_check()
{
    if [ -z "$LAST_LOG" ] || [ ! -s "$LAST_LOG" ]; then
        echo "  DIFF     FAIL: net guest log missing for virtio-net oracle" >&2
        return 1
    fi
    echo "  DIFF     checking virtio-net behavior in $LAST_LOG"
    require_lkl_net_oracle "$LAST_LOG" || return 1
    require_log_patterns "$LAST_LOG" "lkl-netd latency" \
        '^lkl-measure: mode=net samples=' \
        '^lkl-measure: mode=net-rt samples=' || return 1
    echo "  DIFF     PASS: virtio-net HTTP/UDP smoke, latency rows, and copy counters present"
    return 0
}

require_log_patterns()
{
    local log="$1"
    local label="$2"
    local re

    shift 2
    for re in "$@"; do
        if ! grep -Eq "$re" "$log"; then
            echo "  FAIL     ${MODE} missing ${label} evidence: ${re}"
            tail -n 160 "$log"
            return 1
        fi
    done
    return 0
}

require_log_patterns_in_order()
{
    local log="$1"
    local label="$2"

    shift 2
    if ! awk -v mode="$MODE" -v label="$label" '
        BEGIN {
            next_pat = 1
            pat_count = ARGC - 1
            for (i = 1; i < ARGC; i++)
                pat[i] = ARGV[i]
            ARGC = 1
        }
        {
            if (next_pat <= pat_count && $0 ~ pat[next_pat])
                next_pat++
        }
        END {
            if (next_pat <= pat_count) {
                printf("  FAIL     %s missing or out-of-order %s evidence: %s\n",
                       mode, label, pat[next_pat])
                exit 1
            }
        }
    ' "$@" < "$log"; then
        tail -n 160 "$log"
        return 1
    fi
    return 0
}

# What run_one returns, and vcpu-steal.py exits with, for a run that is neither
# a pass nor a failure; the repeat loop runs it again.
RC_INVALID_RUN=3

# mode_fields: the fields of the line of MODE in scripts/qemu-modes.txt, one a
# line; the file's header says what each one means. MODE goes in through the
# environment, as awk -v would expand backslash escapes in it.
mode_fields()
{
    MODE="$MODE" awk '{ sub(/#.*/, "") } $1 == ENVIRON["MODE"] { for (i = 2; i <= NF; i++) print $i }' \
        "$SCRIPT_DIR/qemu-modes.txt"
}

# mode_has KEY: whether MODE's line carries the field KEY, bare or as KEY=VALUE.
mode_has()
{
    mode_fields | grep -qE "^$1(=|\$)"
}

# mode_value KEY: the value of MODE's field KEY=VALUE, empty without one.
mode_value()
{
    mode_fields | sed -n "s/^$1=//p"
}

# Whether this run only records the host's run-queue wait (no verdict), to read
# its long irq-off spans against afterwards: rt-check and rt-check-instr with
# QEMU_REGRESS_STEAL_SAMPLE=1 (a few MB of samples a run, polled every 4 ms).
mode_samples_steal()
{
    [ "${QEMU_REGRESS_STEAL_SAMPLE:-0}" = 1 ] &&
        { [ "$MODE" = "rt-check" ] || [ "$MODE" = "rt-check-instr" ]; }
}

# Whether this run can have its late wakes audited against host scheduling
# (scripts/vcpu-steal.py): the modes that run the wake-latency probe, on a host
# that accounts run-queue wait per thread, with a QEMU that can timestamp the
# probe's beacons. QEMU_REGRESS_STEAL_AUDIT=0 turns it off, and an icount run
# needs none: its clock does not see the host.
steal_audit_available()
{
    mode_has wake-probe || mode_has rt-abuse || mode_samples_steal || return 1
    [ "${QEMU_REGRESS_STEAL_AUDIT:-1}" != 0 ] || return 1
    [ -z "${EMU_ICOUNT:-}" ] || return 1
    [ -r /proc/self/schedstat ] || return 1
    # emu.sh splits EMU_QEMU_OPTS on white space, and the trace file's name
    # goes through it.
    case "$1" in *[[:space:]]*) return 1 ;; esac
    command -v "$PYTHON" >/dev/null 2>&1 || return 1
    # The same answer for every run: ask QEMU once.
    if [ -z "$STEAL_TRACE_EVENT" ]; then
        STEAL_TRACE_EVENT=no
        if "${QEMU:-qemu-system-riscv64}" -trace help 2>/dev/null |
           grep -qx goldfish_rtc_write; then
            STEAL_TRACE_EVENT=yes
        fi
    fi
    # A sample-only run needs the trace file only to find QEMU, not the event.
    mode_samples_steal || [ "$STEAL_TRACE_EVENT" = yes ]
}
STEAL_TRACE_EVENT=

# The wake-latency probe must have measured every source: a pass that skipped
# one, or that the guest could not judge, is not a pass. A phase the probe left
# to the host audit is settled here.
#
# Returns 0 for a pass, 1 for a failure, and RC_INVALID_RUN for a run the host
# was too loaded to judge (see scripts/vcpu-steal.py), which is neither.
check_preempt_latency()
{
    local log="$1" audit="$2"
    local phase pats=()

    # The cross-hart pass needs a fourth hart.
    for phase in ipc timer timer-crosshart irq; do
        if [ "$phase" != timer-crosshart ] || [ "${CPUS:-1}" -ge 4 ]; then
            pats+=("^preempt-latency: ${phase} (PASS|UNAUDITED) ")
        fi
    done
    require_log_patterns "$log" "wake-latency measurement" "${pats[@]}" ||
        return 1
    if ! grep -Eq '^preempt-latency: (AUDIT-REQUIRED|[a-z-]+ UNAUDITED) ' "$log"; then
        return 0
    fi
    if [ "$audit" -ne 1 ]; then
        echo "  FAIL     ${MODE} has wakes over the bound and no host audit"
        return 1
    fi
    "$PYTHON" "$TOP_DIR/scripts/vcpu-steal.py" audit --expect-samples \
            --trace "${log}.steal-trace" --sched "${log}.steal-sched" \
            < "$log" | sed 's/^/  STEAL    /'
    case "${PIPESTATUS[0]}" in
        0) return 0 ;;
        "$RC_INVALID_RUN") return "$RC_INVALID_RUN" ;;
    esac
    echo "  FAIL     ${MODE} has wakes over the bound that host scheduling does not explain"
    return 1
}

# rt_abuse_host_audit LOG: the critical task missed deadlines. 0 when the host's
# run-queue wait explains them (an invalid run), else 1. When the critical task
# wrote its beacons and left every miss to the audit (rt-abuse-wake lines), each
# miss is placed on the host clock and compared with the wait inside its own
# window (vcpu-steal.py audit; a wait that covers it makes the run invalid, none
# makes it a failure). Without them, the worst lateness is compared with the
# largest wait any thread accumulated over the whole run (vcpu-steal.py window),
# which is coarser: a quiet host's few tens of ms of wait can excuse a miss.
# A log without the guest's summary line, or a sample file the sampler did not
# write, is not explained.
rt_abuse_host_audit()
{
    local log="$1" line late budget rc

    if tr -d '\r' <"$log" | grep -aq '^rt-abuse-wake: AUDIT-REQUIRED '; then
        tr -d '\r' <"$log" |
            "$PYTHON" "$TOP_DIR/scripts/vcpu-steal.py" audit --expect-samples \
                --trace "${log}.steal-trace" --sched "${log}.steal-sched" |
            sed 's/^/  STEAL    /'
        rc="${PIPESTATUS[1]}"
        # Missing samples or trace make the audit itself fail, never fall back.
        # A pass here means every miss lay in host wait on the wake path: the
        # run is still not a pass of the critical task.
        [ "$rc" -eq 0 ] || [ "$rc" -eq "$RC_INVALID_RUN" ]
        return
    fi
    line=$(tr -d '\r' <"$log" | grep -a '^rt-abuse: policy=' | tail -n 1)
    late=$(sed -n 's/.* max_ns=\([0-9][0-9]*\) .*/\1/p' <<<"$line")
    budget=$(sed -n 's/.* budget_ns=\([0-9][0-9]*\) .*/\1/p' <<<"$line")
    [ -n "$late" ] && [ -n "$budget" ] && [ -s "${log}.steal-sched" ] || return 1
    "$PYTHON" "$TOP_DIR/scripts/vcpu-steal.py" window --sched "${log}.steal-sched" \
            --late-ns "$late" --budget-ns "$budget" | sed 's/^/  STEAL    /'
    [ "${PIPESTATUS[0]}" -eq "$RC_INVALID_RUN" ]
}

# rt_abuse_hog_check LOG AUDITED: the critical task was starved by hogs the
# guest ran above it, so every late wake has a cause the host did not share. The
# audit must say so (exit 1): a pass or an undecided answer on a host that did
# not stall QEMU would mean it excuses real starvation. Returns 0 when it
# refuses to excuse them, RC_INVALID_RUN when the host's own waits cover the
# wakes (a loaded host: nothing can be concluded), and 1 otherwise.
rt_abuse_hog_check()
{
    local log="$1" audited="$2" rc out

    if [ "$audited" -ne 1 ]; then
        echo "  FAIL     ${MODE} needs the host audit (host run-queue accounting and a QEMU with the goldfish_rtc_write trace event)"
        return 1
    fi
    if ! tr -d '\r' <"$log" | grep -aq '^rt-abuse-wake: AUDIT-REQUIRED '; then
        echo "  FAIL     ${MODE} left no wakes to the host audit"
        return 1
    fi
    out=$(tr -d '\r' <"$log" |
        "$PYTHON" "$TOP_DIR/scripts/vcpu-steal.py" audit --expect-samples \
            --trace "${log}.steal-trace" --sched "${log}.steal-sched" 2>&1)
    rc=$?
    sed 's/^/  STEAL    /' <<<"$out" | tail -n 12
    case "$rc" in
    1)
        # Exit 1 is also what unusable samples give: only the audit's own
        # verdict on the wakes counts as a refusal to excuse them.
        grep -q '^vcpu-steal: FAIL [0-9][0-9]* samples over the bound' <<<"$out" && return 0
        return 1
        ;;
    0 | "$RC_INVALID_RUN") return "$RC_INVALID_RUN" ;;
    esac
    return 1
}

require_lkl_net_oracle()
{
    local log="$1"

    require_log_patterns "$log" "lkl-netd bring-up" \
        'lkl-netd: lkl_start_kernel returned' \
        'lkl-netd: ifindex=[1-9][0-9]*' \
        'lkl-netd: if0 10\.0\.2\.15/24 gw 10\.0\.2\.2' \
        'lkl-netd: serving /net' || return 1
    require_log_patterns "$log" "lkl-netd smoke" \
        'verify-lkl-net: ping' \
        'verify-lkl-net: httpget body length ok' \
        'verify-lkl-net: wget body length ok' \
        'verify-lkl-net: nc http body length ok' \
        'verify-lkl-net: udp payload ok' || return 1
    require_log_patterns "$log" "net bounce" \
        '^net_bounce_rx_bytes [1-9][0-9]*' \
        '^net_bounce_tx_bytes [1-9][0-9]*'
}

require_lkl_fsd_oracle()
{
    local log="$1"
    local require_write="$2"

    require_log_patterns "$log" "lkl-fsd bring-up" \
        'lkl-fsd: lkl_start_kernel returned' \
        'lkl-fsd: serving /dev/nvme0n1p1 at /fs/root' || return 1
    if [ "$require_write" -eq 1 ]; then
        require_log_patterns "$log" "LKL block copy" \
            '^lkl_block_read_bytes [1-9][0-9]*' \
            '^lkl_block_write_bytes [1-9][0-9]*'
    else
        require_log_patterns "$log" "LKL block copy" \
            '^lkl_block_read_bytes [1-9][0-9]*'
    fi
}

require_lkl_mode_oracle()
{
    local log="$1"

    case "$MODE" in
        syscall-testing-disk)
            # With ext4 mounted the rename cases must have run, not skipped.
            if [ "$NEEDS_LKL_SERVERS" -eq 1 ]; then
                require_log_patterns "$log" "ext4 rename cases" \
                    'PASS  rename ext4 over an existing file' \
                    'PASS  rename ext4 into another directory' \
                    'PASS  rename into a mount inside ext4 is EXDEV' \
                    'PASS  ext4 gives a new file to its creator' \
                    'PASS  vi gives no new group access on ext4' \
                    'PASS  lkl-fsd refuses an ext4 FIFO and serves on' \
                    'PASS  an ext4 FIFO named as a directory is ENOTDIR' \
                    'PASS  ext4 busy probes overlapped a request of the load' \
                    'PASS  a busy lkl-fsd refuses no operation on a name' \
                    'PASS  vi saves while lkl-fsd is busy' \
                    'PASS  vi saves through an ext4 symlink' \
                    'PASS  rename from ext4 to romfs is EXDEV'
            fi
            ;;
        lkl-netd-http|lkl-netd-http-isolated|lkl-netd-http-split)
            require_lkl_net_oracle "$log"
            ;;
        lkl-fsd-tree)
            require_lkl_fsd_oracle "$log" 1
            ;;
        lkl-fsd-tree-isolated|lkl-fsd-tree-split)
            require_lkl_fsd_oracle "$log" 0
            ;;
        lkl-multi)
            require_lkl_net_oracle "$log" || return 1
            require_lkl_fsd_oracle "$log" 1
            ;;
    esac
}

# The roottask sync sweep logs "sync: start" and "sync: done t=<ms>"; the modes
# below pin what it did. The toolbox suite runs the sync applet and then
# shutdown, so it sweeps twice.
require_sync_log_oracle()
{
    local log="$1" n t

    case "$MODE" in
        toolbox)
            n="$(grep -c 'sync: done t=' "$log")"
            if [ "$n" -lt 2 ]; then
                echo "  FAIL     ${MODE} expected 2 sync sweeps (sync + shutdown), saw ${n}"
                tail -n 160 "$log"
                return 1
            fi
            require_log_patterns "$log" "sync sweep" 'sync: start' || return 1
            ;;
        shutdown-sync)
            require_log_patterns "$log" "sync sweep" \
                'sync: start' 'sync: done t=' || return 1
            ;;
        shutdown-sync-negative)
            if grep -q 'sync: start' "$log"; then
                echo "  FAIL     ${MODE} shutdown -n still ran the sync sweep"
                tail -n 160 "$log"
                return 1
            fi
            ;;
        shutdown-sync-wedge)
            n="$(grep -c 'sync timeout: ' "$log")"
            t="$(sed -n 's/.*sync: done t=\([0-9][0-9]*\).*/\1/p' "$log" | tail -n 1)"

            # The only mount is wedged past the kernel unblock request: the
            # sweep abandons its worker at the 2 s budget plus a 250 ms grace.
            if [ "$n" -ne 1 ] || [ -z "$t" ] || [ "$t" -lt 2000 ] ||
               [ "$t" -gt 2500 ]; then
                echo "  FAIL     ${MODE} want one sync timeout and 2000<=t<=2500 ms, saw ${n} timeout(s), t=${t:-none}"
                tail -n 160 "$log"
                return 1
            fi
            ;;
        shutdown-sync-ignore)
            n="$(grep -c 'sync timeout: ' "$log")"
            t="$(sed -n 's/.*sync: done t=\([0-9][0-9]*\).*/\1/p' "$log" | tail -n 1)"

            # One wedged mount costs its 2 s budget; the healthy ext4 flush
            # after it adds its commit time, well inside the 8 s sweep cap.
            if [ "$n" -ne 1 ] || [ -z "$t" ] || [ "$t" -lt 2000 ] ||
               [ "$t" -gt 7000 ]; then
                echo "  FAIL     ${MODE} want one sync timeout and 2000<=t<=7000 ms, saw ${n} timeout(s), t=${t:-none}"
                tail -n 160 "$log"
                return 1
            fi
            ;;
    esac
    return 0
}

usage()
{
    cat <<'EOF'
usage: scripts/qemu-regress.sh [options] [-- extra emu args...]

Options:
  --mode NAME       Guest rtmux.run mode: syscall-testing,
                    posix-cap-boundary, loader-negative, syscall-testing-disk,
                    spawn-storm (8x100 concurrent posix_spawn),
                    crash-storm (5000 crashing children of five kinds under a
                    10 ms heartbeat; scripts/crash-storm-check.sh),
                    rt-abuse (a SCHED_FIFO periodic task under hogs, the crash
                    storm, NVMe, console and filesystem-fill load and a
                    server-fault containment scenario; CPUS=4 by default;
                    scripts/rt-abuse-check.py), rt-abuse-instr (the same with
                    CONFIG_INSTRUMENTATION=y), rt-abuse-hog (the critical
                    task starved by FIFO 62 hogs on every hart: the host audit
                    must not excuse its late wakes; needs the host audit),
                    soak (the full suite in laps under rt-abuse's periodic task,
                    with a resource census every minute, for --hours or
                    --minutes, or for --laps laps; scripts/soak-check.py),
                    pci-nvme-smoke, boot-guard-split (boot with 512 MiB, where
                    the ksys stack guard page splits a megapage),
                    rt-check, leak-gate (opt-in killspawn + laps),
                    version-skew (kernel and initramfs from two trees; expects one
                    "version skew:" line),
                    rt-check-instr (rt-check with CONFIG_INSTRUMENTATION=y),
                    debug-inject (CONFIG_DEBUG_INJECT=y; stall hart 1 for 3 s),
                    loan-privatize (held channel loan and fresh private mappings),
                    fdmem-scan (instrumented dense/sparse mapping-index test),
                    fdmem-scan-max (opt-in heap-reserve probe, 2 MiB roottask heap),
                    loader-fd-baseline (quiet zero-inherited-fd counter test),
                    timer-overdue (1 ms sleep beside a thread create loop; CPUS=1;
                      with CPUS>=2, short sleeps beside a busy boot hart instead),
                    wait-many (waitpid finds the oldest of 257 unreaped
                    children, in a 1024 MiB guest),
                    pte-partial (focused page-table, alias and zero-failure tests),
                    reply-claim (focused message claim and wake tests; CPUS>=4),
                    long-send-destroy (only reply-claim's
                    long_send_destroyed_midway; CPUS>=4),
                    hart-watchdog (CONFIG_STALL_DETECTOR=y + CONFIG_DEBUG_INJECT=y;
                    stall hart 2 for 3 s, expect one neighbour-watchdog report),
                    hart-watchdog-console (as hart-watchdog, with the stalled hart
                    holding the console lock: the report must still appear),
                    hart-watchdog-idle (CONFIG_STALL_DETECTOR=y; 60 s idle,
                    expect no report),
                    roottask-wait-watch (CONFIG_STALL_DETECTOR=y; a server
                    holds two sync requests for 8 s, expect two
                    "liveness:" lines naming the reply-blocked roottask thread),
                    hang-inject (hang all but one hart; needs --gdb-on-timeout,
                    passes on a complete per-hart dump),
                    crash-inject (crash the kernel; needs --gdb-on-timeout,
                    passes on a complete per-hart dump taken after the crash),
                    crash-inject-shutdown (a crash report, then the SBI
                    power-off a roottask crash ends in; needs
                    --gdb-on-timeout, passes on a complete dump of the
                    stopped guest),
                    startup-crash (CONFIG_DEBUG_INJECT=y; crash during startup,
                    expect the message and "1 arrived, 1 expected" in the dump),
                    tlb-shootdown-late (CONFIG_DEBUG_INJECT=y; a long
                    debug print across TLB shootdowns, then hold hart 1
                    across one below and past the report limit, expect
                    one report, naming hart 1, near the limit),
                    load-pa-mismatch (the flat image of a K3 kernel, linked at
                    0x102200000, which QEMU loads at 0x80200000; startup must
                    crash naming both addresses instead of hanging),
                    ram-pa-end-low (a kernel with CONFIG_RAM_PA_END=0x88000000
                    on 256 MiB of RAM; startup must crash naming the RAM and
                    the bounds),
                    tickless-idle (quiet-hart tick drop + one-shot deadline),
                    fault-recovery (fault taxonomy smoke),
                    monotonic-time (continuous clock across a skipped-tick gap),
                    icount-gate (exact instruction counts of named kernel
                    paths; CPUS=1 on the instruction-count clock, checked
                    against docs/rt-budgets.md),
                    timer-coupling (timer lateness on a non-boot hart while
                    another thread walks the shared timer wheel; reported,
                    not checked; CPUS=4 on the instruction-count clock),
                    pi-inversion-xfail, rcu-lookup-measure, revoke-stress,
                    lock-debug (8-hart FIFO ticket and lock rank checks),
                    smp-invariants (CPUS=8 bounded SMP invariant smoke; it
                    and preempt-latency audit every wake over the latency
                    bound against host scheduling with scripts/vcpu-steal.py,
                    QEMU_REGRESS_STEAL_AUDIT=0 turns that off; EMU_ICOUNT=1
                    runs either on QEMU's instruction-count clock, where the
                    bound is checked without the host),
                    syslog-wrap (CONFIG_ROOTTASK_SYSLOG_SIZE=4096; /sys/log
                    wrap and EOVERFLOW),
                    serial-unblock (dev-serial-8250 drops a SIGKILLed parked
                    reader, and poll/select see terminal readiness;
                    the host injects each UART byte the guest asks for),
                    irq-notify (guest IRQ notification smoke; run it with
                    EMU_QEMU_OPTS="-dtb X" to boot a patched DTB; every
                    latency attempt must end ok, none early or timeout),
                    irq-notify-suppress (irq-notify --suppress-one: one seeded
                    attempt has its IRQ gated off and must time out 1.0-1.1 s
                    after arm),
                    irq-notify-hold (CONFIG_DEBUG_INJECT=y, 4 or more harts;
                    irq-notify --hold-dispatch: some channel IRQ dispatches
                    are held open after delivery until the receiver, on
                    another hart, has read the level, which releases them;
                    every wake must find the level masked and every
                    attempt end ok; then holds across interrupt hand-overs:
                    a dispatch across an exit's hand-over must wake the
                    waiting heir, a claim across the last detach or a
                    detach and attach must reach the next attachment, a
                    delivery held before its pending mark must wake an
                    heir that began to wait, an interrupt an exiting IST
                    never saw must reach its heir (and one it saw must not),
                    and a hand-over must pass an exited thread over),
                    fdt-cpu-status (disables cpu@1 in the QEMU DTB, once with
                    status before mmu-type and once after, and requires the
                    kernel to withhold that hart yet pass irq-notify),
                    timebase-24mhz (a DTB timebase of 24 MHz, which does not
                    divide 10^9: the kernel must boot to login with the
                    multiply-shift conversion),
                    sstc-absent (a CPU without Sstc and the DTB QEMU generates
                    for it, which does not list sstc: the kernel must choose
                    the SBI timer and boot to login),
                    sstc-partial (a DTB that lists sstc on hart 0 only: the
                    kernel must choose the SBI timer and boot to login),
                    no-plic (QEMU virt with aia=aplic-imsic, which has no PLIC;
                    the kernel must say so and start init, and dev-nvme's
                    interrupt attach must fail with EINVAL),
                    no-plic-seip (CONFIG_DEBUG_INJECT=y; no-plic with SIE.SEIE
                    set and an IMSIC interrupt pending on the last CPU: the
                    external interrupt must crash in plic_claim()),
                    no-plic-k3 (a MACHINE_SPACEMIT_K3 kernel with the K3
                    addresses on plain virt with 8 GiB and the initramfs
                    above 4 GiB; the kernel must ignore virt's PLIC and boot
                    as in no-plic),
                    interactive-smoke, boot,
                    devmem-high (8 GiB of RAM; a /dev/mem read of RAM above
                    4 GiB must be refused, as below it, and SEEK_END, stat
                    and memobj_info must cover it),
                    boot-reserve (check a 4 GiB reservation, the only aligned
                    span in a fragmented bank, a bank whose larger pieces are
                    taken, and oversized or malformed -R arguments),
                    lkl-host-selftest, lkl-fsd-crash, lkl-fsd-tree,
                    lkl-fsd-flush (fsync, sync, O_SYNC and O_DSYNC writes and
                    shutdown on the LKL ext4 mount each reach the NVMe disk as
                    FLUSH),
                    lkl-fsd-flush-fail (every FLUSH fails, and fsync and an
                    O_DSYNC write get EIO),
                    lkl-fsd-tree-split (pins lkl-measure load to CPU1 and the
                    native RT probe to CPU0), lkl-fsd-tree-isolated (also pins
                    lkl-fsd to CPU1), lkl-fsd-tricky (lkl-fsd reads a
                    host-authored ext4 with hardlinks/sparse/big dir),
                    lkl-fsd-vi-reset (resets the machine through QMP after vi's
                    save and again before its rename, and reads the file back
                    from ext4; needs python3),
                    lkl-netd-crash, lkl-netd-direct-denied, lkl-netd-http,
                    lkl-netd-http-split, lkl-netd-http-isolated, lkl-netd-revoke,
                    lkl-netd-stale, lkl-netd-poll (poll() on lkl-netd data
                    sockets, and blocking reads and writes of them, against
                    a host peer on 127.0.0.1:8004-8012),
                    lkl-netd-poll-spent (the same with no notify retries
                    left, so every arm takes the last-attempt path),
                    lkl-multi (boots lkl-fsd and lkl-netd together and
                    exercises both domains concurrently), or lkl-multi-crash
                    (crashes lkl-netd mid-workload and checks lkl-fsd survives),
                    lkl-iommu-probe (boots QEMU with virtio-iommu-pci and
                    requires pci-server to enumerate it),
                    lkl-iommu-sys-probe (boots QEMU with virt,iommu-sys=on and
                    requires the typed system-IOMMU resource plus retained DDT
                    modes),
                    lkl-iommu-metadata (boots a patched DTB fixture proving
                    MMIO virtio IOMMU metadata preservation),
                    lkl-iommu-domain-preflight (same patched DTB fixture,
                    plus synthetic DID-42 domain allow/deny probing),
                    lkl-netd-iommu-fail-closed (same patched DTB fixture,
                    but verifies lkl-netd refuses the delegated device),
                    lkl-iommu-domain, lkl-iommu-dma-deny, lkl-iommu-revoke
                    (also require an MMIO virtio iommus binding),
                    tracelogger, tracelogger-kcall, tracelogger-lkl-fsd,
                    tracelogger-lkl-netd,
                    opts-pse51,
                    shutdown-sync (leave an un-fsynced file on the LKL ext4
                    mount and shut down; with --differential the host checks
                    the file reached the disk), shutdown-sync-negative (same
                    with `shutdown -n`, which must lose the file),
                    shutdown-sync-wedge (a mount whose only dispatch thread
                    never takes the unblock request; the sweep must still end
                    in 2.0-2.5 s), shutdown-sync-ignore (a mount that never answers the sync
                    request, visited before a healthy LKL ext4 mount; the sweep must time
                    out once on it, in 2-7 s, and with --differential still
                    flush the ext4 sentinel), or
                    tracelogger-lkl-netd-default (default: syscall-testing)
                    syscall-testing-disk boots the suite from the /usr romfs
                    block device (a dedicated nvme-tests.img) instead of the cpio;
                    with CONFIG_LKL_SERVERS=y it also mounts ext4 for the rename
                    cases.
                    pci-nvme-smoke asserts the PCI/NVMe bring-up diagnostics
                    (ECAM, BAR0 map, vendor id, GPT, IRQ/MSI vector, mainfs mount),
                    that one fsync of the disk sends one NVMe FLUSH, and that
                    romfs reads /usr 4 KiB a command.
  --timeout SEC     Per-boot timeout in seconds (default: 180; LKL
                    single-server modes: 60; lkl-multi/lkl-multi-crash: 180;
                    lkl-multi --stress: 360). RTMUX_TIMEOUT_SCALE (an integer
                    or decimal >= 1, default 1) multiplies it, rounded up, for
                    a loaded host, with the other waits for guest progress
  --repeat N        Number of boots to run (default: 1)
  --laps N          any suite mode (one that runs syscall_testing): run it N
                    times in one boot (guest rtmux.laps=N) and require N
                    'lap=<n> PASS' lines; a mode that never runs the suite
                    prints none and fails. Not serial-unblock, whose input the
                    host sends once per boot, the rt-abuse modes,
                    whose checker judges one run, nor loader-fd-baseline,
                    timer-overdue, wait-many and the fdmem-scan modes, one probe
                    per boot
  --slow-reap MS     leak-gate: the negative control. Builds the debug-inject
                    kernel and holds one killspawn round's reap for MS ms
                    (101 to 10000; guest rtmux.slow_reap=MS); the gate must
                    then FAIL
  --crash-iterations N
                    crash-storm: crashing children per storm (default 5000)
  --hours N, --minutes N
                    soak: start no lap after N hours (or minutes); the lap in
                    progress then finishes. Without either, soak needs --laps
  --soak-interval S soak: seconds between census samples (default 60; at most
                    what soak-check.py --max-interval prints, 66 s for its
                    10-minute rolling windows)
  --procs N         spawn-storm: keep N idle processes alive across the storm
                    (guest rtmux.spawn_procs=N) and print the kernel's teardown
                    cost (pshut) and longest interrupts-off window (irqoff)
                    logged before the storm ends (cumulative since boot: the
                    storm's 800 exits are all but one of the pshut samples);
                    forces CONFIG_INSTRUMENTATION=y; at most 256 residents;
                    above 100 the guest gets 2 MiB more RAM per resident
  --gdb-on-timeout  On a timeout or unexpected crash, dump every hart through a live gdb stub
                    (scripts/gdb/dump-state.gdb) into build/lkl-logs/MODE-N.dump
                    before killing QEMU; implies --keep-logs.
                    QEMU_REGRESS_DUMP_EVERY=N also dumps the running guest
                    every N seconds and lets it run on. In syscall-testing
                    this keeps observing after PASS until QMP reports shutdown
                    (requires python3).
  --keep-logs       Keep passing logs (at build/lkl-logs/MODE-idx.log) instead
                    of deleting them; IOMMU DTB preflights also keep
                    build/lkl-logs/MODE-iommu.{dtb,dts}
  --require-supported
                    Fail instead of skipping an unsupported host-gated mode
  --stress          With --mode lkl-multi, run the sustained dual-LKL stress
                    loop (many net->fs cycles) to guard the timer-fire ceiling
  --differential    Post-boot oracle: for an ext4-producing mode
                    (lkl-fsd-tree/lkl-multi/lkl-multi --stress) e2fsck the
                    guest-written ext4; for shutdown-sync[-negative|-ignore] e2fsck it
                    and read the sentinel back; for lkl-netd-http, check delegated
                    virtio-net smoke, latency rows, and copy counters
EOF
}

if command -v timeout >/dev/null 2>&1; then
    TIMEOUT_CMD=timeout
elif command -v gtimeout >/dev/null 2>&1; then
    TIMEOUT_CMD=gtimeout
else
    echo "qemu-regress: need timeout or gtimeout in PATH" >&2
    exit 2
fi

qemu_has_device()
{
    "${QEMU_HEADLESS_ENV[@]}" "${QEMU:-qemu-system-riscv64}" \
        -machine none \
        "${QEMU_HEADLESS_PROBE_OPTS[@]}" \
        -device help 2>/dev/null |
        grep -q "name \"$1\""
}

qemu_device_usable_on_virt()
{
    local device="$1"

    "$TIMEOUT_CMD" 3 "${QEMU_HEADLESS_ENV[@]}" "${QEMU:-qemu-system-riscv64}" \
        -machine virt,graphics=off \
        "${QEMU_HEADLESS_PROBE_OPTS[@]}" \
        -device "$device" \
        -S </dev/null >/dev/null 2>&1
    [ "$?" -eq 124 ]
}

qemu_machine_usable()
{
    local machine="$1"

    "$TIMEOUT_CMD" 3 "${QEMU_HEADLESS_ENV[@]}" "${QEMU:-qemu-system-riscv64}" \
        -machine "$machine" \
        "${QEMU_HEADLESS_PROBE_OPTS[@]}" \
        -S </dev/null >/dev/null 2>&1
    [ "$?" -eq 124 ]
}

append_qemu_machine_opt()
{
    local opt="$1"

    case ",${EMU_QEMU_MACHINE_OPTS:-}," in
        *,"$opt",*) return 0 ;;
    esac
    export EMU_QEMU_MACHINE_OPTS="${EMU_QEMU_MACHINE_OPTS:-},$opt"
}

setup_pci_iommu_or_skip()
{
    if qemu_has_device riscv-iommu-pci &&
       qemu_device_usable_on_virt riscv-iommu-pci; then
        export EMU_QEMU_OPTS="${EMU_QEMU_OPTS:+$EMU_QEMU_OPTS }-device riscv-iommu-pci"
        return 0
    fi
    if qemu_has_device virtio-iommu-pci &&
       qemu_device_usable_on_virt virtio-iommu-pci,class=0x0806; then
        export EMU_QEMU_OPTS="${EMU_QEMU_OPTS:+$EMU_QEMU_OPTS }-device virtio-iommu-pci,class=0x0806"
        return 0
    fi

    echo "  UNSUPPORTED ${MODE}: no usable QEMU PCI IOMMU device for virt"
    if [ "$REQUIRE_SUPPORTED" -eq 1 ]; then
        exit 2
    fi
    exit 0
}

setup_system_iommu_or_skip()
{
    if qemu_machine_usable virt,graphics=off,iommu-sys=on; then
        append_qemu_machine_opt iommu-sys=on
        return 0
    fi

    echo "  UNSUPPORTED ${MODE}: no usable QEMU system IOMMU for virt"
    if [ "$REQUIRE_SUPPORTED" -eq 1 ]; then
        exit 2
    fi
    exit 0
}

system_iommu_mmio_binding_in_dts()
{
    awk '
        /iommu@/ {
            in_iommu = 1
            in_compat = 0
            iommu_compat = 0
            iommu_phandle_candidate = ""
        }
        in_iommu && /compatible[[:space:]]*=/ { in_compat = 1 }
        in_iommu && in_compat {
            n = split($0, compat, /"/)
            for (i = 2; i <= n; i += 2) {
                if (compat[i] == "riscv,iommu")
                    iommu_compat = 1
            }
            if ($0 ~ /;/)
                in_compat = 0
        }
        in_iommu && /(^|[[:space:]])(linux,)?phandle[[:space:]]*=/ {
            line = $0
            sub(/^.*(linux,)?phandle[[:space:]]*=[[:space:]]*</, "", line)
            split(line, cells, /[[:space:]>]/)
            iommu_phandle_candidate = cells[1]
        }
        in_iommu && /^[[:space:]]*};/ {
            if (iommu_compat && iommu_phandle_candidate != "")
                iommu_phandles[iommu_phandle_candidate] = 1
            in_iommu = 0
        }
        /virtio_mmio@/ {
            in_virtio = 1
            in_iommus = 0
            seen_iommus_cell = 0
        }
        in_virtio && /iommus[[:space:]]*=/ {
            in_iommus = 1
            seen_iommus_cell = 0
        }
        in_virtio && in_iommus {
            line = $0
            sub(/^.*iommus[[:space:]]*=[[:space:]]*</, "", line)
            sub(/^[[:space:]]*/, "", line)
            sub(/^[[:space:]]*</, "", line)
            split(line, cells, /[[:space:]>]/)
            if (!seen_iommus_cell && cells[1] != "") {
                virtio_iommus[cells[1]] = 1
                seen_iommus_cell = 1
            }
            if ($0 ~ /;/)
                in_iommus = 0
        }
        in_virtio && /^[[:space:]]*};/ {
            in_virtio = 0
        }
        END {
            for (phandle in iommu_phandles) {
                if (virtio_iommus[phandle])
                    found = 1
            }
            exit found ? 0 : 1
        }
    ' "$1"
}

keep_system_iommu_dtb_artifacts()
{
    local dtb="$1"
    local dts="$2"
    local err="$3"
    local out="build/lkl-logs/${MODE}-iommu"
    if [ -n "${QEMU_REGRESS_LOG_DIR:-}" ]; then
        out="$QEMU_REGRESS_LOG_DIR/${MODE}-iommu"
    fi

    [ "$KEEP_LOGS" -eq 1 ] || return 0
    mkdir -p "$(dirname "$out")"
    rm -f "${out}.dtb" "${out}.dts" "${out}.err"
    if [ -s "$dtb" ]; then
        cp "$dtb" "${out}.dtb"
        echo "  INFO ${MODE}: kept QEMU system-IOMMU DTB ${out}.dtb"
    fi
    if [ -s "$dts" ]; then
        cp "$dts" "${out}.dts"
        echo "  INFO ${MODE}: kept decoded QEMU system-IOMMU DTS ${out}.dts"
    fi
    if [ -s "$err" ]; then
        cp "$err" "${out}.err"
        echo "  INFO ${MODE}: kept QEMU system-IOMMU stderr ${out}.err"
    fi
}

setup_system_iommu_mmio_binding_or_skip()
{
    local dtb dts

    if ! command -v dtc >/dev/null 2>&1; then
        echo "  UNSUPPORTED ${MODE}: dtc is required to inspect QEMU system-IOMMU bindings"
        if [ "$REQUIRE_SUPPORTED" -eq 1 ]; then
            exit 2
        fi
        exit 0
    fi

    dtb="$(mktemp /tmp/rtmux-iommu-dtb.XXXXXX)"
    dts="$(mktemp /tmp/rtmux-iommu-dts.XXXXXX)"
    local net_device

    net_device="virtio-net-device,netdev=rtmuxnet,iommu_platform=on"
    net_device="${net_device},mac=52:54:00:12:34:56"
    if ! "${QEMU_HEADLESS_ENV[@]}" "${QEMU:-qemu-system-riscv64}" \
            -machine virt,graphics=off,iommu-sys=on,dumpdtb="$dtb" \
            -m 256M \
            -netdev user,id=rtmuxnet \
            -device "$net_device" \
            -nographic -serial none -monitor none -S \
            >/dev/null 2>"$dts.err"; then
        keep_system_iommu_dtb_artifacts "$dtb" "$dts" "$dts.err"
        rm -f "$dtb" "$dts" "$dts.err"
        echo "  UNSUPPORTED ${MODE}: cannot dump QEMU system-IOMMU DTB"
        if [ "$REQUIRE_SUPPORTED" -eq 1 ]; then
            exit 2
        fi
        exit 0
    fi
    if ! dtc -I dtb -O dts "$dtb" >"$dts" 2>/dev/null; then
        keep_system_iommu_dtb_artifacts "$dtb" "$dts" "$dts.err"
        rm -f "$dtb" "$dts" "$dts.err"
        echo "  UNSUPPORTED ${MODE}: cannot decode QEMU system-IOMMU DTB"
        if [ "$REQUIRE_SUPPORTED" -eq 1 ]; then
            exit 2
        fi
        exit 0
    fi
    keep_system_iommu_dtb_artifacts "$dtb" "$dts" "$dts.err"
    if system_iommu_mmio_binding_in_dts "$dts"; then
        rm -f "$dtb" "$dts" "$dts.err"
        return 0
    fi

    if grep -q 'iommu-map[[:space:]]*=' "$dts"; then
        echo "  UNSUPPORTED ${MODE}: QEMU exposes only PCI iommu-map, not MMIO virtio iommus binding"
    else
        echo "  UNSUPPORTED ${MODE}: QEMU system IOMMU is not bound to MMIO virtio devices"
    fi
    rm -f "$dtb" "$dts" "$dts.err"
    if [ "$REQUIRE_SUPPORTED" -eq 1 ]; then
        exit 2
    fi
    exit 0
}

patch_system_iommu_metadata_dts()
{
    local in_dts="$1"
    local out_dts="$2"
    local stream="$3"
    local phandle

    phandle="$(awk '
        /iommu@/ {
            in_iommu = 1
            in_compat = 0
            iommu_compat = 0
            phandle = ""
        }
        in_iommu && /compatible[[:space:]]*=/ {
            in_compat = 1
        }
        in_iommu && in_compat {
            n = split($0, compat, /"/)
            for (i = 2; i <= n; i += 2) {
                if (compat[i] == "riscv,iommu")
                    iommu_compat = 1
            }
            if ($0 ~ /;/)
                in_compat = 0
        }
        in_iommu && /(^|[[:space:]])(linux,)?phandle[[:space:]]*=/ {
            line = $0
            sub(/^.*(linux,)?phandle[[:space:]]*=[[:space:]]*</, "", line)
            split(line, cells, /[[:space:]>]/)
            phandle = cells[1]
        }
        in_iommu && /^[[:space:]]*};/ {
            if (iommu_compat && phandle != "" && found == "") {
                found = phandle
                exit
            }
            in_iommu = 0
        }
        END { if (found != "") print found }
    ' "$in_dts")"
    [ -n "$phandle" ] || return 1

    awk -v phandle="$phandle" -v stream="$stream" '
        /virtio_mmio@/ {
            in_virtio = 1
            wrote_iommus = 0
            skip_iommus = 0
        }
        in_virtio && /iommus[[:space:]]*=/ {
            if (!wrote_iommus) {
                printf "\t\tiommus = <%s %s>;\n", phandle, stream
                wrote_iommus = 1
            }
            skip_iommus = 1
            if ($0 ~ /;/)
                skip_iommus = 0
            next
        }
        in_virtio && skip_iommus {
            if ($0 ~ /;/)
                skip_iommus = 0
            next
        }
        in_virtio && /^[[:space:]]*};/ {
            if (!wrote_iommus)
                printf "\t\tiommus = <%s %s>;\n", phandle, stream
            in_virtio = 0
        }
        { print }
    ' "$in_dts" >"$out_dts"
}

setup_system_iommu_metadata_or_skip()
{
    local dtb dts patched_dtb patched_dts

    setup_system_iommu_or_skip
    if ! command -v dtc >/dev/null 2>&1; then
        echo "  UNSUPPORTED ${MODE}: dtc is required to build the IOMMU metadata DTB fixture"
        if [ "$REQUIRE_SUPPORTED" -eq 1 ]; then
            exit 2
        fi
        exit 0
    fi

    dtb="$(mktemp /tmp/rtmux-iommu-dtb.XXXXXX)"
    dts="$(mktemp /tmp/rtmux-iommu-dts.XXXXXX)"
    patched_dtb="$(mktemp /tmp/rtmux-iommu-patched-dtb.XXXXXX)"
    patched_dts="$(mktemp /tmp/rtmux-iommu-patched-dts.XXXXXX)"
    IOMMU_METADATA_DTB="$patched_dtb"
    IOMMU_METADATA_DTS="$patched_dts"
    IOMMU_METADATA_ERR="$dts.err"

    local net_device
    net_device="virtio-net-device,netdev=rtmuxnet,iommu_platform=on"
    net_device="${net_device},mac=52:54:00:12:34:56"
    if ! "${QEMU_HEADLESS_ENV[@]}" "${QEMU:-qemu-system-riscv64}" \
            -machine virt,graphics=off,iommu-sys=on,dumpdtb="$dtb" \
            -m 256M \
            -netdev user,id=rtmuxnet \
            -device "$net_device" \
            -nographic -serial none -monitor none -S \
            >/dev/null 2>"$dts.err"; then
        keep_system_iommu_dtb_artifacts "$dtb" "$dts" "$dts.err"
        rm -f "$dtb" "$dts"
        echo "  UNSUPPORTED ${MODE}: cannot dump QEMU system-IOMMU DTB"
        if [ "$REQUIRE_SUPPORTED" -eq 1 ]; then
            exit 2
        fi
        exit 0
    fi
    if ! dtc -I dtb -O dts "$dtb" >"$dts" 2>>"$dts.err" ||
       ! patch_system_iommu_metadata_dts "$dts" "$patched_dts" 42 ||
       ! dtc -I dts -O dtb "$patched_dts" -o "$patched_dtb" 2>>"$dts.err"; then
        keep_system_iommu_dtb_artifacts "$dtb" "$patched_dts" "$dts.err"
        rm -f "$dtb" "$dts"
        echo "  UNSUPPORTED ${MODE}: cannot build IOMMU metadata DTB fixture"
        if [ "$REQUIRE_SUPPORTED" -eq 1 ]; then
            exit 2
        fi
        exit 0
    fi
    keep_system_iommu_dtb_artifacts "$patched_dtb" "$patched_dts" "$dts.err"
    rm -f "$dtb" "$dts"
    export EMU_QEMU_OPTS="${EMU_QEMU_OPTS:+$EMU_QEMU_OPTS }-dtb $patched_dtb"
}

# patch_fdt_cpu_status_dts IN OUT HART PLACEMENT: set cpu@HART status =
# "disabled" in a decoded QEMU DTS. PLACEMENT is "first" (status ahead of
# mmu-type, QEMU's own order) or "last" (after mmu-type, ahead of the cpu's
# child nodes). dtc needs a node's properties before its subnodes, so the status
# line is dropped from where QEMU put it and re-emitted at the requested spot.
patch_fdt_cpu_status_dts()
{
    local in_dts="$1" out_dts="$2" hart="$3" where="$4"

    awk -v hart="$hart" -v where="$where" '
        $0 ~ "^[[:space:]]*cpu@" hart "[[:space:]]*{" {
            in_cpu = 1
            in_child = 0
            emitted = 0
            found++
            print
            if (where == "first") {
                print "\t\t\tstatus = \"disabled\";"
                emitted = 1
            }
            next
        }
        in_cpu && !in_child && /^[[:space:]]*status[[:space:]]*=/ { next }
        in_cpu && !emitted && /\{[[:space:]]*$/ {
            print "\t\t\tstatus = \"disabled\";"
            emitted = 1
        }
        in_cpu && /\{[[:space:]]*$/ { in_child = 1 }
        in_cpu && /^\t\t};/ { in_cpu = 0 }
        { print }
        END { exit(found == 1 && emitted ? 0 : 1) }
    ' "$in_dts" >"$out_dts"
}

# patch_fdt_sparse_harts_dts IN OUT: mark cpu@1..cpu@8 disabled, leaving harts 0
# and 9 of a 10-hart virt machine: a hart ID past PROCESSORS_MAX (8) that must
# still get a logical CPU.
patch_fdt_sparse_harts_dts()
{
    awk '
        /^\t\tcpu@[1-8] \{$/ { print; print "\t\t\tstatus = \"disabled\";"; n++; skip = 1; next }
        skip && /^\t\t\tstatus = / { skip = 0; next }
        /^\t\t};/ { skip = 0 }
        { print }
        END { exit(n == 8 ? 0 : 1) }
    ' "$1" >"$2"
}

# setup_fdt_sparse_harts_or_skip: boot 10 harts on the patched DTB above.
setup_fdt_sparse_harts_or_skip()
{
    FDT_CPU_DTB="$(mktemp /tmp/rtmux-fdt-cpu-dtb.XXXXXX)"
    FDT_CPU_DTS="$(mktemp /tmp/rtmux-fdt-cpu-dts.XXXXXX)"
    build_patched_dtb "$FDT_CPU_DTB" "$FDT_CPU_DTS" patch_fdt_sparse_harts_dts ||
        fixture_unsupported "cannot build sparse-hart DTB fixture"
    export EMU_QEMU_OPTS="${EMU_QEMU_OPTS:+$EMU_QEMU_OPTS }-dtb $FDT_CPU_DTB"
}

# check_rt_heap LOG GUEST: the guest (rt-check around its probes, rt-abuse
# around its abuse load) samples kheap.rt_allocs (docs/kstats.md) before and
# after; a kernel heap allocation from a trap, IPC, scheduler or timer path in
# between moves it. A missing or empty sample (a kernel built without
# CONFIG_RT_HEAP_PROFILE) fails too.
check_rt_heap()
{
    local log="$1" guest="$2" line before after

    line="$(grep -a "RTMux ${guest}: kheap.rt_allocs before=" "$log" | tail -n 1)"
    before="$(printf '%s\n' "$line" | sed -n 's/.*before=\([0-9][0-9]*\) after=.*/\1/p')"
    after="$(printf '%s\n' "$line" | sed -n 's/.*after=\([0-9][0-9]*\).*/\1/p')"
    if [ -z "$before" ] || [ -z "$after" ]; then
        echo "  FAIL     ${MODE}: no kheap.rt_allocs samples (CONFIG_RT_HEAP_PROFILE off?)"
        return 1
    fi
    if [ "$before" != "$after" ]; then
        echo "  FAIL     ${MODE}: $((after - before)) kernel heap allocation(s) on a realtime path"
        grep -a 'rt-heap: realtime-path allocation' "$log"
        return 1
    fi
    echo "  PASS     ${MODE}: kheap.rt_allocs delta 0 (at ${after})"
}

# check_smp_bringup LOG: the bring-up verdicts for the smp-* modes. OpenSBI
# picks the boot hart by lottery, so the checks name logical CPUs (the boot hart
# is always CPU 0; the injected fault hits the last, CPU 3 of 4) rather than
# hart IDs.
check_smp_bringup()
{
    local log="$1"

    # Nothing may send an IPI to a CPU that was dropped at bring-up: send_ipi
    # refuses one and reports it, so the line must not appear.
    if grep -aq 'send_ipi: cpu [0-9]* was dropped at bring-up' "$log"; then
        echo "  FAIL     ${MODE}: an IPI was sent to a dropped CPU"
        grep -a 'send_ipi: cpu' "$log"
        return 1
    fi

    case "$MODE" in
    smp-hart-start-fail)
        require_log_patterns "$log" "injected start failure" \
            'cpu_start_others: hart [0-9]+ \(cpu 3\) failed' \
            'smp: hart [0-9]+ \(cpu 3\) did not start, dropped' \
            'smp: 3 harts online[[:space:]]*$' || return 1
        ;;
    smp-ap-crash-early)
        require_log_patterns "$log" "crash before online" \
            'cpu_start_others: hart [0-9]+ \(cpu 5\) failed' \
            'injected crash on cpu 3 before online' \
            'injected crash on cpu 4 before online' \
            'crash rendezvous: 4 arrived, 4 expected' || return 1
        ;;
    smp-hart-start-late)
        require_log_patterns "$log" "late hart" \
            'smp: hart [0-9]+ \(cpu 3\) did not start, dropped' \
            'smp: hart [0-9]+ \(cpu 3\) arrived late, parked' \
            'smp: 3 harts online[[:space:]]*$' || return 1
        ;;
    smp-sparse-harts)
        # The boot hart is never withheld, so a disabled hart that wins the
        # lottery comes up too: 2 or 3 harts, hart 9 always among them.
        if ! grep -aEq 'Boot HART ID[[:space:]]*: 9[[:space:]]*$' "$log" &&
           ! grep -aEq 'cpu_start_others: hart 9 \(cpu [12]\) started' "$log"; then
            echo "  FAIL     ${MODE}: hart 9 neither booted nor started"
            grep -a 'Boot HART ID\|cpu_start_others' "$log"
            return 1
        fi
        if ! grep -aEq 'smp: [23] harts online[[:space:]]*$' "$log"; then
            echo "  FAIL     ${MODE}: expected 2 or 3 harts online"
            grep -a 'smp: ' "$log"
            return 1
        fi
        ;;
    smp-too-many-harts)
        require_log_patterns "$log" "harts past PROCESSORS_MAX" \
            'smp: 8 harts online[[:space:]]*$' || return 1
        if [ "$(grep -ac 'fdt: hart [0-9]* parked: no logical CPU slot' "$log")" -ne 2 ]; then
            echo "  FAIL     ${MODE}: expected two harts parked for want of a slot"
            grep -a 'parked' "$log"
            return 1
        fi
        ;;
    esac
}

# fixture_unsupported WHAT: report that the WHAT DTB fixture cannot be built and
# leave, failing only under --require-supported.
fixture_unsupported()
{
    echo "  UNSUPPORTED ${MODE}: $1"
    [ "$REQUIRE_SUPPORTED" -eq 1 ] && exit 2
    exit 0
}

# build_patched_dtb DTB DTS PATCH_FN [ARGS...]: dump QEMU's DTB for CPUS harts
# and FDT_DUMP_MEM_MB (default 256) MiB of RAM, decompile it, run PATCH_FN
# IN_DTS OUT_DTS ARGS..., and compile OUT_DTS into DTB. Leaves the mode as
# unsupported without dtc; fails if any step does.
build_patched_dtb()
{
    local dtb="$1" dts="$2" patch="$3" rc=0
    shift 3

    command -v dtc >/dev/null 2>&1 ||
        fixture_unsupported "dtc is required to build the DTB fixture"

    "${QEMU_HEADLESS_ENV[@]}" "${QEMU:-qemu-system-riscv64}" \
        -machine "virt,graphics=off,dumpdtb=$dtb.raw" \
        -m "${FDT_DUMP_MEM_MB:-256}M" -smp "${CPUS:-1}" \
        ${FDT_DUMP_CPU:+-cpu "$FDT_DUMP_CPU"} \
        -nographic -serial none -monitor none -S >/dev/null 2>&1 &&
        dtc -I dtb -O dts "$dtb.raw" >"$dts.raw" 2>/dev/null &&
        "$patch" "$dts.raw" "$dts" "$@" &&
        dtc -I dts -O dtb "$dts" -o "$dtb" 2>/dev/null || rc=1
    rm -f "$dtb.raw" "$dts.raw"
    return "$rc"
}

# setup_fdt_cpu_status_or_skip PLACEMENT BASE_OPTS: dump QEMU's DTB for CPUS
# harts, patch cpu@1 to disabled, and point the guest at it.
setup_fdt_cpu_status_or_skip()
{
    local where="$1" base="$2"

    rm -f "$FDT_CPU_DTB" "$FDT_CPU_DTS"
    FDT_CPU_DTB="$(mktemp /tmp/rtmux-fdt-cpu-dtb.XXXXXX)"
    FDT_CPU_DTS="$(mktemp /tmp/rtmux-fdt-cpu-dts.XXXXXX)"
    build_patched_dtb "$FDT_CPU_DTB" "$FDT_CPU_DTS" patch_fdt_cpu_status_dts \
        1 "$where" || fixture_unsupported "cannot build cpu status DTB fixture"
    export EMU_QEMU_OPTS="${base:+$base }-dtb $FDT_CPU_DTB"
}

# patch_fdt_timebase_dts IN OUT HZ: set timebase-frequency to HZ. QEMU's counter
# still runs at 10 MHz, so the kernel's clock runs slow by the ratio; the check
# is that the conversion and the timers work at a rate that does not divide 10^9.
patch_fdt_timebase_dts()
{
    local hz
    hz="$(printf '0x%x' "$3")"
    sed -E "s/^([[:space:]]*timebase-frequency = <)0x[0-9a-f]+(>;)/\1${hz}\2/" \
        "$1" >"$2" && grep -q "timebase-frequency = <${hz}>" "$2"
}

# setup_fdt_timebase_or_skip HZ: point the guest at a DTB with that timebase.
setup_fdt_timebase_or_skip()
{
    FDT_TB_DTB="$(mktemp /tmp/rtmux-fdt-tb-dtb.XXXXXX)"
    FDT_TB_DTS="$(mktemp /tmp/rtmux-fdt-tb-dts.XXXXXX)"
    build_patched_dtb "$FDT_TB_DTB" "$FDT_TB_DTS" patch_fdt_timebase_dts "$1" ||
        fixture_unsupported "cannot build timebase DTB fixture"
    export EMU_QEMU_OPTS="${EMU_QEMU_OPTS:+$EMU_QEMU_OPTS }-dtb $FDT_TB_DTB"
}

# setup_sstc_absent_or_skip: a CPU without Sstc (-cpu rv64,sstc=off) and the DTB
# QEMU generates for that CPU, which does not list sstc, as firmware that did
# not enable it would leave the device tree. The kernel must choose the SBI
# timer. The kernel does not probe for a stimecmp write the firmware did not
# enable: the illegal instruction is not delegated to S-mode on every firmware.
setup_sstc_absent_or_skip()
{
    FDT_TB_DTB="$(mktemp /tmp/rtmux-fdt-sstc-dtb.XXXXXX)"
    FDT_TB_DTS="$(mktemp /tmp/rtmux-fdt-sstc-dts.XXXXXX)"
    FDT_DUMP_CPU=rv64,sstc=off build_patched_dtb "$FDT_TB_DTB" "$FDT_TB_DTS" cp ||
        fixture_unsupported "cannot build sstc DTB fixture"
    grep -q 'sstc' "$FDT_TB_DTS" &&
        fixture_unsupported "sstc is still listed in the sstc=off DTB"
    export EMU_QEMU_OPTS="${EMU_QEMU_OPTS:+$EMU_QEMU_OPTS }-cpu rv64,sstc=off -dtb $FDT_TB_DTB"
}

# patch_fdt_sstc_partial_dts IN OUT: drop "sstc" from the extension list and the
# riscv,isa string of cpu@1 only, as firmware that enabled Sstc on hart 0 but
# not on hart 1 would.
patch_fdt_sstc_partial_dts()
{
    awk '
        /^[[:space:]]*cpu@1[[:space:]]*{/ { in_cpu = 1; found++ }
        in_cpu && /riscv,isa-extensions/ {
            dropped += gsub(/\\0sstc\\0/, "\\0")
        }
        in_cpu && /riscv,isa =/ {
            dropped += gsub(/_sstc_/, "_")
            dropped += gsub(/_sstc"/, "\"")
        }
        in_cpu && /^\t\t};/ { in_cpu = 0 }
        { print }
        END { exit(found == 1 && dropped >= 1 ? 0 : 1) }
    ' "$1" >"$2"
}

# setup_sstc_partial_or_skip: Sstc on hart 0 and not on hart 1 in the device
# tree. Not every cpu node lists it, so the kernel must choose the SBI timer
# for all harts, and both harts must keep taking timer interrupts.
setup_sstc_partial_or_skip()
{
    FDT_TB_DTB="$(mktemp /tmp/rtmux-fdt-sstcp-dtb.XXXXXX)"
    FDT_TB_DTS="$(mktemp /tmp/rtmux-fdt-sstcp-dts.XXXXXX)"
    build_patched_dtb "$FDT_TB_DTB" "$FDT_TB_DTS" patch_fdt_sstc_partial_dts ||
        fixture_unsupported "cannot build partial sstc DTB fixture"
    export EMU_QEMU_OPTS="${EMU_QEMU_OPTS:+$EMU_QEMU_OPTS }-dtb $FDT_TB_DTB"
}

# check_timer_path LOG PATH [HZ]: the boot log names the timer path (and the
# timebase) the kernel chose.
check_timer_path()
{
    local log="$1" path="$2" hz="${3:-}"

    require_log_patterns "$log" "timer path" \
        "init_qtime: timer=${path} timebase=${hz:-[0-9]+}[[:space:]]*\$"
}

# patch_fdt_resv_dts IN OUT: add a /memreserve/ entry and a /reserved-memory
# node holding a no-map child with two reg pairs, a plain child, a reusable
# child, 32 more plain children and 24 more no-map children, and pad the root
# with 64 KiB of cells. With OpenSBI's two mmode_resv nodes that is 28 no-map
# ranges, more than the 16 FDT_NOMAP_MAX used to allow, as on the SpacemiT K3.
# Properties must precede subnodes, so the node goes in before the root's
# first child.
patch_fdt_resv_dts()
{
    awk '
        /^\/dts-v1\/;/ && !hdr {
            print; print "/memreserve/ 0x8c400000 0x10000;"; hdr = 1; next
        }
        /^\t[^\t].*\{$/ && !root {
            # A large property on the root: the FDT grows by 64 KiB, so the
            # startup path parses a bigger tree and the printed stack
            # watermark covers it.
            printf "\trtmux-fdt-pad = <"
            for (i = 0; i < 16384; i++)
                printf "0x0%s", (i < 16383 ? " " : "")
            print ">;"
            print "\treserved-memory {"
            print "\t\t#address-cells = <0x02>;"
            print "\t\t#size-cells = <0x02>;"
            print "\t\tranges;"
            print "\t\tmmode_resv0@8c000000 {"
            print "\t\t\treg = <0x00 0x8c000000 0x00 0x10000>, <0x00 0x8c100000 0x00 0x10000>;"
            print "\t\t\tno-map;"
            print "\t\t};"
            print "\t\trtmux-resv-test@8c200000 {"
            print "\t\t\treg = <0x00 0x8c200000 0x00 0x20000>;"
            print "\t\t};"
            print "\t\trtmux-resv-reusable@8c300000 {"
            print "\t\t\treg = <0x00 0x8c300000 0x00 0x10000>;"
            print "\t\t\treusable;"
            print "\t\t};"
            for (i = 0; i < 32; i++) {
                a = 2354053120 + i * 131072
                printf "\t\trtmux-resv-extra%d@%x {\n", i, a
                printf "\t\t\treg = <0x00 0x%x 0x00 0x10000>;\n", a
                print "\t\t};"
            }
            for (i = 0; i < 24; i++) {
                a = 2358247424 + i * 131072
                printf "\t\trtmux-resv-nomap%d@%x {\n", i, a
                printf "\t\t\treg = <0x00 0x%x 0x00 0x10000>;\n", a
                print "\t\t\tno-map;"
                print "\t\t};"
            }
            print "\t};"
            print; root = 1; next
        }
        { print }
        END { exit(hdr && root ? 0 : 1) }
    ' "$1" >"$2"
}

# setup_fdt_resv_or_skip: boot the guest on QEMU's DTB patched by
# patch_fdt_resv_dts. The ranges sit in the middle of the 256 MiB of RAM, clear
# of the kernel, the initramfs and the FDT, and must match resv_fixture[] in
# tests/userland/main.c. OpenSBI adds its own mmode_resv nodes beside these.
setup_fdt_resv_or_skip()
{
    FDT_RESV_DTB="$(mktemp /tmp/rtmux-fdt-resv-dtb.XXXXXX)"
    FDT_RESV_DTS="$(mktemp /tmp/rtmux-fdt-resv-dts.XXXXXX)"
    build_patched_dtb "$FDT_RESV_DTB" "$FDT_RESV_DTS" patch_fdt_resv_dts ||
        fixture_unsupported "cannot build reserved-memory DTB fixture"
    export EMU_QEMU_OPTS="${EMU_QEMU_OPTS:+$EMU_QEMU_OPTS }-dtb $FDT_RESV_DTB"
}

# patch_fdt_initrd_dts IN OUT START END: add linux,initrd-start and
# linux,initrd-end to /chosen, each as two cells (START and END are
# "<hi> <lo>").
patch_fdt_initrd_dts()
{
    awk -v s="$3" -v e="$4" '
        { print }
        /^\tchosen \{$/ && !done {
            printf "\t\tlinux,initrd-start = <%s>;\n", s
            printf "\t\tlinux,initrd-end = <%s>;\n", e
            done = 1
        }
        END { exit !done }
    ' "$1" >"$2"
}

# fdt_cells64 PA: PA as the two cells of a 64-bit FDT value.
fdt_cells64()
{
    printf '0x%x 0x%08x' $(($1 >> 32)) $(($1 & 0xffffffff))
}

# setup_fdt_initrd_high: load the initramfs at FDT_INITRD_PA, above
# 4 GiB, and boot a DTB whose /chosen names it with 64-bit cells (see
# EMU_INITRD_ADDR in scripts/emu.sh). Runs after the build, which sets the size.
# The mode boots with 8 GiB because 4 GiB overflows the 1536-byte startup
# syspage (INIT_SYSPAGE_SIZE in arch/riscv/startup/entry.c).
FDT_INITRD_PA=0x200000000
setup_fdt_initrd_high()
{
    local size

    size=$(wc -c <"$EMU_BUILD_DIR/initramfs.cpio") || {
        echo "qemu-regress: ${MODE}: no initramfs to place above 4 GiB" >&2
        exit 2
    }
    FDT_INITRD_DTB="$(mktemp /tmp/rtmux-fdt-initrd-dtb.XXXXXX)"
    FDT_INITRD_DTS="$(mktemp /tmp/rtmux-fdt-initrd-dts.XXXXXX)"
    FDT_DUMP_MEM_MB=$EMU_MEM_MB build_patched_dtb \
        "$FDT_INITRD_DTB" "$FDT_INITRD_DTS" patch_fdt_initrd_dts \
        "$(fdt_cells64 $FDT_INITRD_PA)" \
        "$(fdt_cells64 $((FDT_INITRD_PA + size)))" || {
        echo "qemu-regress: ${MODE}: cannot build the high initramfs DTB fixture" >&2
        exit 2
    }
    export EMU_INITRD_ADDR=$FDT_INITRD_PA
    export EMU_QEMU_OPTS="${EMU_QEMU_OPTS:+$EMU_QEMU_OPTS }-dtb $FDT_INITRD_DTB"
}

# check_fdt_resv LOG: both reg pairs of the no-map child, the plain and the
# reusable child, and the /memreserve/ entry are each reserved, and the no-map
# pairs are left out of the kernel's mappings (init_mmu checks the final PTEs
# before it prints "unmapped"). The last of the 24 extra no-map children must
# be reserved and unmapped too: that check fails when FDT_NOMAP_MAX is too
# small to record them all.
check_fdt_resv()
{
    local line top ws used size

    require_log_patterns "$1" "reserved-memory fixture" \
        'fdt: reserved mmode_resv0@8c000000 \[8c000000\.\.8c010000\) no-map' \
        'fdt: reserved mmode_resv0@8c000000 \[8c100000\.\.8c110000\) no-map' \
        'fdt: reserved rtmux-resv-test@8c200000 \[8c200000\.\.8c220000\)[[:space:]]*$' \
        'fdt: reserved rtmux-resv-reusable@8c300000 \[8c300000\.\.8c310000\) reusable' \
        'fdt: reserved /memreserve/ \[8c400000\.\.8c410000\)[[:space:]]*$' \
        'unmapped no-map \[8c000000\.\.8c010000\)' \
        'unmapped no-map \[8c100000\.\.8c110000\)' \
        'fdt: reserved rtmux-resv-extra31@8c8e0000 ' \
        'fdt: reserved rtmux-resv-nomap23@8cbe0000 \[8cbe0000\.\.8cbf0000\) no-map' \
        'unmapped no-map \[8cbe0000\.\.8cbf0000\)' \
        'boot: stack \[[0-9a-f]+\.\.[0-9a-f]+\) used [0-9]+ of [0-9]+ bytes, workspace \[[0-9a-f]+\.\.[0-9a-f]+\) disjoint' \
        '^  PASS  fdt-reserved-memory outside[[:space:]]*$' || return 1
    # The workspace must start at or above the stack top, and the stack must
    # not have used more than its size.
    line="$(grep -a 'boot: stack ' "$1" | head -n 1)"
    top="$(sed -E 's/.*stack \[[0-9a-f]+\.\.([0-9a-f]+)\).*/\1/' <<<"$line")"
    ws="$(sed -E 's/.*workspace \[([0-9a-f]+)\.\..*/\1/' <<<"$line")"
    used="$(sed -E 's/.*used ([0-9]+) of ([0-9]+) bytes.*/\1/' <<<"$line")"
    size="$(sed -E 's/.*used ([0-9]+) of ([0-9]+) bytes.*/\2/' <<<"$line")"
    if [ $((16#$ws)) -lt $((16#$top)) ] || [ "$used" -gt "$size" ]; then
        echo "  FAIL     ${MODE}: boot stack and workspace overlap: $line"
        return 1
    fi
}

# check_fdt_cpu_status LOG PLACEMENT: OpenSBI picks the boot hart by lottery, so
# the run lands in one of two cases. If cpu@1 is not the boot hart it must be
# reported withheld, never started, and the online count must drop by one. If it
# is the boot hart its status must be ignored (and said so) with every hart
# online. The first case is also compared across the two property orders.
check_fdt_cpu_status()
{
    local log="$1" where="$2" cpus="${CPUS:-1}" seen

    if grep -aq 'fdt: hart 1 is the boot hart, status=disabled ignored' "$log"; then
        echo "  INFO     ${MODE} (${where}) cpu@1 won the boot lottery; checking it stays online"
        require_log_patterns "$log" "cpu status (${where}, boot hart)" \
            "smp: ${cpus} harts online[[:space:]]*$" || return 1
        if grep -aq 'fdt: hart 1 withheld' "$log"; then
            echo "  FAIL     ${MODE} (${where}) withheld the boot hart"
            return 1
        fi
        return 0
    fi
    require_log_patterns "$log" "cpu status (${where})" \
        'fdt: hart 1 withheld \(status=disabled\)' \
        "smp: $((cpus - 1)) harts online[[:space:]]*$" || return 1
    if grep -aEq 'cpu_start_others: hart 1 (started|failed)' "$log"; then
        echo "  FAIL     ${MODE} (${where}) hart 1 was started despite status=disabled"
        grep -aEn 'cpu_start_others: hart 1' "$log"
        return 1
    fi
    seen="$(grep -aoE 'fdt: hart [0-9]+ withheld.*|smp: [0-9]+ harts online' "$log" |
            tr -d '\r' | sort)"
    if [ -n "$FDT_CPU_SEEN" ] && [ "$seen" != "$FDT_CPU_SEEN" ]; then
        echo "  FAIL     ${MODE} results differ between property orders"
        printf '%s\n--- vs ---\n%s\n' "$FDT_CPU_SEEN" "$seen"
        return 1
    fi
    FDT_CPU_SEEN="$seen"
}

# Keep early workspace below the initrd, then split the bank immediately
# before the only usable 128 MiB boundary. The aligned upper gap is smaller.
patch_boot_reserve_dts()
{
    sed '/^\/dts-v1\/;/a\
/memreserve/ 0x8a800000 0x1000;\
/memreserve/ 0x87fff000 0x1000;' "$1" >"$2"
}

# Split the bank so that the larger piece at each step is the one a later range
# covers. What is left above 0x84000000 is too small for the boot heap, which
# fits only below it. The last range also covers the ramdisk.
patch_boot_split_dts()
{
    sed '/^\/dts-v1\/;/a\
/memreserve/ 0x84000000 0x1000;\
/memreserve/ 0x84400000 0xba00000;' "$1" >"$2"
}

# check_boot_reserve LOG SIZE [START] matches a reserved asinfo entry.
# The entry names its string by offset, which -Sstrings prints as [off]'name'.
check_boot_reserve()
{
    local size="$2" start="${3:-}" off line s e

    if [ -n "$start" ]; then
        require_log_patterns "$1" "fragmented RAM fixture" \
            'fdt: reserved /memreserve/ \[8a800000\.\.8a801000\)' \
            'fdt: reserved /memreserve/ \[87fff000\.\.88000000\)' || return 1
    fi
    off="$(grep -aoE "\[[0-9]+\]'reserved'" "$1" | head -n 1 | tr -dc '0-9')"
    if [ -z "$off" ]; then
        echo "  FAIL     ${MODE} the strings section has no 'reserved'"
        return 1
    fi
    while read -r line; do
        [[ $line =~ \)\ ([0-9a-f]+)-([0-9a-f]+)\  ]] || continue
        s="${BASH_REMATCH[1]}" e="${BASH_REMATCH[2]}"
        (( 0x$e - 0x$s + 1 == size )) || continue
        [[ -z $start ]] || (( 0x$s == start )) || continue
        echo "  PASS     ${MODE} reserved [${s}..${e}]"
        return 0
    done < <(grep -aE "\) [0-9a-f]+-[0-9a-f]+ o:.* n:${off}[[:space:]]*\$" "$1" | tr -d '\r')
    echo "  FAIL     ${MODE} missing expected reserved asinfo entry (name offset ${off})"
    grep -aE '\) [0-9a-f]+-[0-9a-f]+ o:' "$1" | tail -n 40
    return 1
}

# check_limit_ram LOG START END matches a 'ram' asinfo entry [START..END]
# (hexadecimal, without 0x): the RAM a --limit-ram boot leaves out.
check_limit_ram()
{
    local off line

    off="$(grep -aoE "\[[0-9]+\]'ram'" "$1" | head -n 1 | tr -dc '0-9')"
    if [ -z "$off" ]; then
        echo "  FAIL     ${MODE} the strings section has no 'ram'"
        return 1
    fi
    while read -r line; do
        [[ $line =~ \)\ 0*([0-9a-f]+)-0*([0-9a-f]+)\  ]] || continue
        (( 0x${BASH_REMATCH[1]} == 0x$2 && 0x${BASH_REMATCH[2]} == 0x$3 )) || continue
        echo "  PASS     ${MODE} RAM left out by --limit-ram is ram [$2..$3]"
        return 0
    done < <(grep -aE "\) [0-9a-f]+-[0-9a-f]+ o:.* n:${off}[[:space:]]*\$" "$1" | tr -d '\r')
    echo "  FAIL     ${MODE} no ram asinfo entry [$2..$3] (name offset ${off})"
    grep -aE '\) [0-9a-f]+-[0-9a-f]+ o:' "$1" | tail -n 40
    return 1
}

validate_lkl_personality_archive()
{
    local name="$1"
    local want_source="$2"
    local dir="$TOP_DIR/prebuilt/lkl-rv64/out-$name"
    local info="$dir/BUILD_INFO"
    local lib="$dir/liblkl-rtmux.a"
    local personality source ar_tool members

    if [ ! -f "$info" ]; then
        echo "qemu-regress: missing $info" >&2
        echo "qemu-regress: rebuild LKL with LKL_PERSONALITY=$name" >&2
        return 1
    fi
    personality="$(awk -F= '$1 == "personality" { print $2 }' "$info")"
    source="$(awk -F= '$1 == "source" { print $2 }' "$info")"
    if [ "$personality" != "$name" ] || [ "$source" != "$want_source" ]; then
        echo "qemu-regress: $dir is not the $name personality archive" >&2
        echo "qemu-regress: got personality=${personality:-unknown} source=${source:-unknown}" >&2
        echo "qemu-regress: want personality=$name source=$want_source" >&2
        echo "qemu-regress: rebuild with LKL_SRC=<lkl-tree> LKL_PERSONALITY=$name LKL_RTMUX_OUT=prebuilt/lkl-rv64/out-$name scripts/build-lkl-rv64.sh --build-from-source" >&2
        return 1
    fi
    if [ ! -f "$lib" ]; then
        echo "qemu-regress: missing $lib" >&2
        return 1
    fi
    ar_tool="$(resolve_tool "${LKL_AR:-}" riscv64-unknown-linux-gnu-ar \
        riscv64-linux-gnu-ar "${CROSS_COMPILE:-riscv-none-elf-}ar" llvm-ar ar)" || {
        echo "qemu-regress: need ar to verify $lib" >&2
        return 1
    }
    members="$("$ar_tool" t "$lib" | paste -sd+ -)"
    if [ "$members" != "$want_source" ]; then
        echo "qemu-regress: $dir archive members do not match BUILD_INFO" >&2
        echo "qemu-regress: got members=${members:-unknown}" >&2
        echo "qemu-regress: want members=$want_source" >&2
        return 1
    fi
    return 0
}

while [ $# -gt 0 ]; do
    case "$1" in
        --mode)
            MODE="$2"
            shift 2
            ;;
        --timeout)
            TIMEOUT="$2"
            TIMEOUT_SET=1
            shift 2
            ;;
        --repeat)
            REPEAT="$2"
            shift 2
            ;;
        --laps)
            LAPS="$2"
            shift 2
            ;;
        --slow-reap)
            SLOW_REAP="$2"
            shift 2
            ;;
        --procs)
            PROCS="$2"
            shift 2
            ;;
        --crash-iterations)
            CRASH_ITERATIONS="$2"
            CRASH_ITERATIONS_SET=1
            shift 2
            ;;
        --hours)
            SOAK_HOURS="$2"
            shift 2
            ;;
        --minutes)
            SOAK_MINUTES="$2"
            shift 2
            ;;
        --soak-interval)
            SOAK_INTERVAL="$2"
            SOAK_INTERVAL_SET=1
            shift 2
            ;;
        --keep-logs)
            KEEP_LOGS=1
            shift
            ;;
        --gdb-on-timeout)

            # Keep QEMU alive past the timeout with a live gdb stub, dump every
            # hart, then kill it. The log is kept so the dump sits beside it.
            GDB_ON_TIMEOUT=1
            KEEP_LOGS=1
            shift
            ;;
        --require-supported)
            REQUIRE_SUPPORTED=1
            shift
            ;;
        --stress)
            STRESS=1
            shift
            ;;
        --differential)
            DIFFERENTIAL=1
            shift
            ;;
        --help|-h)
            usage
            exit 0
            ;;
        --)
            shift
            EXTRA_ARGS+=("$@")
            break
            ;;
        *)
            EXTRA_ARGS+=("$1")
            shift
            ;;
    esac
done

# RTMUX_TIMEOUT_SCALE stretches every wait for guest progress on a loaded host
# (a shared CI runner): the per-boot timeout however it was set, the grace after
# the pass marker, and the gdb dump's bound. Measured latencies and the guest's
# own bounds are not waits and keep their limits.
TIMEOUT_SCALE="${RTMUX_TIMEOUT_SCALE:-1}"
if ! [[ "$TIMEOUT_SCALE" =~ ^[0-9]+(\.[0-9]+)?$ ]] ||
   [ "$((10#${TIMEOUT_SCALE%%.*}))" -lt 1 ]; then
    echo "qemu-regress: RTMUX_TIMEOUT_SCALE='${TIMEOUT_SCALE}' is not an integer or decimal >= 1" >&2
    exit 2
fi

# scale_seconds N: N seconds times RTMUX_TIMEOUT_SCALE, rounded up to a second.
# The epsilon keeps a product such as 180 * 1.1 from rounding up past 198.
scale_seconds()
{
    awk -v n="$1" -v s="$TIMEOUT_SCALE" \
        'BEGIN { v = n * s; c = int(v); if (v - c > 1e-6) c++; print c }'
}

# apply_timeout_scale: resolve TIMEOUT, PASS_GRACE and HANG_DUMP_S once every
# default is in, and say what the per-boot timeout became.
apply_timeout_scale()
{
    TIMEOUT_BASE="$TIMEOUT"
    [[ "$TIMEOUT_SCALE" =~ ^0*1(\.0*)?$ ]] && return 0
    local v
    for v in "$TIMEOUT" "$HANG_DUMP_S"; do
        if ! [[ "$v" =~ ^[0-9]+$ ]]; then
            echo "qemu-regress: cannot scale '${v}': not a whole number of seconds" >&2
            exit 2
        fi
    done
    TIMEOUT=$(scale_seconds "$TIMEOUT")
    PASS_GRACE=$(scale_seconds "$PASS_GRACE")
    HANG_DUMP_S=$(scale_seconds "$HANG_DUMP_S")
    echo "  NOTE     RTMUX_TIMEOUT_SCALE=${TIMEOUT_SCALE}: timeout ${TIMEOUT_BASE}s -> ${TIMEOUT}s"
}

case "$LAPS" in
    "") ;;
    *[!0-9]* | 0)
        echo "qemu-regress: --laps needs a positive integer" >&2
        exit 2
        ;;
    *)
        # The host feeds serial-unblock its input once, by sequence number from
        # boot; a second lap would wait for bytes that never come.
        if [ "$MODE" = "serial-unblock" ]; then
            echo "qemu-regress: --laps is not valid with serial-unblock (host-driven input)" >&2
            exit 2
        fi
        # rt-abuse-check.py judges one run: one policy line and one event
        # story, which a second lap would repeat.
        if mode_has rt-abuse; then
            echo "qemu-regress: --laps is not valid with $MODE (its checker judges one run)" >&2
            exit 2
        fi
        # userland/init runs these once and powers off, with no lap markers.
        case "$MODE" in
            loader-fd-baseline | timer-overdue | fdmem-scan | fdmem-scan-max | wait-many)
                echo "qemu-regress: --laps is not valid with $MODE (one probe per boot)" >&2
                exit 2
                ;;
        esac
        ;;
esac

case "$CRASH_ITERATIONS" in
    *[!0-9]* | "")
        echo "qemu-regress: --crash-iterations needs a positive integer" >&2
        exit 2
        ;;
esac
if [ "$CRASH_ITERATIONS_SET" -eq 1 ] && [ "$MODE" != "crash-storm" ]; then
    echo "qemu-regress: --crash-iterations is only valid with --mode crash-storm" >&2
    exit 2
fi
# Normalize (the guest echoes the parsed count, which the verdict compares) and
# bound it by the guest's atoi() into an int.
CRASH_ITERATIONS=$(printf '%s' "$CRASH_ITERATIONS" | sed 's/^0*//')
if [ -z "$CRASH_ITERATIONS" ] || [ "${#CRASH_ITERATIONS}" -gt 10 ] ||
   [ "$CRASH_ITERATIONS" -gt 2147483647 ]; then
    echo "qemu-regress: --crash-iterations is 1 to 2147483647" >&2
    exit 2
fi

case "$PROCS" in
    "") ;;
    *[!0-9]*)
        echo "qemu-regress: --procs needs a non-negative integer" >&2
        exit 2
        ;;
    *)
        if [ "$MODE" != "spawn-storm" ]; then
            echo "qemu-regress: --procs is only valid with --mode spawn-storm" >&2
            exit 2
        fi
        # Normalize (the guest echoes the parsed count) and bound it by the
        # guest fixture's resident table.
        PROCS=$(printf '%s' "$PROCS" | sed 's/^0*//'); PROCS=${PROCS:-0}
        if [ "${#PROCS}" -gt 3 ] || [ "$PROCS" -gt 256 ]; then
            echo "qemu-regress: --procs is at most 256" >&2
            exit 2
        fi
        ;;
esac

# soak: one bound, hours or minutes (rtmux.soak_seconds) or laps (rtmux.laps).
SOAK_SECONDS=0
for v in "$SOAK_HOURS" "$SOAK_MINUTES" "$SOAK_INTERVAL"; do
    case "$v" in
        *[!0-9]*)
            echo "qemu-regress: --hours, --minutes and --soak-interval take a whole number" >&2
            exit 2
            ;;
    esac
done
if [ "$MODE" = "soak" ]; then
    if [ -n "$SOAK_HOURS" ] && [ -n "$SOAK_MINUTES" ]; then
        echo "qemu-regress: soak takes --hours or --minutes, not both" >&2
        exit 2
    fi
    [ -n "$SOAK_HOURS" ] && SOAK_SECONDS=$((10#$SOAK_HOURS * 3600))
    [ -n "$SOAK_MINUTES" ] && SOAK_SECONDS=$((10#$SOAK_MINUTES * 60))
    if [ "$SOAK_SECONDS" -eq 0 ] && [ -z "$LAPS" ]; then
        echo "qemu-regress: soak needs a positive --hours, --minutes or --laps" >&2
        exit 2
    fi
    if [ "$SOAK_SECONDS" -gt 0 ] && [ -n "$LAPS" ]; then
        echo "qemu-regress: soak takes a time or --laps, not both" >&2
        exit 2
    fi
    if [ -z "$SOAK_INTERVAL" ] || [ "$((10#$SOAK_INTERVAL))" -eq 0 ]; then
        echo "qemu-regress: --soak-interval needs a positive number of seconds" >&2
        exit 2
    fi
    SOAK_INTERVAL=$((10#$SOAK_INTERVAL))
    # A longer interval leaves soak-check.py's rolling windows (docs/kstats.md)
    # too few samples to fit, which it would only say at the end of the run.
    max_interval=$("$PYTHON" scripts/soak-check.py --max-interval) || exit 2
    if [ "$SOAK_INTERVAL" -gt "$max_interval" ]; then
        echo "qemu-regress: --soak-interval is at most $max_interval s (soak-check.py's rolling windows)" >&2
        exit 2
    fi
    # The lap in progress at the deadline still runs (about 230 s on one
    # hart), and a lap bound runs that long a lap; 300 s a lap leaves a margin.
    # The bound is guest time: on the instruction-count clock a guest second
    # took 0.85 host seconds on a hosted runner and 1.10 on the reference
    # host, so a time bound gets half as long again.
    if [ "$TIMEOUT_SET" -eq 0 ]; then
        if [ -n "$LAPS" ]; then
            TIMEOUT=$((10#$LAPS * 300 + 300))
        else
            TIMEOUT=$((SOAK_SECONDS * 3 / 2 + 900))
        fi
    fi
elif [ -n "$SOAK_HOURS$SOAK_MINUTES" ] || [ "$SOAK_INTERVAL_SET" -eq 1 ]; then
    echo "qemu-regress: --hours, --minutes and --soak-interval are only valid with --mode soak" >&2
    exit 2
fi

# CPUS is a hart count wherever it is read below, the arithmetic tests among
# them: one that is no number would make such a test an error, which reads as
# false (a min-cpus floor would let the mode run below it).
case "${CPUS:-}" in
    *[!0-9]*)
        echo "qemu-regress: CPUS must be a number of harts, got CPUS='${CPUS}'" >&2
        exit 2
        ;;
esac

# crash-storm spawns thousands of fresh images, so TCG's translation cache keeps
# filling; each whole-cache flush stops every hart for a time that grows with the
# cache, and at QEMU's default it outlasts the heartbeat bound (see EMU_TCG_TB_SIZE
# in scripts/emu.sh). A smaller cache flushes more often, each time briefly.
# rt-abuse runs the same storm under its critical task, on four harts unless
# CPUS says otherwise, and says which cache its timing figures were taken with.
case "$MODE" in
crash-storm)
    export EMU_TCG_TB_SIZE="${EMU_TCG_TB_SIZE:-256}"
    ;;
rt-abuse|rt-abuse-instr|rt-abuse-hog)
    export EMU_TCG_TB_SIZE="${EMU_TCG_TB_SIZE:-256}"
    export CPUS="${CPUS:-4}"
    echo "  NOTE     ${MODE}: spawn-heavy timing mode, CPUS=${CPUS}," \
        "TCG translation cache ${EMU_TCG_TB_SIZE} MiB (EMU_TCG_TB_SIZE)"
    ;;
icount-gate)
    # Instruction counts of named kernel paths: only one hart on the
    # instruction-count clock gives repeatable counts, so any other setting is
    # refused here, and the guest refuses it again from its own view.
    export EMU_ICOUNT="${EMU_ICOUNT-1}"
    export CPUS="${CPUS:-1}"
    if [ "$EMU_ICOUNT" != 1 ] || [ "$CPUS" != 1 ]; then
        echo "qemu-regress: icount-gate needs CPUS=1 and EMU_ICOUNT=1, the" \
            "instruction-count clock shift its baselines are keyed to, got" \
            "CPUS=${CPUS} EMU_ICOUNT=${EMU_ICOUNT:-off}" >&2
        exit 2
    fi
    ;;
timer-coupling)
    # Reported lateness figures: the guest's own work should set them, not the
    # host's scheduling, so the default is the instruction-count clock.
    export EMU_ICOUNT="${EMU_ICOUNT-1}"
    ;;
soak)
    # The suite's laps on the harts the nightly laps use (emu.sh's default),
    # under rt-abuse's critical task: a timing mode, as rt-abuse is. It runs on
    # QEMU's instruction-count clock, so a miss is the guest's own: on the
    # host's clock a translation-cache flush or a busy runner stops the guest
    # for up to 412 ms (docs/rt-budgets.md). EMU_ICOUNT= turns it off.
    export EMU_TCG_TB_SIZE="${EMU_TCG_TB_SIZE:-256}"
    export EMU_ICOUNT="${EMU_ICOUNT-1}"
    echo "  NOTE     soak: timing mode, CPUS=${CPUS:-1}," \
        "TCG translation cache ${EMU_TCG_TB_SIZE} MiB (EMU_TCG_TB_SIZE)," \
        "instruction-count clock ${EMU_ICOUNT:-off} (EMU_ICOUNT)"
    ;;
esac

# leak-gate (opt-in) runs killspawn and then LAPS suite laps; default 3 laps.
if [ "$MODE" = "leak-gate" ]; then
    [ -n "$LAPS" ] || LAPS=3
fi
case "$SLOW_REAP" in
    "") ;;
    *[!0-9]*)
        echo "qemu-regress: --slow-reap needs a number of ms" >&2
        exit 2
        ;;
    *)
        # Over the gate's 100 ms, and within the injection's 10 s.
        if [ "$((10#$SLOW_REAP))" -le 100 ] || [ "$((10#$SLOW_REAP))" -gt 10000 ]; then
            echo "qemu-regress: --slow-reap takes 101 to 10000 ms" >&2
            exit 2
        fi
        if [ "$MODE" != "leak-gate" ]; then
            echo "qemu-regress: --slow-reap is only valid with --mode leak-gate" >&2
            exit 2
        fi
        NEEDS_DEBUG_INJECT=1
        ;;
esac

# --stress is a sustained-load variant of lkl-multi: it runs the cross-subsystem
# net->fs loop many times to pound the shared timer path under dual-LKL load.
# Model it as its own guest mode so it slots into the existing mode plumbing.
if [ "$STRESS" -eq 1 ]; then
    if [ "$MODE" != "lkl-multi" ]; then
        echo "qemu-regress: --stress is only valid with --mode lkl-multi" >&2
        exit 2
    fi
    MODE=lkl-multi-stress
fi

# What a mode's fields in scripts/qemu-modes.txt give it: a timeout unless
# --timeout was given, a hart count unless CPUS was, a floor on that count, the
# Kconfig options its build forces, and, with run, the guest program init runs
# and the standard markers it prints.
v=$(mode_value timeout)
[ -z "$v" ] || [ "$TIMEOUT_SET" -eq 1 ] || TIMEOUT=$v
v=$(mode_value cpus)
if [ -n "$v" ] && [ -z "${CPUS:-}" ]; then
    CPUS=$v
    export CPUS
fi
v=$(mode_value min-cpus)
if [ -n "$v" ] && [ "$((10#${CPUS:-1}))" -lt "$v" ]; then
    echo "qemu-regress: $MODE needs CPUS >= $v, got CPUS='${CPUS:-}'" >&2
    exit 2
fi
! mode_has debug-inject || NEEDS_DEBUG_INJECT=1
! mode_has instrumentation || NEEDS_INSTRUMENTATION=1
! mode_has lkl-servers || NEEDS_LKL_SERVERS=1
! mode_has stall-detector || NEEDS_STALL_DETECTOR=1
! mode_has syslog-small || NEEDS_SYSLOG_SMALL=1

# PASS markers are fixed strings (grep -F) unless a mode sets PASS_GREP=-E for a
# regex (the '^login:' of boot, boot-guard-split and pci-nvme-smoke, sh-posix's
# anchored suite marker).
PASS_GREP=-F
if mode_has run; then
    v=$(mode_value run)
    v=${v:-$MODE}
    BEGIN_MARKER="RTMux ${v}: BEGIN"
    PASS_MARKER="RTMux ${v}: PASS"
    FAIL_MARKER="RTMux ${v}: FAIL"
    MODE_ARG="rtmux.run=${v}"
fi
case "$MODE" in
    lock-debug)
        CPUS=8
        export CPUS
        ;;
    reply-claim|long-send-destroy)
        while [ "${CPUS#0}" != "$CPUS" ]; do CPUS=${CPUS#0}; done
        [ -n "$CPUS" ] || CPUS=0
        if [ "${#CPUS}" -gt 3 ]; then
            echo "qemu-regress: ${MODE} CPUS value is too large" >&2
            exit 2
        fi
        if [ "$CPUS" -lt 4 ]; then
            echo "qemu-regress: ${MODE} requires CPUS>=4" >&2
            exit 2
        fi
        export CPUS
        ;;
    hang-inject)

        # Hangs every hart but one with interrupts off, so the run never
        # finishes. Only meaningful with --gdb-on-timeout: the pass condition is
        # a complete dump with a register and backtrace block for every hart.
        if [ "$GDB_ON_TIMEOUT" -ne 1 ]; then
            echo "qemu-regress: --mode hang-inject needs --gdb-on-timeout" >&2
            exit 2
        fi
        ;;
    crash-inject|crash-inject-shutdown)

        # Crashes the kernel: crash-inject through the crash path a kernel fault
        # takes, which reports and parks every hart; crash-inject-shutdown
        # reports and powers off through the SBI, as a roottask crash does. Only
        # meaningful with --gdb-on-timeout: the pass condition is a complete
        # dump, taken after the crash (of the guest -no-shutdown kept stopped,
        # for the second), with a block for every hart.
        if [ "$GDB_ON_TIMEOUT" -ne 1 ]; then
            echo "qemu-regress: --mode ${MODE} needs --gdb-on-timeout" >&2
            exit 2
        fi

        # The stopped guest is kept and found through QMP, which run_one
        # drives with python3; without it QEMU exits on the power-off and
        # takes the state to dump with it.
        if [ "$MODE" = "crash-inject-shutdown" ] &&
           ! command -v "$PYTHON" >/dev/null 2>&1; then
            echo "qemu-regress: --mode ${MODE} needs python3" >&2
            exit 2
        fi
        ;;
    wait-many)

        # 257 children spawned before any is reaped, about 2 MiB each while
        # alive, which the default 256 MiB guest cannot hold (the suite's copy
        # of the case skips there).
        if [ "${EMU_MEM_MB:-0}" -lt 1024 ]; then
            export EMU_MEM_MB=1024
        fi
        ;;
    rt-check-instr)

        # teardown-span fills the process table to 512 with idle residents of
        # about 2 MiB each, which the default 256 MiB guest cannot hold.
        if [ "${EMU_MEM_MB:-0}" -lt 1280 ]; then
            export EMU_MEM_MB=1280
        fi
        ;;
    sh-posix)

        # The init wrapper's "RTMux sh-posix: PASS" is derived from the suite's
        # exit status, which a bug that exits the script early can leave at 0 --
        # a silent false pass. Require the suite's OWN completion marker, which
        # test.sh prints (unprefixed, at line start) only after every check ran
        # with no failures; the wrapper line keeps its "RTMux " prefix, so the
        # anchored regex ignores it.
        PASS_MARKER='^sh-posix: PASS[[:space:]]*$'
        PASS_GREP=-E
        ;;
    toolbox)

        # Same false-pass guard as sh-posix: require the suite's own unprefixed
        # completion marker, printed only after every applet check passed.
        PASS_MARKER='^toolbox: PASS[[:space:]]*$'
        PASS_GREP=-E
        ;;
    syscall-testing-disk)
        DISK_SUITE=1
        # Built with the LKL servers, as the environment or else .config says,
        # the suite also gets an ext4 volume.
        if [ "${CONFIG_LKL_SERVERS:-}" = y ] ||
           { [ -z "${CONFIG_LKL_SERVERS:-}" ] &&
             grep -qs '^CONFIG_LKL_SERVERS=y$' "$TOP_DIR/.config"; }; then
            NEEDS_LKL_SERVERS=1
        fi
        ;;
    lkl-iommu-probe)
        setup_pci_iommu_or_skip
        ;;
    smp-hart-start-fail|smp-hart-start-late)

        # K3: a debug-inject kernel fails (or delays past its wait) the SBI start
        # of the last of 4 harts; the system must reach login on the other 3.
        BEGIN_MARKER='Mounting '
        PASS_MARKER='^login:'
        PASS_GREP=-E
        FAIL_MARKER='*** /usr unavailable'
        MODE_ARG="rtmux.inject=${MODE#smp-}"
        CPUS=4
        export CPUS
        ;;
    smp-ap-crash-early)

        # CPU 5 fails to start, CPU 2 parks, and CPUs 3 and 4 crash before
        # going online. The two crashers and online CPUs 0 and 1 must arrive.
        BEGIN_MARKER='Boot command line:'
        PASS_MARKER='=== END CRASH DUMP ==='
        FAIL_MARKER='*** /usr unavailable'
        MODE_ARG="rtmux.inject=hart-start-fail rtmux.inject=ap-crash-early"
        CPUS=6
        export CPUS
        ;;
    startup-crash)

        # A debug-inject kernel crashes in startup, before num_processors is
        # set. The dump must keep the message and count the crashing CPU.
        BEGIN_MARKER='Boot command line:'
        PASS_MARKER='=== END CRASH DUMP ==='
        FAIL_MARKER='Startup complete, entering kernel'
        MODE_ARG="rtmux.inject=startup-crash"
        ;;
    ram-pa-end-low)

        # A kernel built for RAM up to 0x88000000 on the default 256 MiB from
        # 0x80000000: startup must crash before RAM past the bound is used. The
        # RAM it names starts at the image; the firmware has the RAM below.
        BEGIN_MARKER='Boot command line:'
        PASS_MARKER='=== END CRASH DUMP ==='
        FAIL_MARKER='Startup complete, entering kernel'
        MODE_ARG=''
        export EMU_MEM_MB=256
        NEEDS_RAM_PA_END=0x88000000
        ;;
    load-pa-mismatch)

        # The flat image of a K3 kernel (linked at 0x102200000) loaded by
        # QEMU, like U-Boot booti, at RAM base plus 0x200000. Startup must
        # crash naming both addresses before it parses the device tree, so
        # the run begins at OpenSBI's report of where it jumps.
        BEGIN_MARKER='Domain0 Next Address'
        PASS_MARKER='=== END CRASH DUMP ==='
        FAIL_MARKER='Startup complete, entering kernel'
        MODE_ARG=''
        NEEDS_MACHINE_K3=1
        ;;
    smp-sparse-harts|smp-too-many-harts)

        # K3: 10 harts against PROCESSORS_MAX=8. sparse-harts disables cpu@1..8
        # in the DTB so hart 9 must get a logical CPU; too-many-harts boots all
        # 10 so two must be parked.
        BEGIN_MARKER='Mounting '
        PASS_MARKER='^login:'
        PASS_GREP=-E
        FAIL_MARKER='*** /usr unavailable'
        MODE_ARG=''
        CPUS=10
        export CPUS
        [ "$MODE" = "smp-sparse-harts" ] && setup_fdt_sparse_harts_or_skip
        ;;
    timebase-24mhz)

        # A timebase of 24 MHz, which does not divide 10^9. The tick to
        # nanosecond conversion and the timer deadlines must still boot.
        BEGIN_MARKER='Boot command line:'
        PASS_MARKER='^login:'
        PASS_GREP=-E
        FAIL_MARKER='=== END CRASH DUMP ==='
        MODE_ARG=''
        setup_fdt_timebase_or_skip 24000000
        ;;
    sstc-absent)

        # No Sstc and no sstc in the device tree: the kernel must use the SBI
        # timer and boot to login.
        BEGIN_MARKER='Boot command line:'
        PASS_MARKER='^login:'
        PASS_GREP=-E
        FAIL_MARKER='=== END CRASH DUMP ==='
        MODE_ARG=''
        setup_sstc_absent_or_skip
        ;;
    sstc-partial)

        # Sstc listed on hart 0 only: the kernel must use the SBI timer.
        BEGIN_MARKER='Boot command line:'
        PASS_MARKER='^login:'
        PASS_GREP=-E
        FAIL_MARKER='=== END CRASH DUMP ==='
        MODE_ARG=''
        CPUS=2
        export CPUS
        setup_sstc_partial_or_skip
        ;;
    devmem-high)
        # RAM above 4 GiB, where /dev/mem once ended, and a RAM bound above it.
        export EMU_MEM_MB=8192
        NEEDS_RAM_PA_END=0x280000000
        ;;
    fdt-reserved-memory)

        # K8: boots a DTB with extra /reserved-memory children and a
        # /memreserve/ entry; the guest fills RAM and checks that no frame comes
        # from those ranges, and check_fdt_resv() checks the boot log.
        setup_fdt_resv_or_skip
        ;;
    no-plic)

        # AIA (APLIC + IMSIC) instead of a PLIC, as on the SpacemiT K3. The
        # kernel must run without external interrupts and start init. With no
        # interrupt vectors dev-nvme cannot attach its IRQ, so /usr is
        # unavailable; an attach that succeeds would wait forever instead.
        BEGIN_MARKER='Boot command line:'
        PASS_MARKER='*** /usr unavailable'
        FAIL_MARKER='dev-nvme: using interrupt mode'
        MODE_ARG=''
        append_qemu_machine_opt aia=aplic-imsic
        ;;
    no-plic-seip)

        # As no-plic, but a debug-inject kernel sets SIE.SEIE on the last CPU
        # and makes an interrupt pending on its hart's S-level IMSIC interrupt
        # file, so the hart takes an external interrupt with no PLIC to claim
        # it from. plic_claim() must crash with its own message rather than
        # return 0, which would take the trap again for ever, or fault on the
        # PLIC registers it does not have.
        BEGIN_MARKER='Boot command line:'
        PASS_MARKER='=== END CRASH DUMP ==='
        FAIL_MARKER='[ Welcome to RTMux ]'
        MODE_ARG="rtmux.inject=seip-no-plic"
        append_qemu_machine_opt aia=aplic-imsic
        ;;
    no-plic-k3)

        # The K3 machine on plain virt: a MACHINE_SPACEMIT_K3 kernel with the
        # K3 defaults (linked at 0x102200000) must ignore virt's PLIC and boot
        # as in no-plic. 8 GiB of RAM covers the load address, and the
        # initramfs goes above 4 GiB, as U-Boot puts it on the board.
        BEGIN_MARKER='Boot command line:'
        PASS_MARKER='*** /usr unavailable'
        FAIL_MARKER='dev-nvme: using interrupt mode'
        MODE_ARG=''
        # Without dtc the DTB fixture cannot be built; say so before the K3
        # rebuild of the shared build directory.
        command -v dtc >/dev/null 2>&1 ||
            fixture_unsupported "dtc is required to build the DTB fixture"
        NEEDS_MACHINE_K3=1
        export EMU_MEM_MB=8192
        ;;
    lkl-iommu-sys-probe)
        setup_system_iommu_or_skip
        ;;
    lkl-iommu-metadata|lkl-iommu-domain-preflight|lkl-netd-iommu-fail-closed)
        setup_system_iommu_metadata_or_skip
        ;;
    lkl-iommu-domain|lkl-iommu-dma-deny|lkl-iommu-revoke)
        setup_system_iommu_or_skip
        setup_system_iommu_mmio_binding_or_skip
        echo "  UNSUPPORTED ${MODE}: RTMux system-IOMMU domain programming is not implemented"
        if [ "$REQUIRE_SUPPORTED" -eq 1 ]; then
            exit 2
        fi
        exit 0
        ;;
    trace-switch|tracelogger|tracelogger-kcall|tracelogger-irq|tracelogger-pi|tracelogger-lkl-fsd|tracelogger-lkl-netd|tracelogger-lkl-netd-default)

        # Drains the kernel instrumentation ring to userland (CTF-exporter first
        # increment); requires a CONFIG_INSTRUMENTATION=y build. Drop the "-T"
        # auto-trace flag so the boot dumper does not pre-own the singleton ring
        # buffer — the userland tracelogger allocates and owns it instead.
        export EMU_EXTRA_CMDLINE=""
        ;;
    version-skew)

        # Builds two trees with distinct build ids, boots one's kernel with the
        # other's initramfs, and requires exactly one "version skew:" line (and
        # none for a matching pair). Self-contained: see check-version-skew.sh.
        # Its timeout field scales check-version-skew.sh's own default.
        apply_timeout_scale
        exec "$SCRIPT_DIR/check-version-skew.sh" --timeout "$TIMEOUT"
        ;;
    boot|boot-reserve)
        BEGIN_MARKER='Mounting '
        PASS_MARKER='^login:'
        PASS_GREP=-E
        FAIL_MARKER='*** /usr unavailable'
        MODE_ARG=''
        IDLES_AT_LOGIN=1
        # boot-reserve: a reservation of 4 GiB or more must not be cut to 32
        # bits. Boot with 8 GiB of RAM and -R4G, have the kernel print its
        # asinfo and strings (-vvv -Sasinfo -Sstrings), and require a reserved
        # entry of exactly 4 GiB (check_boot_reserve).
        if [ "$MODE" = boot-reserve ]; then
            export EMU_QEMU_OPTS="${EMU_QEMU_OPTS:+$EMU_QEMU_OPTS }-snapshot"
            export EMU_MEM_MB=8192
            export EMU_EXTRA_CMDLINE="-T -vvv -Sasinfo -Sstrings -R4G"
            NEEDS_RAM_PA_END=0x280000000
        fi
        ;;
    boot-guard-split)

        # boot with 512 MiB: the boot heap (RAM/32) then reaches past the 4K
        # heap-tail mapping, so kernel_init's ksys stack guard page splits a
        # megapage after startup wrote out the syspage. The split table must
        # come from the kernel heap; alloc_ram there crashes (it would also be
        # handed out as sysram). kernel_guard_page's split line is required
        # too, so a layout change that ends the split fails the mode. run_one
        # gives it boot's timeout handling and /usr-before-login check.
        BEGIN_MARKER='Mounting '
        PASS_MARKER='^login:'
        PASS_GREP=-E
        FAIL_MARKER='*** /usr unavailable'
        MODE_ARG=''
        IDLES_AT_LOGIN=1
        export EMU_MEM_MB=512
        ;;
    pci-nvme-smoke)
        BEGIN_MARKER='Probing for NVMe'
        PASS_MARKER='^login:'
        PASS_GREP=-E
        FAIL_MARKER='*** /usr unavailable'
        MODE_ARG="rtmux.run=${MODE}"
        NVME_SMOKE=1
        ;;
    *)
        if ! mode_has run; then
            echo "qemu-regress: unknown mode '$MODE'" >&2
            usage >&2
            exit 2
        fi
        ;;
esac

# On one hart sporadic-budget requires a wakeup while a spent budget waits for
# kernel exit, which the kernel counts under fault injection.
if [ "$MODE" = "sporadic-budget" ] && [ "$CPUS" = 1 ]; then
    NEEDS_DEBUG_INJECT=1
fi

# Every mode default for TIMEOUT is set by now.
apply_timeout_scale

BAD_RE="$RTMUX_BAD_RE"

# smp-ap-crash-early, startup-crash, load-pa-mismatch, ram-pa-end-low and
# no-plic-seip crash on purpose and check the dump themselves.
if [ "$MODE" = "smp-ap-crash-early" ] || [ "$MODE" = "startup-crash" ] ||
   [ "$MODE" = "load-pa-mismatch" ] || [ "$MODE" = "ram-pa-end-low" ] ||
   [ "$MODE" = "no-plic-seip" ]; then
    BAD_RE="$RTMUX_FATAL_RE|$RTMUX_SETUP_RE"
fi

# no-plic and no-plic-k3 expect /usr to be unavailable; a crash or an
# unresolved symbol still fails them.
if [ "$MODE" = "no-plic" ] || [ "$MODE" = "no-plic-k3" ]; then
    BAD_RE="$RTMUX_CRASH_RE|$RTMUX_SYMBOL_RE"
fi

# spawn-storm --procs measures teardown cost, which only an instrumented kernel
# reports (pshut and irqoff lines from clock_handler).
[ -n "$PROCS" ] && NEEDS_INSTRUMENTATION=1

# Rewrite .config for the Kconfig choice MACHINE: drop the machine, the three
# addresses and THEAD_MAE (a Milk-V Duo option that faults on QEMU once paging is
# on), even from a .config that sets its own, add MACHINE and each CONFIG_ line
# given before an optional --, and have Kconfig fill in the rest. Every line
# given, before or after the --, must then be in the configuration.
# arch/riscv/Makefile links at the CONFIG_KERNEL_LOAD_PA of .config, not of
# autoconf.h. Kconfig rewrites a scratch copy, since olddefconfig.py saves the
# file it replaces as <file>.old and the developer's .config.old must stay.
force_machine_config()
{
    local machine="$1" line want
    local -a lines=() check=()

    shift
    while [ "$#" -gt 0 ] && [ "$1" != "--" ]; do
        lines+=("$1")
        shift
    done
    [ "$#" -eq 0 ] || shift
    check=(${lines[@]+"${lines[@]}"} "$@")

    if [ "$RESTORE_CONFIG" -eq 0 ]; then
        CONFIG_SAVE="$(mktemp /tmp/rtmux-config.XXXXXX)"
        cp .config "$CONFIG_SAVE"
        RESTORE_CONFIG=1
    fi
    MACHINE_CONFIG_TMP="$(mktemp /tmp/rtmux-machine-config.XXXXXX)"
    sed -e '/^CONFIG_MACHINE_/d' -e '/^# CONFIG_MACHINE_.* is not set$/d' \
        -e '/^CONFIG_KERNEL_LOAD_PA=/d' -e '/^CONFIG_RAM_PA_START=/d' \
        -e '/^CONFIG_RAM_PA_END=/d' -e '/^CONFIG_THEAD_MAE=/d' \
        .config >"$MACHINE_CONFIG_TMP"
    printf '\nCONFIG_%s=y\n' "$machine" >>"$MACHINE_CONFIG_TMP"
    for line in ${lines[@]+"${lines[@]}"}; do
        printf '%s\n' "$line" >>"$MACHINE_CONFIG_TMP"
    done
    # Kconfiglib is fetched on first use (mk/kconfig.mk).
    if ! "${MAKE:-make}" tools/kconfig/menuconfig.py >/dev/null ||
       ! KCONFIG_CONFIG="$MACHINE_CONFIG_TMP" srctree="$TOP_DIR" \
           "$PYTHON" tools/kconfig/olddefconfig.py Kconfig >/dev/null; then
        echo "qemu-regress: ${MODE}: cannot write the $machine configuration" >&2
        exit 2
    fi
    for want in ${check[@]+"${check[@]}"}; do
        grep -qxF -- "$want" "$MACHINE_CONFIG_TMP" || {
            echo "qemu-regress: ${MODE}: $want missing from the $machine configuration" >&2
            exit 2
        }
    done
    cat "$MACHINE_CONFIG_TMP" >.config
    rm -f "$MACHINE_CONFIG_TMP" "$MACHINE_CONFIG_TMP.old"
    MACHINE_CONFIG_TMP=
}

if [ "$NEEDS_LKL_SERVERS" -eq 1 ] || [ "$NEEDS_INSTRUMENTATION" -eq 1 ] ||
   [ "$NEEDS_DEBUG_INJECT" -eq 1 ] || [ "$NEEDS_STALL_DETECTOR" -eq 1 ] ||
   [ "$NEEDS_SYSLOG_SMALL" -eq 1 ] || [ "$NEEDS_MACHINE_K3" -eq 1 ] ||
   [ -n "$NEEDS_RAM_PA_END" ]; then
    EMU_BUILD_DIR="${LKL_REGRESS_BUILD_DIR:-$TOP_DIR/build/lkl-regress}"
    IMAGE_DIR="$EMU_BUILD_DIR/images"
    NVME_IMG="$IMAGE_DIR/nvme.img"
    NVME_PRE_IMG="$IMAGE_DIR/nvme-pre.dat"
    NVME_P8_IMG="$IMAGE_DIR/nvme-p8.dat"
    set -e
    if [ -f .config ]; then
        HAD_CONFIG=1
    else
        RESTORE_CONFIG=1
        CONFIG_SAVE="$(mktemp /tmp/rtmux-config.XXXXXX)"
        AUTOCONF_SAVE="$(mktemp /tmp/rtmux-autoconf.XXXXXX)"
        if [ -f "$AUTOCONF_H" ]; then
            cp "$AUTOCONF_H" "$AUTOCONF_SAVE"
            HAD_AUTOCONF=1
        fi
        "${MAKE:-make}" defconfig
    fi
    if [ "$MODE" = "fdmem-scan-max" ] &&
       ! grep -q '^CONFIG_ROOTTASK_HEAP_SIZE=2097152$' .config; then
        echo "qemu-regress: fdmem-scan-max needs CONFIG_ROOTTASK_HEAP_SIZE=2097152" >&2
        exit 2
    fi

    if [ "$NEEDS_LKL_SERVERS" -eq 1 ] &&
       ! grep -q '^CONFIG_LKL_SERVERS=y$' .config; then
        if [ "$RESTORE_CONFIG" -eq 0 ]; then
            CONFIG_SAVE="$(mktemp /tmp/rtmux-config.XXXXXX)"
            AUTOCONF_SAVE="$(mktemp /tmp/rtmux-autoconf.XXXXXX)"
            cp .config "$CONFIG_SAVE"
            if [ -f "$AUTOCONF_H" ]; then
                cp "$AUTOCONF_H" "$AUTOCONF_SAVE"
                HAD_AUTOCONF=1
            fi
            RESTORE_CONFIG=1
        fi

        if grep -q '^CONFIG_LKL_SERVERS=' .config; then
            sed -i.bak 's/^CONFIG_LKL_SERVERS=.*/CONFIG_LKL_SERVERS=y/' .config
        elif grep -q '^# CONFIG_LKL_SERVERS is not set' .config; then
            sed -i.bak 's/^# CONFIG_LKL_SERVERS is not set/CONFIG_LKL_SERVERS=y/' .config
        else
            printf '\nCONFIG_LKL_SERVERS=y\n' >>.config
        fi
        rm -f .config.bak
    fi
    if [ "$NEEDS_INSTRUMENTATION" -eq 1 ] &&
       ! grep -q '^CONFIG_INSTRUMENTATION=y$' .config; then
        if [ "$RESTORE_CONFIG" -eq 0 ]; then
            CONFIG_SAVE="$(mktemp /tmp/rtmux-config.XXXXXX)"
            AUTOCONF_SAVE="$(mktemp /tmp/rtmux-autoconf.XXXXXX)"
            cp .config "$CONFIG_SAVE"
            if [ -f "$AUTOCONF_H" ]; then
                cp "$AUTOCONF_H" "$AUTOCONF_SAVE"
                HAD_AUTOCONF=1
            fi
            RESTORE_CONFIG=1
        fi

        if grep -q '^CONFIG_INSTRUMENTATION=' .config; then
            sed -i.bak 's/^CONFIG_INSTRUMENTATION=.*/CONFIG_INSTRUMENTATION=y/' .config
        elif grep -q '^# CONFIG_INSTRUMENTATION is not set' .config; then
            sed -i.bak 's/^# CONFIG_INSTRUMENTATION is not set/CONFIG_INSTRUMENTATION=y/' .config
        else
            printf '\nCONFIG_INSTRUMENTATION=y\n' >>.config
        fi
        rm -f .config.bak
    fi
    for feature in DEBUG_INJECT LOCK_DEBUG; do
        [ "$NEEDS_DEBUG_INJECT" -eq 1 ] || continue
        [ "$feature" != LOCK_DEBUG ] || [ "$MODE" = lock-debug ] || continue
        grep -q "^CONFIG_${feature}=y$" .config && continue
        if [ "$RESTORE_CONFIG" -eq 0 ]; then
            CONFIG_SAVE="$(mktemp /tmp/rtmux-config.XXXXXX)"
            AUTOCONF_SAVE="$(mktemp /tmp/rtmux-autoconf.XXXXXX)"
            cp .config "$CONFIG_SAVE"
            if [ -f "$AUTOCONF_H" ]; then
                cp "$AUTOCONF_H" "$AUTOCONF_SAVE"
                HAD_AUTOCONF=1
            fi
            RESTORE_CONFIG=1
        fi

        sed -i -e "/^CONFIG_${feature}=/d" -e "/^# CONFIG_${feature} is not set$/d" .config
        printf 'CONFIG_%s=y\n' "$feature" >>.config
    done
    if [ "$NEEDS_STALL_DETECTOR" -eq 1 ] &&
       ! grep -q '^CONFIG_STALL_DETECTOR=y$' .config; then
        if [ "$RESTORE_CONFIG" -eq 0 ]; then
            CONFIG_SAVE="$(mktemp /tmp/rtmux-config.XXXXXX)"
            AUTOCONF_SAVE="$(mktemp /tmp/rtmux-autoconf.XXXXXX)"
            cp .config "$CONFIG_SAVE"
            if [ -f "$AUTOCONF_H" ]; then
                cp "$AUTOCONF_H" "$AUTOCONF_SAVE"
                HAD_AUTOCONF=1
            fi
            RESTORE_CONFIG=1
        fi

        if grep -q '^CONFIG_STALL_DETECTOR=' .config; then
            sed -i.bak 's/^CONFIG_STALL_DETECTOR=.*/CONFIG_STALL_DETECTOR=y/' .config
        elif grep -q '^# CONFIG_STALL_DETECTOR is not set' .config; then
            sed -i.bak 's/^# CONFIG_STALL_DETECTOR is not set/CONFIG_STALL_DETECTOR=y/' .config
        else
            printf '\nCONFIG_STALL_DETECTOR=y\n' >>.config
        fi
        rm -f .config.bak
    fi
    if [ "$NEEDS_SYSLOG_SMALL" -eq 1 ] &&
       ! grep -q '^CONFIG_ROOTTASK_SYSLOG_SIZE=4096$' .config; then
        if [ "$RESTORE_CONFIG" -eq 0 ]; then
            CONFIG_SAVE="$(mktemp /tmp/rtmux-config.XXXXXX)"
            AUTOCONF_SAVE="$(mktemp /tmp/rtmux-autoconf.XXXXXX)"
            cp .config "$CONFIG_SAVE"
            if [ -f "$AUTOCONF_H" ]; then
                cp "$AUTOCONF_H" "$AUTOCONF_SAVE"
                HAD_AUTOCONF=1
            fi
            RESTORE_CONFIG=1
        fi

        if grep -q '^CONFIG_ROOTTASK_SYSLOG_SIZE=' .config; then
            sed -i.bak 's/^CONFIG_ROOTTASK_SYSLOG_SIZE=.*/CONFIG_ROOTTASK_SYSLOG_SIZE=4096/' .config
        else
            printf '\nCONFIG_ROOTTASK_SYSLOG_SIZE=4096\n' >>.config
        fi
        rm -f .config.bak
    fi

    if [ -n "$NEEDS_RAM_PA_END" ] && [ "$NEEDS_MACHINE_K3" -eq 1 ]; then
        echo "qemu-regress: ${MODE}: NEEDS_RAM_PA_END boots QEMU virt, not with NEEDS_MACHINE_K3" >&2
        exit 2
    fi

    # The modes that set a RAM bound boot QEMU virt, whatever .config names.
    if [ -n "$NEEDS_RAM_PA_END" ]; then
        force_machine_config MACHINE_QEMU_VIRT \
            "CONFIG_RAM_PA_END=$NEEDS_RAM_PA_END"
    fi

    # The K3 modes test the K3 defaults, and a wrong RAM bound still boots on
    # virt, so check all three.
    if [ "$NEEDS_MACHINE_K3" -eq 1 ]; then
        force_machine_config MACHINE_SPACEMIT_K3 -- \
            CONFIG_KERNEL_LOAD_PA=0x102200000 \
            CONFIG_RAM_PA_START=0x100000000 \
            CONFIG_RAM_PA_END=0x500000000
    fi

    # Force regeneration: the sed edits above can leave .config no newer than a
    # stale autoconf.h, and make would then skip the rule.
    rm -f "$AUTOCONF_H"
    "${MAKE:-make}" "$AUTOCONF_H"

    # The default build/lkl-regress tree is shared by every forced-Kconfig mode
    # and the object rules there do not track headers or the config, so a tree
    # built for another option set or an older checkout silently yields a kernel
    # without the forced option (inject: "call refused: Function not
    # implemented"). Stamp the tree with a hash of the effective .config, the
    # commit, the tracked-file diff, and the contents of untracked (not ignored)
    # files, and start from nothing when the stamp differs: switching modes with
    # different options costs a full rebuild, repeating one costs none. A tree
    # named by LKL_REGRESS_BUILD_DIR is the caller's: it is never wiped here
    # (the Makefile's LKL smoke targets rebuild theirs from scratch themselves).
    if [ -z "${LKL_REGRESS_BUILD_DIR:-}" ] &&
       [ "${LKL_REGRESS_SKIP_BUILD:-0}" != 1 ]; then
        build_stamp="$({
            cat .config
            echo "lkl=$NEEDS_LKL_SERVERS instr=$NEEDS_INSTRUMENTATION"
            git -C "$TOP_DIR" rev-parse HEAD 2>/dev/null || echo nogit-$$-$RANDOM
            git -C "$TOP_DIR" diff HEAD 2>/dev/null
            (cd "$TOP_DIR" && git ls-files -z --others --exclude-standard 2>/dev/null |
                xargs -0 -r sha256sum 2>/dev/null)
        } | sha256sum | cut -d' ' -f1)"
        if [ "$(cat "$EMU_BUILD_DIR/.regress-stamp" 2>/dev/null)" != "$build_stamp" ]; then
            echo "  CLEAN    $EMU_BUILD_DIR (config or sources changed since its build)"
            rm -rf "$EMU_BUILD_DIR"
            mkdir -p "$EMU_BUILD_DIR"
            printf '%s\n' "$build_stamp" >"$EMU_BUILD_DIR/.regress-stamp"
        fi
    fi
    if [ "$NEEDS_LKL_SERVERS" -eq 1 ] && mode_has ext4-seed; then
        LKL_EXT4_IMG="$EMU_BUILD_DIR/lkl-ext4.img"
        MKFS_EXT4_BIN="$(find_mkfs_ext4 || true)"
        if [ -z "$MKFS_EXT4_BIN" ]; then
            echo "qemu-regress: mkfs.ext4 not found; install e2fsprogs" >&2
            exit 2
        fi
        mkdir -p "$EMU_BUILD_DIR" "$IMAGE_DIR"
        rm -f "$LKL_EXT4_IMG"
        truncate -s 8M "$LKL_EXT4_IMG"
        rm -rf "$EMU_BUILD_DIR/lkl-ext4-root"
        mkdir -p "$EMU_BUILD_DIR/lkl-ext4-root"
        printf 'hello from lkl-fsd\n' >"$EMU_BUILD_DIR/lkl-ext4-root/hello.txt"
        # The suite's ext4 cases need what the guest cannot create: a second
        # directory, one to mount over with a file to cover, and symbolic links
        # with a relative and an absolute target, and a FIFO.
        if [ "$MODE" = "syscall-testing-disk" ]; then
            mkdir "$EMU_BUILD_DIR/lkl-ext4-root/dir" \
                "$EMU_BUILD_DIR/lkl-ext4-root/nest"
            echo covered >"$EMU_BUILD_DIR/lkl-ext4-root/nest/covered"
            echo linked >"$EMU_BUILD_DIR/lkl-ext4-root/dir/linked"
            ln -s dir/linked "$EMU_BUILD_DIR/lkl-ext4-root/rel-link"
            ln -s /dev/shmem/vi-link-target \
                "$EMU_BUILD_DIR/lkl-ext4-root/abs-link"
            ln -s dir/made "$EMU_BUILD_DIR/lkl-ext4-root/new-link"
            ln -s "$(printf '%01500d' 0)" \
                "$EMU_BUILD_DIR/lkl-ext4-root/long-link"
            mkfifo "$EMU_BUILD_DIR/lkl-ext4-root/fifo"
        fi
        "$MKFS_EXT4_BIN" -q -F -d "$EMU_BUILD_DIR/lkl-ext4-root" "$LKL_EXT4_IMG"
        rm -f "$NVME_IMG" "$NVME_PRE_IMG" "$NVME_P8_IMG"
    fi

    # lkl-fsd-tricky reverses the FS oracle: host e2fsprogs authors the ext4
    # (hardlink/sparse/big dir/perms) and lkl-fsd must read it back.
    if [ "$MODE" = "lkl-fsd-tricky" ]; then
        LKL_EXT4_IMG="$EMU_BUILD_DIR/lkl-tricky.img"
        mkdir -p "$EMU_BUILD_DIR" "$IMAGE_DIR"
        bash "$SCRIPT_DIR/lkl/author-tricky-ext4.sh" "$LKL_EXT4_IMG" 8388608
        rm -f "$NVME_IMG" "$NVME_PRE_IMG" "$NVME_P8_IMG"
    fi
    if [ "$NEEDS_LKL_SERVERS" -eq 1 ] && mode_has fsd-archive; then
        validate_lkl_personality_archive fsd \
            'lkl.o+fs.o+iomem.o+jmp_buf.o+utils.o+virtio_blk.o+virtio.o' ||
            exit 1
    fi
    if [ "$NEEDS_LKL_SERVERS" -eq 1 ] && mode_has netd-archive; then
        validate_lkl_personality_archive netd \
            'lkl.o+fs.o+iomem.o+net.o+jmp_buf.o+utils.o+virtio_blk.o+virtio.o+virtio_net.o' ||
            exit 1
    fi
    if [ "${LKL_REGRESS_SKIP_BUILD:-0}" = 1 ]; then
        test -f "$EMU_BUILD_DIR/initramfs.cpio" || {
            echo "qemu-regress: LKL_REGRESS_SKIP_BUILD=1 but $EMU_BUILD_DIR/initramfs.cpio is missing" >&2
            exit 2
        }
    else
        make_args=(OUT="$EMU_BUILD_DIR")
        [ "$NEEDS_LKL_SERVERS" -eq 1 ] &&
            make_args+=(CONFIG_LKL_SERVERS=y)
        [ "$NEEDS_INSTRUMENTATION" -eq 1 ] &&
            make_args+=(CONFIG_INSTRUMENTATION=y)
        if [ "$NEEDS_INSTRUMENTATION" -eq 1 ]; then
            "${MAKE:-make}" -B "${make_args[@]}" startup
            "${MAKE:-make}" "${make_args[@]}" initramfs
        else
            "${MAKE:-make}" "${make_args[@]}" startup initramfs
        fi
    fi
    set +e
fi

if [ "$MODE" = "no-plic-k3" ]; then
    setup_fdt_initrd_high
fi

# The flat image, which QEMU loads at RAM base plus 0x200000, not at the ELF's
# load address.
if [ "$MODE" = "load-pa-mismatch" ]; then
    export EMU_KERNEL="$EMU_BUILD_DIR/arch/riscv/rtmux-kernel.bin"
fi

postprocess_trace_log()
{
    local log="$1"
    local ctf_dir="$log.ctf"
    local cfg_hash="unknown"
    local qemu_version="unknown"
    local git_sha="unknown"

    case "$MODE" in
        tracelogger|tracelogger-kcall|tracelogger-irq|tracelogger-pi|tracelogger-lkl-fsd|tracelogger-lkl-netd|tracelogger-lkl-netd-default) ;;
        *) return 0 ;;
    esac
    [ "$KEEP_LOGS" -eq 1 ] || return 0

    echo "  TRACE    ${log}.sched.csv"
    "$PYTHON" scripts/rt-trace-sched.py "$log" >"${log}.sched.csv" || return 1

    if [ -f .config ]; then
        if command -v sha256sum >/dev/null 2>&1; then
            cfg_hash=$(sha256sum .config | cut -d' ' -f1)
        else
            cfg_hash=$(shasum -a 256 .config | cut -d' ' -f1)
        fi
        cfg_hash="sha256:$cfg_hash"
    fi
    qemu_version=$("${QEMU:-qemu-system-riscv64}" --version 2>/dev/null |
        sed -n '1s/^QEMU emulator version //p')
    qemu_version=${qemu_version:-unknown}
    git_sha=${RTMUX_GIT_SHA:-}
    if [ -z "$git_sha" ]; then
        git_sha=$(git rev-parse --short HEAD 2>/dev/null || printf unknown)
    fi
    # Seeded non-empty so `set -u` on bash 3.2 does not trip on the expansion.
    local budget_args
    budget_args=(--guest-log "$log")
    if [ "$MODE" = "tracelogger-lkl-fsd" ] ||
       [ "$MODE" = "tracelogger-lkl-netd" ] ||
       [ "$MODE" = "tracelogger-lkl-netd-default" ]; then

        # Generate the host-op wait CSV first so the budget step can turn its
        # rows into rt-budget blocks alongside the lkl-measure rows.
        echo "  TRACE    ${log}.lkl-host.csv"
        "$PYTHON" scripts/rt-trace-lkl-host.py "$log" >"${log}.lkl-host.csv" ||
            return 1
        budget_args+=(--lkl-host "${log}.lkl-host.csv")
    elif [ "$MODE" = "tracelogger-kcall" ]; then

        # This mode exists to produce the per-kernel-call rows, so an empty
        # result is a failure, not an absence: without this the run stays green
        # when the kcall hook stops emitting.
        :
    else

        # The plain CTF-exporter self-test can have no budget rows.
        # tracelogger-irq also logs its initial kcall capture, but its
        # gate measures IRQ dispatch. tracelogger-pi gates on boost spans.
        budget_args+=(--allow-empty)
    fi

    # Every tracelogger mode gets a budget file: the LKL modes for their
    # lkl-measure rows, the rest for the per-kernel-call cost rows. Platform
    # contracts are chosen per row class by rt-trace-budget.py, not per mode:
    # one run can mix guest fs/net rows and kcall rows. kcall and pi_boost spans
    # are timer-only and fixed in the script; the classes below are named here,
    # each with its own citation and no fallback, and a row whose class is
    # unknown makes the script fail.
    budget_args+=(--platform-fs "qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT"
                  --platform-net "qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT, PB-IOMMU-UNDESCRIBED"
                  --platform-host "qemu-only PB-TIMER-RDTIME")
    echo "  TRACE    ${log}.rt-budget.md"
    "$PYTHON" scripts/rt-trace-budget.py "${log}.sched.csv" \
        --command "scripts/qemu-regress.sh --mode $MODE --timeout $TIMEOUT_BASE --keep-logs" \
        --config-hash "$cfg_hash" \
        --target "qemu-system-riscv64 ${qemu_version} virt, ${CPUS:-1} vCPU, 256M, TCG multi-thread" \
        --opensbi "QEMU bundled default (-bios ${BIOS:-default})" \
        --kernel-git-sha "$git_sha" \
        "${budget_args[@]}" >"${log}.rt-budget.md" || return 1

    echo "  TRACE    ${log}.irq.csv"
    "$PYTHON" scripts/rt-trace-irq.py "$log" >"${log}.irq.csv" || return 1

    rm -rf "$ctf_dir"
    echo "  TRACE    ${ctf_dir}"
    if ! "$PYTHON" scripts/rt-trace-ctf.py "$log" -o "$ctf_dir" \
            >"${log}.ctf.log" 2>&1; then
        cat "${log}.ctf.log"
        return 1
    fi

    # Parse the real captured CTF with the same reader Trace Compass uses. The
    # exporter unit test only exercises a synthetic trace, so this is where a
    # malformation that only real event volume or shapes trigger gets caught.
    # Skip where babeltrace2 is absent; fail closed where it is present.
    if command -v babeltrace2 >/dev/null 2>&1; then
        echo "  TRACE    ${ctf_dir} (babeltrace2)"
        if ! babeltrace2 "$ctf_dir" >"${log}.ctf.bt.log" 2>&1; then
            echo "babeltrace2 failed to parse $ctf_dir" >&2
            cat "${log}.ctf.bt.log"
            return 1
        fi
        if [ ! -s "${log}.ctf.bt.log" ]; then
            echo "babeltrace2 parsed $ctf_dir but produced no events" >&2
            return 1
        fi
    fi
}

run_kernel()
{
    printf '%s\n' "${EMU_KERNEL:-${EMU_BUILD_DIR:-${BUILD_DIR:-$TOP_DIR/build}}/arch/riscv/rtmux-kernel}"
}

run_identity()
{
    local prefix="$1" kernel hash
    kernel=$(run_kernel)
    hash=$(sha256sum "$kernel" 2>/dev/null | cut -d' ' -f1)
    echo "${prefix}commit: $(git -C "$TOP_DIR" rev-parse HEAD 2>/dev/null || echo unknown)"
    echo "${prefix}dirty files: $(git -C "$TOP_DIR" status --porcelain 2>/dev/null | wc -l)"
    echo "${prefix}kernel sha256: ${hash:-unavailable}"
    echo "${prefix}cpus: ${CPUS:-default}"
}

# dump_guest_state LOG PORT REASON [DUMP detach]: attach to the live gdb stub and
# write every hart's state to DUMP (LOG's .dump sibling by default), headed by
# the build identity. With "detach" gdb lets the guest run on afterwards. A gdb
# failure is written into the dump as such: an incomplete dump is never passed
# off as a complete one.
dump_guest_state()
{
    local log="$1" port="$2" reason="$3"
    local dump="${4:-${log%.log}.dump}"
    local after=()
    [ "${5:-}" = detach ] && after=(-ex detach)
    local kernel
    kernel=$(run_kernel)
    local gdb="${GDB:-gdb-multiarch}"

    {
        echo "# ${reason} dump for ${MODE}"
        run_identity '# '
    } >"$dump"
    echo "  DUMP     ${MODE}: ${reason}, dumping harts to ${dump}"
    if "$TIMEOUT_CMD" "$HANG_DUMP_S" "$gdb" -batch -ex "target remote :${port}" \
        -x "$TOP_DIR/scripts/gdb/dump-state.gdb" "${after[@]}" "$kernel" >>"$dump" 2>&1 &&
       grep -q "DUMP COMPLETE" "$dump"; then
        echo "# result: complete" >>"$dump"

        if [ "${6:-}" != defer-symbols ]; then
            symbolize_guest_dump "$dump"
        fi
    else
        echo "# result: GDB FAILED or timed out; this dump is INCOMPLETE" >>"$dump"
        echo "  HANG     ${MODE}: gdb dump failed or incomplete (see ${dump})"
    fi
}

symbolize_guest_dump()
{
    local dump="$1"
    # User-mode return addresses (roottask is a fixed-VA image at
    # 0xc0000000) do not resolve in the kernel ELF; symbolize them here.
    local roottask="${EMU_BUILD_DIR:-${BUILD_DIR:-$TOP_DIR/build}}/servers/roottask/roottask"
    local a2l="${ADDR2LINE:-${CROSS_COMPILE:-riscv-none-elf-}addr2line}"
    if [ -f "$roottask" ] && command -v "$a2l" >/dev/null 2>&1; then
        echo "# roottask symbols for \$ra/\$sepc values at 0xc0000000+:" >>"$dump"
        grep -aoE '^\$(ra|sepc) = (0xc[0-9a-f]{7}|[0-9]{10})' "$dump" |
            while read -r _ _ v; do
                case "$v" in 0x*) ;; *) v=$(printf '0x%x' "$v") ;; esac
                printf '#   %s -> %s\n' "$v" \
                    "$("$a2l" -f -e "$roottask" "$v" 2>/dev/null | paste -sd' ')" >>"$dump"
            done
        # The saved pc/ra of each READY or running thread, by the same map.
        echo "# thread pc/ra at 0xc0000000+:" >>"$dump"
        grep -aoE '(pc|ra)=0xc[0-9a-f]{7}' "$dump" | sort -u |
            while IFS== read -r k v; do
                printf '#   %s %s -> %s\n' "$k" "$v" \
                    "$("$a2l" -f -e "$roottask" "$v" 2>/dev/null | paste -sd' ')" >>"$dump"
            done
    fi
}

# check_spawn_storm_loader LOG: a resident whose loader could not map its data
# was starved of a roottask resource (K26): the run fails, whatever the tests
# reported.
check_spawn_storm_loader()
{
    local log="$1"

    if grep -q 'mmap of data failed' "$log"; then
        echo "  FAIL     spawn-storm: a process failed to map its data (ENOMEM in roottask)"
        grep -m 3 'mmap of data failed' "$log"
        return 1
    fi
}

# report_spawn_storm_cost LOG: print the last pshut line and each hart's last
# irqoff line logged before the guest's "storm done" marker, so they cover the
# storm at PROCS resident processes and not the residents' own exits after it.
report_spawn_storm_cost()
{
    local log="$1" out rc

    out=$(tr -d '\r' <"$log" | awk -v procs="$PROCS" '
        /spawn_storm: storm done residents=/ { done = ($NF == "residents=" procs); exit }
        match($0, /pshut: .*/) { pshut = substr($0, RSTART) }
        match($0, /irqoff: cpu=[0-9]+ .*/) {
            line = substr($0, RSTART)
            split(line, f, " ")
            last[f[2]] = line
        }
        END {
            if (!done) {
                print "  FAIL     spawn-storm did not finish its storm with " procs " residents"
                exit 1
            }
            if (pshut == "") {
                print "  FAIL     spawn-storm logged no pshut line (CONFIG_INSTRUMENTATION=y?)"
                exit 1
            }
            print "  procs=" procs " " pshut
            for (c in last)
                print "  procs=" procs " " last[c]
        }')
    rc=$?
    printf '%s\n' "$out" | sort -s -k2,2 -k3,3
    return $rc
}

# check_tlb_shootdown_late LOG: the report limit is fixed here, not read back
# from the kernel's messages. The kernel counted flush requests that dbgprint
# answered between its chunks during the long print. Only lines from the test's
# own shootdowns (cpu_tlb_flush_complete_probe) count, and each names the held
# hart 1, which is not the highest, so a later hart found answered must not take
# its place in the closing line. The 1 s hold, after the last 125 ms try, was
# reported, within 400 ms after the limit, and its wait's closing line came
# before it returned; in all there is at most one report for the 1 s hold, one
# for each 125 ms try whose wait the host stretched past the limit, and one for
# each try the kernel found had missed its hold, and none before the limit. The
# exact 250 ms threshold and the ticket's re-read before a report are not tested
# under controlled time: an early or late report costs one log line.
TLB_REPORT_MS=250
TLB_SLACK_MS=400

check_tlb_shootdown_late()
{
    local log="$1" line print_us unmaps polls late missed reports us waited sect
    local hold='tlb-held: hart=1 hold_ms='
    local probe='by cpu_tlb_flush_complete_probe'
    local report="TLB shootdown: hart 1 has not acknowledged in ${TLB_REPORT_MS} ms \\([0-9]+ us\\), ${probe} from [0-9a-f]+; still waiting"
    local closing="TLB shootdown: the last hart to answer, hart 1, acknowledged after [0-9]+ us, ${probe}"

    require_log_patterns_in_order "$log" "TLB shootdown report" \
        'tlb-print: try=[0-9]+ bytes=[0-9]+ print_us=[0-9]+ unmaps=[0-9]+ polls=-?[0-9]+' \
        "${hold}125 try=[0-9]+ waited_us=[0-9]+" "$report" "$closing" \
        "${hold}1000 try=[0-9]+ waited_us=[0-9]+" || return 1

    # Unmaps ran during the print, and it answered their requests from inside the
    # call. How long the print took depends on the host and is only reported.
    line=$(grep -a 'tlb-print: try=' "$log" | tail -n 1)
    print_us=$(printf '%s\n' "$line" | sed -n 's/.* print_us=\([0-9]*\).*/\1/p')
    unmaps=$(printf '%s\n' "$line" | sed -n 's/.* unmaps=\([0-9]*\).*/\1/p')
    polls=$(printf '%s\n' "$line" | sed -n 's/.* polls=\(-\{0,1\}[0-9]*\).*/\1/p')
    if [ "${unmaps:-0}" -lt 1 ] || [ "${polls:-0}" -lt 1 ]; then
        echo "  FAIL     ${MODE}: a print of ${print_us:-?} us across ${unmaps:-?} unmaps answered ${polls:-?} flush requests, want at least 1 of each"
        return 1
    fi

    # Every line from the test's shootdowns names hart 1.
    if grep -a "TLB shootdown: .*${probe}" "$log" |
        grep -av -e 'TLB shootdown: hart 1 has not acknowledged' \
            -e 'TLB shootdown: the last hart to answer, hart 1, acknowledged' |
        grep -aq .; then
        echo "  FAIL     ${MODE}: a report or closing line names a hart other than the held hart 1"
        return 1
    fi

    # The 1 s hold's own report and closing line, between the last 125 ms try
    # and the 1 s hold's result; its report near the limit.
    sect=$(awk -v h="$hold" 'index($0, h "125 try=") { buf = ""; next }
        { buf = buf $0 "\n" }
        index($0, h "1000 try=") && /waited_us=/ { printf "%s", buf; exit }' "$log")
    us=$(printf '%s' "$sect" | grep -aE "$report" | head -n 1 |
        sed -n 's/.* ms (\([0-9]*\) us).*/\1/p')
    if [ -z "$us" ] || ! printf '%s' "$sect" | grep -aqE "$closing"; then
        echo "  FAIL     ${MODE}: the 1000 ms hold has no report and closing line naming hart 1"
        return 1
    fi
    if [ "$us" -gt $(((TLB_REPORT_MS + TLB_SLACK_MS) * 1000)) ]; then
        echo "  FAIL     ${MODE}: the 1000 ms hold reported after ${us} us, want $(((TLB_REPORT_MS + TLB_SLACK_MS) * 1000)) at most"
        return 1
    fi

    late=$(grep -a "${hold}125 try=" "$log" | sed -n 's/.* waited_us=\([0-9]*\).*/\1/p' |
        awk -v l=$((TLB_REPORT_MS * 1000)) '$1 >= l { n++ } END { print n + 0 }')
    missed=$(grep -ac "${hold}[0-9]* try=[0-9]* missed" "$log")
    reports=$(grep -ac "has not acknowledged in [0-9]* ms ([0-9]* us), ${probe}" "$log")
    if [ "$reports" -gt $((late + 1 + missed)) ]; then
        echo "  FAIL     ${MODE}: ${reports} shootdown reports, want $((late + 1 + missed)) at most"
        return 1
    fi
    for us in $(sed -n "s/.*has not acknowledged in [0-9]* ms (\([0-9]*\) us), ${probe}.*/\1/p" "$log"); do
        if [ "$us" -lt $((TLB_REPORT_MS * 1000)) ]; then
            echo "  FAIL     ${MODE}: a report after ${us} us, want $((TLB_REPORT_MS * 1000)) at least"
            return 1
        fi
    done
    waited=$(grep -a "${hold}1000 try=[0-9]* waited_us=" "$log" | tail -n 1 | sed -n 's/.* waited_us=\([0-9]*\).*/\1/p')
    if [ "${waited:-0}" -lt $(((1000 - TLB_SLACK_MS) * 1000)) ]; then
        echo "  FAIL     ${MODE}: the 1000 ms hold waited ${waited:-?} us, want $(((1000 - TLB_SLACK_MS) * 1000)) at least"
        return 1
    fi
    echo "  tlb-shootdown-late: print of ${print_us} us answered ${polls} requests; ${reports} report(s); 1000 ms hold waited ${waited} us"
}

# report_teardown_span LOG: rt-check-instr's teardown-span verdict lines must be
# there for both phases, the gated-channel revoke and the interrupt release (on
# an instrumented kernel the probe may not SKIP), and their rounds become
# rt-budget blocks in LOG.rt-budget.md through scripts/rt-trace-budget.py.
report_teardown_span()
{
    local log="$1" summary irq_summary git_sha qemu_version cfg_hash="unknown"

    summary=$(tr -d '\r' <"$log" | grep -a '^teardown-span: base_procs=' | tail -n 1)
    if [ -z "$summary" ]; then
        echo "  FAIL     ${MODE}: teardown-span printed no verdict (skipped or died)"
        tr -d '\r' <"$log" | grep -a '^teardown-span' | tail -n 5
        return 1
    fi
    echo "  $summary"
    irq_summary=$(tr -d '\r' <"$log" |
        grep -a '^teardown-span: interrupt_release_scale base_attached=' | tail -n 1)
    if [ -z "$irq_summary" ]; then
        echo "  FAIL     ${MODE}: teardown-span printed no interrupt release verdict (phase not exercised or died)"
        tr -d '\r' <"$log" | grep -a '^teardown-span' | tail -n 5
        return 1
    fi
    echo "  $irq_summary"
    if [ -f .config ]; then
        if command -v sha256sum >/dev/null 2>&1; then
            cfg_hash="sha256:$(sha256sum .config | cut -d' ' -f1)"
        else
            cfg_hash="sha256:$(shasum -a 256 .config | cut -d' ' -f1)"
        fi
    fi
    qemu_version=$("${QEMU:-qemu-system-riscv64}" --version 2>/dev/null |
        sed -n '1s/^QEMU emulator version //p')
    git_sha=${RTMUX_GIT_SHA:-$(git rev-parse --short HEAD 2>/dev/null || printf unknown)}
    echo "  TRACE    ${log}.rt-budget.md"
    "$PYTHON" scripts/rt-trace-budget.py --teardown-log "$log" \
        --command "scripts/qemu-regress.sh --mode $MODE --timeout $TIMEOUT_BASE --keep-logs" \
        --config-hash "$cfg_hash" \
        --target "qemu-system-riscv64 ${qemu_version:-unknown} virt, ${CPUS:-1} vCPU, ${EMU_MEM_MB}M, TCG multi-thread" \
        --opensbi "QEMU bundled default (-bios ${BIOS:-default})" \
        --kernel-git-sha "$git_sha" >"${log}.rt-budget.md"
}

# report_pte_span LOG: rt-check-instr's pte-span verdict line must be there,
# and becomes rt-budget blocks in LOG.pte-span.rt-budget.md.
report_pte_span()
{
    local log="$1" summary git_sha qemu_version cfg_hash="unknown"

    summary=$(tr -d '\r' <"$log" | grep -a '^pte-span: rounds=' | tail -n 1)
    if [ -z "$summary" ]; then
        echo "  FAIL     ${MODE}: pte-span printed no verdict (skipped or died)"
        tr -d '\r' <"$log" | grep -a '^pte-span' | tail -n 5
        return 1
    fi
    if [ -f .config ]; then
        if command -v sha256sum >/dev/null 2>&1; then
            cfg_hash="sha256:$(sha256sum .config | cut -d' ' -f1)"
        else
            cfg_hash="sha256:$(shasum -a 256 .config | cut -d' ' -f1)"
        fi
    fi
    qemu_version=$("${QEMU:-qemu-system-riscv64}" --version 2>/dev/null |
        sed -n '1s/^QEMU emulator version //p')
    git_sha=${RTMUX_GIT_SHA:-$(git rev-parse --short HEAD 2>/dev/null || printf unknown)}
    echo "  TRACE    ${log}.pte-span.rt-budget.md"
    "$PYTHON" scripts/rt-trace-budget.py --pte-span-log "$log" --require-scoped-pte \
        --command "scripts/qemu-regress.sh --mode $MODE --timeout $TIMEOUT_BASE --keep-logs" \
        --config-hash "$cfg_hash" \
        --target "qemu-system-riscv64 ${qemu_version:-unknown} virt, ${CPUS:-1} vCPU, ${EMU_MEM_MB}M, TCG multi-thread" \
        --opensbi "QEMU bundled default (-bios ${BIOS:-default})" \
        --kernel-git-sha "$git_sha" >"${log}.pte-span.rt-budget.md" || return 1
    echo "  $summary"
    report_shootdown_wait "$log"
}

# report_shootdown_wait LOG: pte-span's per-hart longest TLB shootdown waits
# (the as_slock hold before one, and the wait for its acknowledgements), one
# line for each of the CPUS harts.
report_shootdown_wait()
{
    local log="$1" lines n

    lines=$(tr -d '\r' <"$log" | grep -a '^tlb-shootdown: hart=' | tail -n "${CPUS:-1}")
    n=$(printf '%s' "$lines" | grep -c '^tlb-shootdown: hart=' || true)
    if [ "$n" -ne "${CPUS:-1}" ]; then
        echo "  FAIL     ${MODE}: want ${CPUS:-1} tlb-shootdown lines, got $n"
        return 1
    fi
    printf '%s\n' "$lines" | sed 's/^/  /'
}

# check_hartwatch_reports LOG: neighbour-watchdog verdict. hart-watchdog needs
# exactly one report, naming the injected hart, at 2000..2500 ms of silence (the
# stall lasts 3 s, and the report must land within 2.5 s of the last progress);
# hart-watchdog-idle needs none. Reports may carry a "[n] " console prefix, so
# the match is not anchored.
check_hartwatch_reports()
{
    local log="$1" n line ms hart
    n="$(grep -c 'hartwatch: hart ' "$log" || true)"
    if [ "$MODE" = "hart-watchdog-idle" ]; then
        if [ "$n" -ne 0 ]; then
            echo "  FAIL     ${MODE}: $n unexpected hartwatch report(s) while idle"
            grep 'hartwatch: hart ' "$log" | head -n 5
            return 1
        fi
        return 0
    fi
    if [ "$n" -ne 1 ]; then
        echo "  FAIL     ${MODE}: want exactly one hartwatch report, got $n"
        grep 'hartwatch: hart ' "$log" | head -n 5
        return 1
    fi
    line="$(grep 'hartwatch: hart ' "$log")"
    hart="$(sed -n "s/.*RTMux ${MODE}: INJECT hart=\([0-9][0-9]*\).*/\1/p" "$log" | head -n 1)"
    ms="$(printf '%s\n' "$line" |
          sed -n "s/.*hartwatch: hart ${hart:-x} silent for \([0-9][0-9]*\) ms.*/\1/p")"
    if [ -z "$hart" ] || [ -z "$ms" ] || [ "$ms" -lt 2000 ] || [ "$ms" -gt 2500 ]; then
        echo "  FAIL     ${MODE}: report does not name injected hart '${hart}' at 2000..2500 ms: $line"
        return 1
    fi
    if [ "$MODE" = "hart-watchdog-console" ]; then

        # The report must land while the stalled hart still owns the console
        # lock: after the "held" line and before the "released" one.
        local held rep rel clean
        clean="$(tr -d '\r' <"$log")"
        held="$(printf '%s\n' "$clean" | grep -n 'inject: console lock held' | head -n 1 | cut -d: -f1)"
        rep="$(printf '%s\n' "$clean" | grep -n 'hartwatch: hart ' | head -n 1 | cut -d: -f1)"
        rel="$(printf '%s\n' "$clean" | grep -n 'inject: console lock released' | head -n 1 | cut -d: -f1)"
        if [ -z "$held" ] || [ -z "$rep" ] || [ -z "$rel" ] ||
           [ "$held" -ge "$rep" ] || [ "$rep" -ge "$rel" ]; then
            echo "  FAIL     ${MODE}: report not printed during the console-lock hold (held@${held:-none} report@${rep:-none} released@${rel:-none})"
            return 1
        fi
    fi
    return 0
}

# check_fault_report_bound LOG PATTERN N: a kernel report rate-limited by
# KPRINTF_RATELIMITED (kernel/include/log.h) that fired N times may print at
# most BURST + ceil(N / INTERVAL) + 1 lines, and once N passes the burst at
# least one line must carry the suppressed count, proving the events reached it.
check_fault_report_bound()
{
    local log="$1" pattern="$2" events="$3" burst interval limit lines

    burst=$(sed -nE 's/^#define[[:space:]]+KPRINTF_RL_BURST[[:space:]]+([0-9]+).*/\1/p' kernel/include/log.h)
    interval=$(sed -nE 's/^#define[[:space:]]+KPRINTF_RL_INTERVAL[[:space:]]+([0-9]+).*/\1/p' kernel/include/log.h)
    if [ -z "$burst" ] || [ -z "$interval" ]; then
        echo "  FAIL     ${MODE}: cannot read KPRINTF_RL_BURST/INTERVAL from kernel/include/log.h"
        return 1
    fi
    limit=$((burst + (events + interval - 1) / interval + 1))
    lines=$(grep -aF -c -- "$pattern" "$log" || true)
    if [ "$lines" -gt "$limit" ]; then
        echo "  FAIL     ${MODE}: ${lines} '${pattern}' lines for ${events} events, limit ${limit}"
        return 1
    fi
    if [ "$events" -gt $((burst + interval - 1)) ] &&
       ! grep -aF -- "$pattern" "$log" | grep -Eq 'suppressed, [0-9]+ total\)'; then
        echo "  FAIL     ${MODE}: no rate-limited '${pattern}' line carries a suppressed count"
        return 1
    fi
    echo "  OK       ${MODE}: ${lines} '${pattern}' lines for ${events} events (limit ${limit})"
}

# check_stack_guard_fault LOG KIND: the stack-overflow child of KIND (main or
# worker) printed the guard below its stack; the kernel's fault report for that
# pid must name an address inside it, so the overflow faulted on the guard and
# did not write into the mapping below. The report is rate-limited per call
# site; the two overflows are the third and fourth user faults of the
# fault-recovery boot, well inside KPRINTF_RL_BURST, so their lines print.
check_stack_guard_fault()
{
    local log="$1" kind="$2" line pid lo hi addr

    # The first child's: under --laps a later lap's report can be past the
    # rate limiter's burst and suppressed.
    line=$(grep -aE "^stack-guard kind=${kind} pid=[0-9]+ lo=[0-9a-f]{16} hi=[0-9a-f]{16}" "$log" |
           head -n 1)
    if [ -z "$line" ]; then
        echo "  FAIL     ${MODE}: no stack-guard line for the ${kind} stack"
        return 1
    fi
    [[ $line =~ pid=([0-9]+)\ lo=([0-9a-f]{16})\ hi=([0-9a-f]{16}) ]]
    pid=${BASH_REMATCH[1]} lo=${BASH_REMATCH[2]} hi=${BASH_REMATCH[3]}
    # The first report for that pid within a few lines of its stack-guard
    # line: the kernel writes to the UART directly and the child through the
    # console server, so the report can come a little early or late, while a
    # later child that reuses the pid must not stand in for it.
    addr=$(awk -v want="$line" -v pid="$pid" '
        NR == FNR { if (!w && $0 == want) w = FNR; next }
        FNR > w + 20 { exit }
        FNR >= w - 20 && match($0, "user fault: pid=" pid " tid=[0-9]+ signo=11 .* addr=[0-9a-f]+ ") {
            s = substr($0, RSTART, RLENGTH)
            sub(/.* addr=/, "", s)
            sub(/ $/, "", s)
            print s
            exit
        }' "$log" "$log")
    if [ -z "$addr" ]; then
        echo "  FAIL     ${MODE}: no SIGSEGV report for the ${kind} overflow (pid ${pid})"
        return 1
    fi
    if (( 16#$addr < 16#$lo || 16#$addr >= 16#$hi )); then
        echo "  FAIL     ${MODE}: ${kind} overflow faulted at ${addr}, outside the guard [${lo}, ${hi})"
        return 1
    fi
    echo "  OK       ${MODE}: ${kind} overflow faulted at ${addr} in the guard [${lo}, ${hi})"
}

# check_roottask_wait_reports LOG: roottask wait-scan verdict. Each held sync
# (the fixture prints "slow-server: WITHHOLD n" as it starts one) must produce
# exactly one "liveness: pid 1 tid <n> REPLY <ms>ms chid=<c>" line with the wait
# between 5000 and 7000 ms, and no liveness line may name a thread in RECV.
# Other states (an idle roottask worker parked on a condvar, say) are listed but
# do not decide the verdict. Lines may carry a "[n] " console prefix, so the
# match is not anchored.
check_roottask_wait_reports()
{
    local log="$1" held recv ms bad=0 n w l next
    held="$(grep -c 'slow-server: WITHHOLD ' "$log" || true)"
    recv="$(grep -c 'liveness: .* RECV ' "$log" || true)"
    if [ "$held" -ne 2 ]; then
        echo "  FAIL     ${MODE}: fixture held $held syncs, want 2"
        return 1
    fi

    # Each liveness line must fall between its own WITHHOLD line and the next
    # one (or the end of the log), exactly once.
    for n in 1 2; do
        w="$(grep -En "slow-server: WITHHOLD $n[[:space:]]*\$" "$log" | head -n 1 | cut -d: -f1)"
        next="$(grep -En "slow-server: WITHHOLD $((n + 1))[[:space:]]*\$" "$log" | head -n 1 | cut -d: -f1)"
        next="${next:-999999999}"
        l="$(awk -v a="$w" -v b="$next" \
            'NR > a && NR < b && /liveness: pid 1 tid [0-9]+ REPLY [0-9]+ms chid=[0-9]+/' "$log")"
        if [ "$(printf '%s\n' "$l" | grep -c .)" -ne 1 ]; then
            echo "  FAIL     ${MODE}: want one REPLY liveness line after WITHHOLD $n, got:"
            printf '%s\n' "$l"
            return 1
        fi
        ms="$(printf '%s\n' "$l" | sed -n 's/.* REPLY \([0-9]*\)ms .*/\1/p')"
        if [ "$ms" -lt 5000 ] || [ "$ms" -gt 7000 ]; then
            echo "  FAIL     ${MODE}: wait of ${ms} ms is outside 5000..7000"
            bad=1
        fi
    done
    if [ "$recv" -ne 0 ]; then
        echo "  FAIL     ${MODE}: $recv liveness line(s) name a receive-blocked thread"
        bad=1
    fi
    grep 'liveness: ' "$log" | grep -v ' REPLY ' | head -n 5 | sed 's/^/  note     /'
    return "$bad"
}

# log_has_crash LOG: whether LOG holds one of this mode's fatal markers that
# names a crash (not, say, a missing /usr).
log_has_crash()
{
    awk -v bad="$BAD_RE" -v crash="$RTMUX_CRASH_RE" '$0 ~ bad && $0 ~ crash { found=1; exit } END { exit !found }' "$1"
}

# injected_crash_seen LOG KIND: whether the crash in LOG is the one the
# crash-inject modes asked for: the kernel's "FATAL: KIND requested by
# debug-inject" line,
# after the mode's begin marker, with no other signature of BAD_RE before it.
# Any other crash or setup failure, during boot say, fails them.
injected_crash_seen()
{
    awk -v begin="$BEGIN_MARKER" -v report="FATAL: $2 requested by debug-inject" -v bad="$BAD_RE" '
        started && index($0, report) { found = 1; exit }
        $0 ~ bad { exit }
        index($0, begin) { started = 1 }
        END { exit !found }' "$1"
}

# guest_shut_down SOCK: whether the QEMU listening for QMP on SOCK holds a guest
# that has shut down. Under --gdb-on-timeout QEMU runs with -no-shutdown, so a
# guest that powers off (a roottask crash, crash-inject-shutdown, or the end of
# a run) leaves QEMU stopped rather than gone, and the gdb stub still answers.
guest_shut_down()
{
    [ -S "$1" ] || return 1
    "$TIMEOUT_CMD" 5 "$PYTHON" -I - "$1" 2>/dev/null <<'PY'
import json, socket, sys

s = socket.socket(socket.AF_UNIX)
s.settimeout(2)
s.connect(sys.argv[1])
f = s.makefile("rw")


def call(name):
    f.write(json.dumps({"execute": name}) + "\n")
    f.flush()
    while True:
        r = json.loads(f.readline())
        if "return" in r or "error" in r:
            return r


f.readline()  # greeting
call("qmp_capabilities")
status = call("query-status").get("return", {}).get("status")
sys.exit(0 if status == "shutdown" else 1)
PY
}

# qmp_system_reset SOCKET: reset the machine, as its reset button would.
qmp_system_reset()
{
    "$PYTHON" - "$1" <<'PY'
import json
import socket
import sys

s = socket.socket(socket.AF_UNIX)
s.settimeout(10)
s.connect(sys.argv[1])
f = s.makefile("rw")


def call(name):
    f.write(json.dumps({"execute": name}) + "\n")
    f.flush()
    while True:
        r = json.loads(f.readline())
        if "return" in r or "error" in r:
            return r


f.readline()  # greeting
call("qmp_capabilities")
sys.exit(0 if "return" in call("system_reset") else 1)
PY
}

# check_hang_inject_dump DUMP: the injected hang must have left a complete dump
# with a register block and a backtrace for every hart the guest has.
check_hang_inject_dump()
{
    local dump="$1" want="${CPUS:-1}" got bt
    got="$(grep -ac '^=== hart ' "$dump")"
    bt="$(grep -ac '^#0 ' "$dump")"
    if grep -q '^# result: complete' "$dump" && [ "$got" -eq "$want" ] &&
       [ "$bt" -ge "$want" ] && grep -q "^DUMP COMPLETE: ${want} harts" "$dump"; then
        return 0
    fi
    echo "  FAIL     ${MODE}: dump has $got hart blocks and $bt backtraces, want $want of each"
    return 1
}

# check_usr_reads TRACE: romfs reads a 4 KiB block of /usr with one command.
# Nothing else reads the disk past its partition table, LBAs 0 to 33.
check_usr_reads()
{
    local trace="$1"
    local nlb lba reads=0

    while read -r nlb lba; do
        [ "$((lba))" -ge 34 ] || continue
        if [ "$nlb" -ne 8 ]; then
            echo "  FAIL     ${MODE} read ${nlb} sector(s) of /usr at LBA ${lba}, want 8"
            return 1
        fi
        reads=$((reads + 1))
    done < <(sed -nE 's/^.*pci_nvme_read .* nlb ([0-9]+) .* lba (0x[0-9a-f]+)$/\1 \2/p' "$trace")
    if [ "$reads" -eq 0 ]; then
        echo "  FAIL     ${MODE} QEMU saw no read of /usr"
        return 1
    fi
}

# check_nvme_flushes LOG TRACE: dev-nvme sends one FLUSH for each cache it is
# asked to make durable, which its counter (nvmestat) and QEMU's trace of the
# controller both show.
check_nvme_flushes()
{
    local log="$1" trace="$2"
    local seen counts

    seen=$(grep -c 'pci_nvme_flush_ns ' "$trace")
    if [ "$MODE" = pci-nvme-smoke ]; then
        # One fsync() of the disk, and nothing else in a boot flushes.
        require_log_patterns "$log" "write cache flush" \
            'volatile write cache present' \
            'nvmestat: vwc=1 flushes=0 errors=0' \
            'nvmestat: fsync ok' \
            'nvmestat: vwc=1 flushes=1 errors=0' || return 1
        if [ "$seen" -ne 1 ]; then
            echo "  FAIL     ${MODE} QEMU saw ${seen} FLUSH(es), want 1"
            return 1
        fi
        return 0
    fi

    # lkl-fsd-flush: the guest's counter before and after a copy, after a sync
    # of that file, after another copy, after a sync(), after lkl-fsd-sync-test
    # (O_SYNC and O_DSYNC writes, which checks its own FLUSHes) and after a last
    # copy. The LKL kernel's periodic write-back is off, and the guest waits
    # past its default journal commit interval after the first copy, so each
    # copy must leave the counter alone, both syncs and the test must raise it,
    # and QEMU must see more FLUSH commands than the last reading, from the
    # shutdown. Neither a FLUSH nor the sweep's sync of a mount may fail or time
    # out.
    if grep -a -q -e 'nvme: Flush .*returned status' -e 'I/O error' \
        -e 'sync timeout: ' -e 'sync: budget exhausted' \
        -e 'sync: .*: error [0-9]' "$log"; then
        echo "  FAIL     ${MODE} saw a failed or unfinished FLUSH or sync"
        tail -n 160 "$log"
        return 1
    fi
    read -r -a counts <<<"$(tr -d '\r' <"$log" |
        sed -nE 's/^nvmestat: vwc=1 flushes=([0-9]+) errors=0$/\1/p' |
        tr '\n' ' ')"
    if [ "${#counts[@]}" -ne 7 ] ||
       [ "${counts[1]}" -ne "${counts[0]}" ] ||
       [ "${counts[2]}" -le "${counts[1]}" ] ||
       [ "${counts[3]}" -ne "${counts[2]}" ] ||
       [ "${counts[4]}" -le "${counts[3]}" ] ||
       [ "${counts[5]}" -le "${counts[4]}" ] ||
       [ "${counts[6]}" -ne "${counts[5]}" ] ||
       [ "$seen" -le "${counts[6]}" ]; then
        echo "  FAIL     ${MODE} want a FLUSH from fsync, sync, lkl-fsd-sync-test" \
             "and shutdown only:" \
             "counter ${counts[*]:-none}, QEMU saw ${seen}"
        tail -n 160 "$log"
        return 1
    fi
    # The guest passes before it shuts down: the sweep must have run to its end.
    if ! awk -v pass="$PASS_MARKER" \
        'index($0, pass) { p = 1 } p && /RT   sync: done/ { d = 1 }
         END { exit !d }' "$log"; then
        echo "  FAIL     ${MODE} saw no shutdown sweep after the guest passed"
        return 1
    fi
    echo "  FLUSH    ${MODE}: counter ${counts[*]}, QEMU saw ${seen}"
}

# run_one INDEX [RESERVED_SIZE [RESERVED_START]]
run_one()
{
    local idx="$1"
    local log rc result
    local cmd
    local mounted_line login_line
    local pass_seen=0
    local observe_shutdown=0 qmp_shutdown_seen=0
    if [ "$MODE" = "syscall-testing" ] && [ "$GDB_ON_TIMEOUT" -eq 1 ] &&
       [ "$DUMP_EVERY" -gt 0 ]; then
        observe_shutdown=1
    fi
    local pass_grace="$PASS_GRACE"

    # Kept logs go to a stable, findable path so follow-on post-processing
    # (differential checks, artifact collection) can name them
    # deterministically; ephemeral runs stay in a throwaway mktemp file.
    if [ "$KEEP_LOGS" -eq 1 ]; then
        log="${QEMU_REGRESS_LOG_DIR:-$TOP_DIR/build/lkl-logs}/${MODE}-${idx}.log"
        mkdir -p "${log%/*}" || return 1
        : > "$log" || return 1
    else
        log="$(mktemp "/tmp/rtmux-${MODE}-${idx}.XXXXXX")"
    fi
    LAST_LOG="$log"
    echo "  QEMU     ${MODE} run ${idx}/${REPEAT} (log: ${log})"
    if [ -n "${QEMU_REGRESS_LOG_DIR:-}" ]; then
        run_identity '' >"${log%.log}.identity"
    fi

    rc=0
    if [ -n "$EMU_BUILD_DIR" ]; then
        cmd=("${QEMU_HEADLESS_ENV[@]}" BUILD_DIR="$EMU_BUILD_DIR")
        if [ "$DISK_SUITE" -eq 1 ]; then
            cmd+=(EMU_ROMFS_TESTS=1)
        fi
        if [ -n "$LKL_EXT4_IMG" ]; then
            cmd+=(LKL_EXT4_IMG="$LKL_EXT4_IMG")
        fi
        cmd+=(./scripts/emu.sh)
    elif [ "$DISK_SUITE" -eq 1 ]; then
        cmd=("${QEMU_HEADLESS_ENV[@]}" EMU_ROMFS_TESTS=1 ./scripts/emu.sh)
    else
        cmd=("${QEMU_HEADLESS_ENV[@]}" ./scripts/emu.sh)
    fi
    if [ -n "$MODE_ARG" ]; then
        cmd+=("$MODE_ARG")
    fi
    if [ -n "$LAPS" ]; then
        cmd+=("rtmux.laps=${LAPS}")
    fi
    if [ -n "$SLOW_REAP" ]; then
        cmd+=("rtmux.slow_reap=${SLOW_REAP}")
    fi
    if [ "$MODE" = "crash-storm" ]; then
        cmd+=("rtmux.crash_iterations=${CRASH_ITERATIONS}")
    fi
    if [ "$MODE" = "soak" ]; then
        cmd+=("rtmux.soak_seconds=${SOAK_SECONDS}" "rtmux.soak_interval=${SOAK_INTERVAL}")
    fi
    if [ -n "$PROCS" ]; then
        cmd+=("rtmux.spawn_procs=${PROCS}")
        # Each resident /bin/cat takes about 1.6 MiB of physical memory, so the
        # default 256 MiB guest holds about 140 of them (K26): above 100, add
        # 2 MiB per resident to the default.
        if [ "$PROCS" -gt 100 ] &&
           [ "${EMU_MEM_MB:-0}" -lt $((256 + 2 * PROCS)) ]; then
            export EMU_MEM_MB=$((256 + 2 * PROCS))
        fi
    fi
    if [ "${#EXTRA_ARGS[@]}" -gt 0 ]; then
        cmd+=("${EXTRA_ARGS[@]}")
    fi
    local wrap_timeout="$TIMEOUT"
    local gdb_port='' qmp_sock='' qmp_opts='' log_size='' last_size=-1
    local start_s="$SECONDS" hung=0 hang_ok=0 crash_ok=0 signature=
    local live_dumps=0 live_bad=0
    if [ "$GDB_ON_TIMEOUT" -eq 1 ]; then

        # A port the OS reports free, so concurrent harness loops do not
        # collide: two pids can map to the same 20000 + pid % 20000. The
        # pid-based port stays as the fallback without python3.
        gdb_port=$("$PYTHON" -c 'import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])' 2>/dev/null) ||
            gdb_port=
        [ -n "$gdb_port" ] || gdb_port=$((20000 + ($$ % 20000) + ${idx%%-*}))
        cmd+=("-gdb-live=${gdb_port}")
        wrap_timeout=$((TIMEOUT + HANG_DUMP_S + 20)) # headroom for the dump
        if [ "$observe_shutdown" -eq 1 ]; then
            # The inner timeout excludes time spent collecting live dumps.
            wrap_timeout=$((wrap_timeout + (TIMEOUT / DUMP_EVERY) * (HANG_DUMP_S + 2)))
        fi

        # A guest that powers off would take QEMU, and the state to dump, with
        # it: keep the stopped guest, and ask QMP whether it has shut down.
        # The socket goes in /tmp, whose short path fits a socket name.
        if command -v "$PYTHON" >/dev/null 2>&1; then
            qmp_sock="$(mktemp -u /tmp/rtmux-qmp.XXXXXX)"
            qmp_opts="-no-shutdown -qmp unix:${qmp_sock},server=on,wait=off"
        elif [ "$observe_shutdown" -eq 1 ]; then
            echo "  FAIL     syscall-testing periodic dumps need python3 to observe shutdown via QMP"
            return 1
        fi
    fi

    # serial-unblock feeds the guest UART (QEMU's stdio) the bytes the guest
    # asks for: each "serial-inject: <seq> <hex>" line, seq counting from 0,
    # sends the byte 0x<hex> once, and so does each "console-inject: <seq>
    # <hex>" line, counted separately. Every other mode reads nothing.
    local stdin_src=/dev/null serial_fifo= serial_fd= serial_sent=0 serial_hex=
    local console_sent=0
    if [ "$MODE" = "serial-unblock" ]; then
        serial_fifo="$(mktemp -u "/tmp/rtmux-serial-unblock-fifo.XXXXXX")"
        mkfifo "$serial_fifo" || return 1
        exec {serial_fd}<>"$serial_fifo"
        stdin_src="$serial_fifo"
    fi
    local steal_audit=0 steal_pid= steal_opts="${EMU_QEMU_OPTS:-}" sample_opts=()
    if steal_audit_available "$log"; then
        steal_audit=1
        { mode_has wake-probe || mode_has rt-abuse; } && cmd+=("rtmux.host_audit=1")
        : >"${log}.steal-trace"
        [ "$STEAL_TRACE_EVENT" = yes ] &&
            steal_opts="${steal_opts:+$steal_opts }-trace goldfish_rtc_write -msg timestamp=on"
        steal_opts="${steal_opts:+$steal_opts }-D ${log}.steal-trace"
        mode_has rt-abuse && sample_opts=(--always --period-ms 10 --fast-ms 1)
        mode_samples_steal && sample_opts=(--always --period-ms 4)
        "$PYTHON" "$TOP_DIR/scripts/vcpu-steal.py" sample \
            --trace "${log}.steal-trace" --out "${log}.steal-sched" \
            ${sample_opts[@]+"${sample_opts[@]}"} &
        steal_pid=$!
    fi
    if [ -n "$qmp_opts" ]; then
        steal_opts="${steal_opts:+$steal_opts }${qmp_opts}"
    fi
    # lkl-fsd-vi-reset asks for a machine reset with each "reset-now" line.
    local reset_sock='' resets=0
    if [ "$MODE" = "lkl-fsd-vi-reset" ]; then
        reset_sock="$(mktemp -u /tmp/rtmux-reset.XXXXXX)"
        steal_opts="${steal_opts:+$steal_opts }-qmp unix:${reset_sock},server=on,wait=off"
    fi
    # The FLUSH commands, and for the smoke the reads, QEMU's controller saw, one
    # trace line each.
    local flush_trace=
    if [ "$MODE" = pci-nvme-smoke ] || [ "$MODE" = lkl-fsd-flush ]; then
        flush_trace="${log%.log}.nvme-trace"
        : >"$flush_trace"
        steal_opts="${steal_opts:+$steal_opts }-trace pci_nvme_flush_ns -D ${flush_trace}"
        if [ "$MODE" = pci-nvme-smoke ]; then
            steal_opts="$steal_opts -trace pci_nvme_read"
        fi
    fi
    local blkdebug=
    if [ "$MODE" = lkl-fsd-flush-fail ]; then
        blkdebug="${log%.log}.blkdebug"
        # The mount takes one FLUSH, which must pass; every later one fails.
        printf '%s\n' \
            '[set-state]' 'state = "1"' 'event = "flush_to_disk"' \
            'new_state = "2"' \
            '[inject-error]' 'state = "2"' 'event = "flush_to_disk"' \
            'iotype = "flush"' 'errno = "5"' >"$blkdebug"
    fi
    EMU_NVME_BLKDEBUG="$blkdebug" EMU_QEMU_OPTS="$steal_opts" \
        "$TIMEOUT_CMD" "$wrap_timeout" "${cmd[@]}" <"$stdin_src" >"$log" 2>&1 &
    local runner=$!
    local terminal=0 dump_symbols=inline
    local deferred_dumps=()
    [ "$observe_shutdown" -eq 0 ] || dump_symbols=defer-symbols
    while kill -0 "$runner" 2>/dev/null; do
        # crash-inject-shutdown's crash report comes before its power-off:
        # once it is in the log, leave it to the shutdown check below, which
        # dumps the stopped guest. Any signature before it ends the run here.
        if { [ "$observe_shutdown" -eq 0 ] && grep -Fq "$FAIL_MARKER" "$log"; } ||
           grep -Fq "RTMux ${MODE}: SKIP" "$log" ||
           { { [ "$MODE" != "crash-inject-shutdown" ] ||
               ! grep -aFq "FATAL: power-off crash requested by debug-inject" "$log"; } &&
             grep -Eq "$BAD_RE" "$log"; }; then
            # Only markers already fatal to this mode count. Some fixtures
            # deliberately fault or crash and check the guest's own report.
            if [ "$GDB_ON_TIMEOUT" -eq 1 ] &&
               log_has_crash "$log"; then
                dump_guest_state "$log" "$gdb_port" "unexpected crash"
                if [ "$MODE" = "crash-inject" ] &&
                   injected_crash_seen "$log" "crash" &&
                   check_hang_inject_dump "${log%.log}.dump"; then
                    crash_ok=1
                fi
            fi
            terminal=1
            kill "$runner" 2>/dev/null || true
            break
        fi
        while [ -n "$serial_fd" ] &&
              serial_hex="$(grep -m1 -aoE \
                  "console-inject: $console_sent [0-9a-f]{2}" "$log")"; do
            printf "\\x${serial_hex##* }" >&"$serial_fd"
            console_sent=$((console_sent + 1))
        done
        while [ -n "$serial_fd" ] &&
              serial_hex="$(grep -m1 -aoE \
                  "serial-inject: $serial_sent [0-9a-f]{2}" "$log")"; do
            printf "\\x${serial_hex##* }" >&"$serial_fd"
            serial_sent=$((serial_sent + 1))
        done
        if [ -n "$reset_sock" ] &&
           [ "$(grep -ac '^.*vi-save-reset: reset-now' "$log")" -gt "$resets" ]; then
            resets=$((resets + 1))
            echo "  RESET    ${MODE} system_reset ${resets}"
            qmp_system_reset "$reset_sock" ||
                echo "  FAIL     ${MODE}: system_reset was not accepted"
        fi
        # A guest that shut down under -no-shutdown leaves QEMU stopped. Ask
        # only once the log has stopped growing: a running guest prints. A
        # crash that ended in the shutdown is dumped first; any other shutdown
        # ends the run as QEMU exiting would have.
        if [ -n "$qmp_sock" ]; then
            log_size="$(wc -c <"$log")"
            if [ "$log_size" = "$last_size" ] && guest_shut_down "$qmp_sock" &&
               { [ "$observe_shutdown" -eq 0 ] ||
                 [ $((SECONDS - start_s)) -lt "$TIMEOUT" ]; }; then
                # A diagnostic run accepts no answer that arrived at or after
                # its deadline: it falls through to the timeout dump instead.
                qmp_shutdown_seen=1
                if [ "$observe_shutdown" -eq 1 ]; then
                    echo "  INFO     syscall-testing: QMP reported shutdown"
                fi
                if log_has_crash "$log"; then
                    dump_guest_state "$log" "$gdb_port" "guest shutdown after a crash"
                    if [ "$MODE" = "crash-inject-shutdown" ] &&
                       injected_crash_seen "$log" "power-off crash" &&
                       check_hang_inject_dump "${log%.log}.dump"; then
                        crash_ok=1
                    fi
                fi
                terminal=1
                kill "$runner" 2>/dev/null || true
                break
            fi
            last_size="$log_size"
        fi
        # Diagnostic syscall runs need the timeout and periodic dumps through
        # shutdown. Init prints its suite verdict before invoking shutdown -h.
        if [ "$observe_shutdown" -eq 0 ] && [ "$pass_seen" -eq 0 ] &&
           grep -q "$PASS_GREP" "$PASS_MARKER" "$log"; then
            pass_seen=1
        fi
        if [ "$pass_seen" -eq 1 ]; then
            if [ "$pass_grace" -le 0 ]; then
                terminal=1
                kill "$runner" 2>/dev/null || true
                break
            fi
            pass_grace=$((pass_grace - 1))
            sleep 1
            continue
        fi
        if [ "$terminal" -eq 1 ]; then
            kill "$runner" 2>/dev/null || true
            break
        fi
        sleep 1

        # A live dump stops the guest, so its time is not the guest's: move
        # the timeout's start by it, and look at the log again before
        # judging the run.
        if [ "$GDB_ON_TIMEOUT" -eq 1 ] && [ "$DUMP_EVERY" -gt 0 ] &&
           { [ "$observe_shutdown" -eq 0 ] || [ $((SECONDS - start_s)) -lt "$TIMEOUT" ]; } &&
           kill -0 "$runner" 2>/dev/null &&
           [ $((SECONDS - start_s)) -ge $(((live_dumps + 1) * DUMP_EVERY)) ]; then
            local dump_s="$SECONDS"
            live_dumps=$((live_dumps + 1))
            dump_guest_state "$log" "$gdb_port" "live dump ${live_dumps}" \
                "${log%.log}.live-${live_dumps}.dump" detach "$dump_symbols"
            if [ "$observe_shutdown" -eq 1 ]; then
                deferred_dumps+=("${log%.log}.live-${live_dumps}.dump")
            fi
            grep -q '^# result: complete' "${log%.log}.live-${live_dumps}.dump" ||
                live_bad=$((live_bad + 1))
            start_s=$((start_s + SECONDS - dump_s))
            continue
        fi

        # Wall-clock time, not loop passes: each pass also greps a growing
        # log, so on a loaded host a pass count falls behind the clock, and the
        # outer timeout (TIMEOUT plus the dump's headroom) killed QEMU before
        # the count reached TIMEOUT and the dump was taken.
        if [ "$GDB_ON_TIMEOUT" -eq 1 ] &&
           [ $((SECONDS - start_s)) -ge "$TIMEOUT" ]; then
            dump_guest_state "$log" "$gdb_port" "timeout after ${TIMEOUT}s" \
                "${log%.log}.dump" "" "$dump_symbols"
            if [ "$observe_shutdown" -eq 1 ]; then
                deferred_dumps+=("${log%.log}.dump")
            fi
            kill "$runner" 2>/dev/null || true
            hung=1
            if [ "$MODE" = "hang-inject" ]; then
                if check_hang_inject_dump "${log%.log}.dump"; then
                    hang_ok=1
                fi
            fi
            break
        fi
    done
    wait "$runner" 2>/dev/null || rc=$?
    local dump
    for dump in ${deferred_dumps[@]+"${deferred_dumps[@]}"}; do
        if grep -q '^# result: complete' "$dump"; then
            symbolize_guest_dump "$dump"
        fi
    done
    if [ -n "$qmp_sock" ]; then
        rm -f "$qmp_sock"
    fi
    if [ -n "$reset_sock" ]; then
        rm -f "$reset_sock"
        # A pass without both resets proves nothing.
        if [ "$resets" -ne 2 ]; then
            echo "  FAIL     ${MODE}: ${resets} resets, want 2"
            return 1
        fi
    fi
    if [ -n "$steal_pid" ]; then
        # The sampler stops by itself when QEMU is gone; the signal is for a
        # QEMU that never started.
        kill "$steal_pid" 2>/dev/null || true
        wait "$steal_pid" 2>/dev/null || true
    fi

    # The injected hang or crash was the test, and its dump is complete. QEMU
    # writes the log at its own offset, so add the verdict only once it is gone
    # and cannot write over the line.
    if [ "$hang_ok" -eq 1 ] || [ "$crash_ok" -eq 1 ]; then
        echo "RTMux ${MODE}: PASS" >>"$log"
    fi
    if [ -n "$serial_fd" ]; then
        exec {serial_fd}>&-
        rm -f "$serial_fifo"
    fi
    if [ "$hung" -eq 1 ] && [ "$hang_ok" -eq 1 ]; then
        rc=0 # the injected hang was the test, and its dump is complete
    elif [ "$hung" -eq 1 ]; then
        rc=124
    elif [ "$terminal" -eq 1 ] || [ "$pass_seen" -eq 1 ]; then
        rc=0
    fi

    # boot, boot-guard-split, boot-reserve and pci-nvme-smoke never exit the
    # guest (they idle at login:), so a timeout (rc=124) is expected once the
    # pass marker is in the log; tolerate it for them and fall through to the
    # login-in-log check below.
    if [ "$rc" -ne 0 ] &&
       { { [ "$IDLES_AT_LOGIN" -ne 1 ] && [ "$NVME_SMOKE" -ne 1 ]; } ||
         [ "$rc" -ne 124 ]; }; then
        if [ "$rc" -eq 124 ]; then
            echo "  FAIL     ${MODE} timed out after ${TIMEOUT}s"
            case_progress_report "$log" "$((SECONDS - start_s))"
        else
            echo "  FAIL     ${MODE} exited rc=${rc}"
        fi
        grep -En '^  FAIL  ' "$log" | head -n 40
        tail -n 120 "$log"
        return 1
    fi

    if [ "$live_bad" -gt 0 ]; then
        echo "  FAIL     ${MODE}: ${live_bad} of ${live_dumps} live dumps incomplete"
        return 1
    fi
    if [ "$live_dumps" -gt 0 ]; then
        echo "  DUMP     ${MODE}: ${live_dumps} live dumps, guest ran on" \
             "($(cat "${log%.log}".live-*.dump | grep -c 'hart in firmware') harts caught in firmware)"
    fi

    # Before the begin marker: a crash during boot names its line too.
    if [ "$crash_ok" -ne 1 ] &&
       signature="$(crash_signature_report "$log" "$BAD_RE")"; then
        echo "  FAIL     ${MODE} boot log contains crash/fault signature"
        tail -n 160 "$log"
        echo "$signature"
        return 1
    fi

    if ! grep -Fq "$BEGIN_MARKER" "$log"; then
        echo "  FAIL     ${MODE} missing begin marker: ${BEGIN_MARKER}"
        tail -n 120 "$log"
        return 1
    fi

    if grep -Fq "RTMux ${MODE}: SKIP" "$log"; then
        echo "  FAIL     ${MODE} did not run (the guest skipped it); a mode that must run cannot pass by skipping:"
        grep -E "^${MODE}: SKIP|RTMux ${MODE}: SKIP" "$log" | head -n 3
        return 1
    fi

    if grep -Fq "$FAIL_MARKER" "$log"; then
        if [ "$steal_audit" -eq 1 ] && mode_has rt-abuse &&
           tr -d '\r' <"$log" | grep -qx 'rt-abuse: deadline-only failure' &&
           "$PYTHON" "$TOP_DIR/scripts/rt-abuse-check.py" --deadline-only "$log" &&
           rt_abuse_host_audit "$log"; then
            echo "  INVALID  ${MODE} run ${idx}: host scheduling explains the late wakes; not counted"
            return "$RC_INVALID_RUN"
        fi
        echo "  FAIL     ${MODE} reported guest failure"

        # The tail can scroll the failing test out of view; name it first. Some
        # suites put one space after the verdict, others two.
        grep -En '^  FAIL ' "$log" | head -n 40

        # Then show each failure with the last lines its test printed since the
        # previous verdict: a test prints its per-case detail there, and CI
        # keeps no guest log.
        awk '/^  (PASS|FAIL|GAP|SKIP|ok) /{
                 if ($0 ~ /^  FAIL /) {
                     for (i = (n > 24 ? n - 24 : 0); i < n; i++)
                         print ctx[i % 24]
                     print NR ":" $0
                 }
                 n = 0
                 next
             }
             { ctx[n++ % 24] = NR "-" $0 }' "$log" | head -n 120
        tail -n 160 "$log"
        return 1
    fi

    if ! grep -q "$PASS_GREP" "$PASS_MARKER" "$log"; then
        echo "  FAIL     ${MODE} missing pass marker: ${PASS_MARKER}"
        tail -n 160 "$log"
        return 1
    fi

    if [ "$observe_shutdown" -eq 1 ] && [ "$qmp_shutdown_seen" -eq 0 ]; then
        echo "  FAIL     syscall-testing ended without observing shutdown"
        return 1
    fi

    if [ "$MODE" = "serial-unblock" ] && ! awk '
        /getty B0 begin/ { active = 1 }
        /getty B0 end/ { active = 0 }
        active && /^RTMux\r?$/ { banners++ }
        active && /getty: end of file/ { hangups++ }
        /getty retake begin/ { retake = 1; retakes++ }
        /getty retake end/ { retake = 0 }
        retake && /Password:/ { asked++ }
        /getty trying begin/ { trying = 1 }
        /getty trying end/ { trying = 0 }
        trying && /getty: cannot take the line: / { said++ }
        /getty again begin/ { repeating = 1 }
        /getty again held/ { held = 1 }
        /getty again end/ { repeating = 0 }
        repeating && /getty: cannot take the line: No such file/ {
            if (held) after++; else before++
        }
        END { exit !(banners == 1 && hangups == 1 && retakes == 1 && !asked &&
                     said == 2 && before == 1 && after == 1) }
    ' "$log"; then
        echo "  FAIL     unexpected getty banner or diagnostic count"
        return 1
    fi

    if [ -n "$LAPS" ]; then
        local lap lap_lines failed
        # The serial log ends lines with CR LF, and grep -E does not read "\r"
        # in a pattern as a carriage return: drop the CRs first. Read the log
        # once: a grep -q that stops early on a pipe leaves tr a broken pipe.
        lap_lines=$(tr -d '\r' <"$log" | grep -E '^lap=[0-9]+ (PASS|FAIL)$' || true)
        # A multi-stage mode prints one lap=1..N set per stage, so a PASS line
        # for each lap does not mean every stage passed it: no lap may FAIL.
        failed=$(grep -m1 ' FAIL$' <<<"$lap_lines" || true)
        if [ -n "$failed" ]; then
            echo "  FAIL     ${MODE} lap failed: $failed"
            tail -n 160 "$log"
            return 1
        fi
        for lap in $(seq 1 "$LAPS"); do
            if ! grep -qx "lap=${lap} PASS" <<<"$lap_lines"; then
                echo "  FAIL     ${MODE} missing lap line: lap=${lap} PASS"
                tail -n 160 "$log"
                return 1
            fi
        done
    fi

    # lkl-multi-crash proves lkl-fsd survives an lkl-netd crash. The absence of
    # /net alone would also hold if lkl-netd merely exited cleanly, so require
    # the crash path's own marker (the one --serve-net-crash-on-ping prints)
    # before trusting the isolation result.
    if [ "$MODE" = "lkl-multi-crash" ] &&
       ! grep -Fq 'lkl: virtio-net crash after bounced tx' "$log"; then
        echo "  FAIL     ${MODE} lkl-netd did not crash after its first bounced TX"
        tail -n 160 "$log"
        return 1
    fi

    # A mode that runs /bin/tracelogger passes only on a capture that finished
    # whole: tracelogger prints its closing lines after its last drain, so a
    # capture the mode's end cut short, or that the bounded wait for it killed,
    # has none, and the windows the trace exports are built from would be
    # truncated without a word. A capture that lost buffers or records prints
    # FAIL instead of PASS; any tracelogger FAIL line fails the mode.
    case "$MODE" in
        tracelogger | tracelogger-kcall | tracelogger-pi | tracelogger-lkl-fsd | \
            tracelogger-lkl-netd | tracelogger-lkl-netd-default)
            tl_verdict=$(tr -d '\r' <"$log" |
                grep -E '^tracelogger: (FAIL|PASS$|captured [0-9]+ events$)')
            case "$tl_verdict" in
                *"tracelogger: FAIL"*)
                    echo "  FAIL     ${MODE} tracelogger reported a failed capture"
                    printf '%s\n' "$tl_verdict" | grep '^tracelogger: FAIL'
                    return 1
                    ;;
            esac
            case "$tl_verdict" in
                *"tracelogger: captured "*"tracelogger: PASS"*) ;;
                *)
                    echo "  FAIL     ${MODE} tracelogger did not finish its capture"
                    tail -n 160 "$log"
                    return 1
                    ;;
            esac
            ;;
    esac

    if [ "$MODE" = "lkl-netd-direct-denied" ] &&
       ! grep -Fq 'lkl-netd: lkl_start_kernel returned' "$log"; then
        echo "  FAIL     ${MODE} did not boot lkl-netd directly"
        tail -n 160 "$log"
        return 1
    fi

    # The *-restart modes pass only if the supervisor brought up a *restarted*
    # generation -- "gen 1 up" proves the full crash -> cap-reclaim -> respawn
    # -> republish cycle ran, not just that generation 0 came up.
    case "$MODE" in
        lkl-netd-restart | lkl-fsd-restart)
            if ! grep -Fq 'lkl-supervisor: gen 1 up' "$log"; then
                echo "  FAIL     ${MODE} supervisor did not bring up a restarted generation"
                tail -n 160 "$log"
                return 1
            fi
            ;;
    esac

    if [ "$IDLES_AT_LOGIN" -eq 1 ] || [ "$NVME_SMOKE" -eq 1 ]; then
        if grep -q 'login:.*romfs:' "$log"; then
            echo "  FAIL     ${MODE} log interleaves login prompt with romfs mount output"
            grep -n 'login:.*romfs:' "$log" | tail -n 5
            return 1
        fi
        mounted_line="$(grep -n 'romfs: mounted romfs at /usr' "$log" |
                        head -n 1 | cut -d: -f1)"
        login_line="$(grep -n '^login:' "$log" | head -n 1 | cut -d: -f1)"
        if [ -z "$mounted_line" ] || [ -z "$login_line" ] ||
           [ "$login_line" -le "$mounted_line" ]; then
            echo "  FAIL     ${MODE} reached login before /usr mount completion was logged"
            tail -n 160 "$log"
            return 1
        fi
    fi

    # PCI/NVMe bring-up smoke: the boot reaches login with /usr mounted before
    # it (checked above), and every stage of PCI enumeration + NVMe driver
    # attach left its diagnostic in the log. Covers ECAM discovery, device
    # attach + BAR0 mapping (sizing), device identity, block I/O (GPT parse),
    # IRQ/MSI vector allocation, and that mainfs= actually selected the NVMe p8
    # device. Each pattern is a short substring that survives console
    # interleaving — the SBI console splits long writes, so a single line like
    # "controller at <bdf> BAR0 0x<addr>" can arrive as two, hence the separate
    # "controller at" and "BAR0 0x" checks rather than one combined regex.
    if [ "$NVME_SMOKE" -eq 1 ]; then
        for re in \
            'pci-host-ecam-generic' \
            'dev-nvme: controller at ' \
            'BAR0 0x' \
            'nvme: controller VID:DID' \
            'GPT OK, [0-9]+ partition' \
            'IRQ=[0-9]+ vector=[0-9]+' \
            'dev=/dev/nvme0n1p8'; do
            if ! grep -Eq "$re" "$log"; then
                echo "  FAIL     ${MODE} missing PCI/NVMe diagnostic: ${re}"
                tail -n 160 "$log"
                return 1
            fi
        done
    fi

    if [ -n "$flush_trace" ]; then
        check_nvme_flushes "$log" "$flush_trace" || return 1
    fi
    if [ "$NVME_SMOKE" -eq 1 ]; then
        check_usr_reads "$flush_trace" || return 1
    fi

    if [ "$MODE" = "lkl-fsd-flush-fail" ]; then
        require_log_patterns "$log" "failed FLUSH" \
            'nvme: Flush nsid=1 returned status ' \
            'lkl-fsd-sync-test: PASS' \
            'sync: /fs/root/flush[.]txt: Input/output error' \
            'nvmestat: vwc=1 flushes=[0-9]+ errors=[1-9]' || return 1
    fi

    if [ "$MODE" = "lkl-netd-revoke" ]; then
        if ! grep -Eq 'lkl: virtio-net crash after bounced tx' "$log"; then
            echo "  FAIL     ${MODE} did not crash after virtio-net TX"
            tail -n 160 "$log"
            return 1
        fi
    fi

    if [ "$MODE" = "lkl-fsd-restart" ]; then
        if ! grep -Eq 'lkl: block crash after host copy' "$log"; then
            echo "  FAIL     ${MODE} did not crash after an LKL block copy"
            tail -n 160 "$log"
            return 1
        fi
    fi

    if [ "$MODE" = "hart-watchdog" ] || [ "$MODE" = "hart-watchdog-console" ] ||
       [ "$MODE" = "hart-watchdog-idle" ]; then
        check_hartwatch_reports "$log" || return 1
    fi

    if [ "$MODE" = "roottask-wait-watch" ]; then
        check_roottask_wait_reports "$log" || return 1
    fi

    if [ "$MODE" = "crash-storm" ]; then
        scripts/crash-storm-check.sh "$log" "$CRASH_ITERATIONS" || {
            echo "  FAIL     crash-storm verdict"
            return 1
        }
    fi

    if [ "$MODE" = "rt-check-instr" ]; then
        report_teardown_span "$log" || return 1
        report_pte_span "$log" || return 1
    fi

    if [ "$MODE" = "icount-gate" ]; then
        "$PYTHON" scripts/icount-gate-check.py "$log" docs/rt-budgets.md || {
            echo "  FAIL     icount-gate verdict"
            return 1
        }
    fi

    if [ "$MODE" = "soak" ]; then
        "$PYTHON" scripts/soak-check.py "$log" || {
            echo "  FAIL     soak verdict"
            return 1
        }
    fi

    if [ "$MODE" = "rt-abuse" ] || [ "$MODE" = "rt-abuse-instr" ]; then
        "$PYTHON" scripts/rt-abuse-check.py "$log" || {
            echo "  FAIL     ${MODE} verdict"
            return 1
        }
    fi

    if [ "$MODE" = "loan-privatize" ]; then
        require_log_patterns "$log" "held loan and private mappings" \
            "^  PASS  a held raise for A preserves C's pending priority[[:space:]]*$" \
            '^  PASS  a failed cow undo split retains the requested protection[[:space:]]*$' \
            '^  PASS  1000 fresh unlinked shm copies preserve the reader[[:space:]]*$' || return 1
    fi
    if [ "$MODE" = "syscall-testing-disk" ]; then
        require_log_patterns "$log" "store after an asynchronous msync" \
            '^  PASS  a store after msync\(MS_ASYNC\) of a served file is taken[[:space:]]*$' ||
            return 1
    fi
    if [ "$MODE" = "pte-partial" ]; then
        require_log_patterns "$log" "page-table and alias tests" \
            '^  PASS  pa pq range[[:space:]]*$' \
            '^  PASS  page zero rejects malformed numeric arguments[[:space:]]*$' \
            '^  PASS  page zero disarm remains valid[[:space:]]*$' \
            '^  PASS  slow zero numeric limits[[:space:]]*$' \
            '^  PASS  fail zero numeric limits[[:space:]]*$' \
            '^  PASS  fail zero rejection preserves arm[[:space:]]*$' \
            '^  PASS  uncached page zero failure[[:space:]]*$' \
            '^  PASS  file page zero failure[[:space:]]*$' \
            '^  PASS  mem_offset fails closed on zero error[[:space:]]*$' \
            '^  PASS  mem_offset zero failure was injected[[:space:]]*$' \
            '^  PASS  mem_offset retries same mapping[[:space:]]*$' \
            '^  PASS  msync invalidate keeps the contained alias range mapped' \
            '^  PASS  msync leaves nonoverlapping alias pages intact' \
            '^  PASS  msync leaves disjoint alias intact[[:space:]]*$' \
            '^  PASS  msync leaves adjacent mapping intact' \
            '^  PASS  msync invalidate keeps every alias mapped' \
            "^  PASS  msync invalidate gives both aliases the file's new bytes[[:space:]]*\$" \
            '^  PASS  msync invalidate keeps its full range mapped and reads it[[:space:]]*$' \
            '^  PASS  msync invalidate refreshes the range in place[[:space:]]*$' \
            '^  PASS  msync reports a failed write-back and stores nothing[[:space:]]*$' \
            '^  PASS  msync stores a page whose earlier write-back failed[[:space:]]*$' \
            '^  PASS  msync reports a short write-back[[:space:]]*$' \
            '^  PASS  msync stores a page whose short write-back was retried[[:space:]]*$' \
            '^  PASS  msync of a truncated file writes only below its end[[:space:]]*$' \
            "^  PASS  msync writes a store made while its page's write was held[[:space:]]*\$" \
            '^  PASS  msync reports a failed flush after writing the page[[:space:]]*$' \
            "^  PASS  a last mapping's unwritten page is written once its server recovers[[:space:]]*\$" \
            "^  PASS  a closed file's unwritten page is written once its server recovers[[:space:]]*\$" \
            '^  PASS  an unwritten page its server never takes goes after 3 tries[[:space:]]*$' \
            '^  PASS  msync keeps a page it could not map[[:space:]]*$' \
            '^  PASS  msync keeps a page whose write failed[[:space:]]*$' \
            '^  PASS  msync keeps a page whose write stopped short[[:space:]]*$' \
            "^  PASS  msync fails when it cannot take a page's store[[:space:]]*\$" \
            '^  PASS  msync writes nothing past a truncated end[[:space:]]*$' \
            '^  PASS  msync leaves what a no-sync mapping only references[[:space:]]*$' \
            '^  PASS  msync writes nothing when the size query fails[[:space:]]*$' \
            '^  PASS  msync writes nothing when the size query is interrupted[[:space:]]*$' \
            '^  PASS  msync writes nothing when a shrink cannot be applied[[:space:]]*$' \
            '^  PASS  msync invalidate with no size keeps the mapping[[:space:]]*$' \
            '^  PASS  msync invalidate fails a read that claims too much[[:space:]]*$' \
            '^  PASS  msync invalidate waits for a held page write[[:space:]]*$' \
            '^  PASS  msync invalidate gives up on a held flush[[:space:]]*$' \
            '^  PASS  msync invalidate keeps a store made during its write-back[[:space:]]*$' \
            '^  PASS  msync writes nothing when a growth loses the size[[:space:]]*$' \
            '^  PASS  munmap writes when the size cannot be asked[[:space:]]*$' \
            '^  PASS  exit writes when the size cannot be asked[[:space:]]*$' \
            "^  PASS  a discarded object's unwritten page is logged[[:space:]]*\$" \
            'mmap: discarding 1 unwritten page\(s\) of dev ' \
            "^  PASS  msync writes what a grown file's page holds[[:space:]]*\$" \
            "^  PASS  msync reads appended bytes of a grown file[[:space:]]*\$" \
            "^  PASS  msync reads appended bytes after a later mmap[[:space:]]*\$" \
            "^  PASS  msync reads appended bytes after each growth[[:space:]]*\$" \
            '^  PASS  msync keeps a store and the bytes appended after it[[:space:]]*$' \
            '^  PASS  msync takes a large growth a few pages at a time[[:space:]]*$' \
            "^  PASS  msync drops a store past a shrunk file's end[[:space:]]*\$" \
            "^  PASS  msync drops a store past the file's end in its last page[[:space:]]*\$" \
            '^  PASS  munmap removes its entries before it writes[[:space:]]*$' \
            '^  PASS  msync writes a page a long read filled[[:space:]]*$' \
            '^  PASS  read into a read-only private mapping fails[[:space:]]*$' \
            '^  PASS  msync writes the next page a faulted read reached[[:space:]]*$' \
            '^  PASS  msync writes only the pages a faulted read reached[[:space:]]*$' \
            "^  PASS  msync skips the page after a reply's refused entry[[:space:]]*\$" \
            '^  PASS  a faulted read into a read-only mapping writes nothing[[:space:]]*$' \
            '^  PASS  a process that stores and exits has its stores written[[:space:]]*$' \
            '^  PASS  a robust mutex word the kernel marks is written[[:space:]]*$' \
            '^  PASS  a long read into a page already stored to is written[[:space:]]*$' \
            '^  PASS  a new view works after msync invalidate[[:space:]]*$' \
            '^  PASS  msync refuses a size it cannot hold[[:space:]]*$' \
            '^  PASS  msync of a file only read through asks its server nothing[[:space:]]*$' \
            '^  PASS  munmap of a mapping of a read-only file collects nothing[[:space:]]*$' \
            '^  PASS  munmap whose collection failed keeps a store made meanwhile[[:space:]]*$' \
            "^  PASS  a shrunk file's lost page does not hold back a reload[[:space:]]*\$" \
            '^  PASS  a reload keeps a store made as it changes the page[[:space:]]*$' \
            '^  PASS  a reload keeps a store of the byte it holds[[:space:]]*$' \
            '^  PASS  msync invalidate gives way to a store[[:space:]]*$' \
            '^  PASS  msync invalidate gives way to a pipe read[[:space:]]*$' \
            '^  PASS  msync invalidate gives way to a held transfer[[:space:]]*$' \
            '^  PASS  msync invalidate takes a page a short read only maps[[:space:]]*$' \
            '^  PASS  msync invalidate waits for a transfer before its copy[[:space:]]*$' \
            '^  PASS  msync keeps bytes appended before the writable mmap[[:space:]]*$' \
            '^  PASS  msync writes a page again after a shrink and regrowth[[:space:]]*$' \
            '^  PASS  msync does not return bytes a truncation removed[[:space:]]*$' \
            '^  PASS  msync writes the pages after one that fails[[:space:]]*$' \
            '^  PASS  msync takes no bytes a read only claims[[:space:]]*$' \
            '^  PASS  msync forgets a growth that failed partway[[:space:]]*$' \
            '^  PASS  msync writes the pages below a growth that failed[[:space:]]*$' \
            '^  PASS  unmapping a read-only mapping writes nothing[[:space:]]*$' \
            '^  PASS  msync of a killed process stops between pages[[:space:]]*$' \
            '^  PASS  msync invalidate keeps a store made meanwhile[[:space:]]*$' \
            '^  PASS  msync invalidate that fails keeps the mapping[[:space:]]*$' \
            '^  PASS  msync invalidate alone keeps a store[[:space:]]*$' \
            '^  PASS  msync invalidate of a PROT_NONE mapping keeps stores[[:space:]]*$' \
            '^  PASS  msync writes a page a read\(\) filled[[:space:]]*$' \
            '^  PASS  msync writes only the pages a short read reached[[:space:]]*$' \
            '^  PASS  read into a read-only shared mapping fails[[:space:]]*$' \
            '^  PASS  msync invalidate through a reader keeps other stores[[:space:]]*$' \
            '^  PASS  msync beside an mmap leaves its reload alone[[:space:]]*$' \
            '^  PASS  msync writes a store made before mprotect took write[[:space:]]*$' \
            '^  PASS  msync writes a page past the size it last knew[[:space:]]*$' \
            '^  PASS  msync fails a write that claims more than it was given[[:space:]]*$' \
            '^  PASS  msync writes a store made after an earlier msync[[:space:]]*$' \
            '^  PASS  msync writes a store made after mprotect gave write[[:space:]]*$' \
            '^  PASS  msync writes a store through a mapping made read-only[[:space:]]*$' \
            '^  PASS  munmap writes a store made after msync[[:space:]]*$' \
            '^  PASS  a later mmap of a changed file keeps unwritten stores[[:space:]]*$' \
            '^  PASS  msync keeps a store made past a size it asks[[:space:]]*$' \
            '^  PASS  msync zeros no store made past a size it asks[[:space:]]*$' \
            '^  PASS  msync invalidate keeps a store past its first size[[:space:]]*$' \
            '^  PASS  msync keeps a store past the size it grows to[[:space:]]*$' \
            '^  PASS  an mmap.s old size erases no store[[:space:]]*$' \
            '^  PASS  an mmap.s old size erases no collected store[[:space:]]*$' \
            '^  PASS  msync drops what a truncation left beside a store[[:space:]]*$' \
            '^  PASS  a later mmap keeps a modified page after a clean one[[:space:]]*$' \
            '^  PASS  munmap whose collection always fails still unmaps[[:space:]]*$' \
            '^  PASS  a failed growth keeps stores made meanwhile[[:space:]]*$' \
            '^  PASS  a growth keeps stores made while it reads[[:space:]]*$' \
            '^  PASS  a growth whose collection fails keeps a store[[:space:]]*$' \
            '^  PASS  a failed growth keeps a store past the old size[[:space:]]*$' \
            '^  PASS  a munmap whose growth fails keeps a store[[:space:]]*$' \
            '^  PASS  a failed munmap harvest writes no clean page[[:space:]]*$' \
            '^  PASS  a failed invalidation invents no stores[[:space:]]*$' \
            '^  PASS  munmap with unreadable dirty bits keeps stores[[:space:]]*$' \
            '^  PASS  a failed munmap write-back keeps the page modified[[:space:]]*$' \
            'munmap: pid [0-9]+: write back of 0x[0-9a-f]+-0x[0-9a-f]+ failed: ' \
            '^  PASS  private ELF page holds file bytes then BSS[[:space:]]*$' \
            '^  PASS  private ELF BSS leaves the shared page intact[[:space:]]*$' \
            '^  PASS  ELF mapping past EOF zero failure[[:space:]]*$' \
            '^  PASS  ELF past EOF zero failure was injected[[:space:]]*$' \
            '^  PASS  failed ELF mapping leaves no anonymous tail[[:space:]]*$' \
            '^  PASS  ELF mapping past EOF retries[[:space:]]*$' \
            '^  PASS  private ELF of a physical object ending mid-page is refused[[:space:]]*$' \
            '^  PASS  private ELF of MAP_PHYS memory ending mid-page is refused[[:space:]]*$' \
            '^  PASS  refused physical ELF mapping leaves nothing[[:space:]]*$' \
            '^  PASS  private ELF of whole physical pages maps the memory[[:space:]]*$' \
            '^  PASS  mprotect write leaves a shared memory page intact[[:space:]]*$' \
            '^  PASS  mprotect write leaves the file page intact[[:space:]]*$' \
            '^  PASS  mprotect write in two steps leaves the object intact[[:space:]]*$' \
            '^  PASS  ELF mapping wholly past EOF is refused[[:space:]]*$' \
            '^  PASS  ELF mapping past EOF leaves its range and neighbours intact[[:space:]]*$' \
            '^  PASS  mprotect copy keeps the pages readable[[:space:]]*$' \
            '^  PASS  mprotect copy of an unlinked object keeps the pages readable[[:space:]]*$' \
            '^  PASS  munmap that cannot split a past-end mark keeps it[[:space:]]*$' \
            '^  PASS  mmap that cannot mark past the end leaves no mark[[:space:]]*$' \
            '^  PASS  mmap that cannot mark past the end leaves no mark in its first region[[:space:]]*$' \
            '^  PASS  mem_offset length of a physical window ends with it[[:space:]]*$' \
            '^  PASS  mem_offset fails on an unmapped address[[:space:]]*$' \
            '^  PASS  mem_offset fails outside the user address range[[:space:]]*$' \
            '^  PASS  mem_offset reports the reinitialized frame[[:space:]]*$' \
            '^  PASS  mem_offset races mappings without deadlock[[:space:]]*$' \
            '^  PASS  mem_offset race reports the mapping.s frames[[:space:]]*$' \
            '^  PASS  mem_offset race mapper[[:space:]]*$' || return 1
    fi

    if [ "$MODE" = "reply-claim" ]; then
        if grep -aEq '^  SKIP  ' "$log"; then
            echo "  FAIL     reply-claim requires every race case to run"
            grep -aE '^  SKIP  ' "$log"
            return 1
        fi
        require_log_patterns "$log" "reply-claim race tests" \
            '^  PASS  stall watch failed start cleans up[[:space:]]*$' \
            '^  PASS  IMTO failed watch disarms pending hold[[:space:]]*$' \
            '^  PASS  IMTO disarm releases claimed hold[[:space:]]*$' \
            '^  PASS  inject input snapshot[[:space:]]*$' \
            '^  PASS  rejected stall arm ready[[:space:]]*$' \
            '^  PASS  rejected stall arm switch[[:space:]]*$' \
            '^  PASS  rejected stall arm timer-fire[[:space:]]*$' \
            '^  PASS  rejected stall arm steal[[:space:]]*$' \
            '^  PASS  rejected stall arm reprio[[:space:]]*$' \
            '^  PASS  rejected stall arm block[[:space:]]*$' \
            '^  PASS  rejected stall arm cap-peek[[:space:]]*$' \
            '^  PASS  rejected stall arm send-pick[[:space:]]*$' \
            '^  PASS  rejected stall arm imto-bounce[[:space:]]*$' \
            '^  PASS  rejected stall arm block-recheck[[:space:]]*$' \
            '^  PASS  rejected stall arm timeout-start[[:space:]]*$' \
            '^  PASS  inject arm contract[[:space:]]*$' \
            '^  PASS  reply_unblock_restart reply completes[[:space:]]*$' \
            '^  PASS  reply_unblock_restart restart taken[[:space:]]*$' \
            '^  PASS  reply_unblock_restart[[:space:]]*$' \
            '^  PASS  reply_detached_connection stall taken[[:space:]]*$' \
            '^  PASS  reply_detached_connection detach seen in the window[[:space:]]*$' \
            '^  PASS  reply_detached_connection invalid duration[[:space:]]*$' \
            '^  PASS  reply_detached_connection invalid duration preserves status[[:space:]]*$' \
            '^  PASS  reply_detached_connection invalid pid[[:space:]]*$' \
            '^  PASS  reply_detached_connection invalid pid preserves status[[:space:]]*$' \
            '^  PASS  reply_detached_connection excessive duration[[:space:]]*$' \
            '^  PASS  reply_detached_connection excessive duration preserves status[[:space:]]*$' \
            '^  PASS  reply_detached_connection malformed arms preserve status[[:space:]]*$' \
            '^  PASS  reply_detached_connection valid rearm resets status[[:space:]]*$' \
            '^  PASS  reply_detached_connection[[:space:]]*$' \
            '^  PASS  claim_release_keeps_wake timeout met the claim[[:space:]]*$' \
            '^  PASS  claim_release_keeps_wake[[:space:]]*$' \
            '^  PASS  send_skips_woken_notification_receiver window taken[[:space:]]*$' \
            '^  PASS  send_skips_woken_notification_receiver drain woken[[:space:]]*$' \
            '^  PASS  send_skips_woken_notification_receiver[[:space:]]*$' \
            '^  PASS  send_skips_woken_notification_receiver replied[[:space:]]*$' \
            '^  PASS  claimed notification interrupt met the claim[[:space:]]*$' \
            '^  PASS  claimed notification interrupt keeps the delivery[[:space:]]*$' \
            '^  PASS  claimed notification interrupt leaves the next wait[[:space:]]*$' \
            '^  PASS  claimed disconnect notice interrupt met the claim[[:space:]]*$' \
            '^  PASS  claimed disconnect notice interrupt keeps the delivery[[:space:]]*$' \
            '^  PASS  claimed disconnect notice interrupt leaves the next wait[[:space:]]*$' \
            '^  PASS  claimed notification cancel met the claim[[:space:]]*$' \
            '^  PASS  claimed notification cancel keeps the delivery[[:space:]]*$' \
            '^  PASS  claimed notification cancel is acted on[[:space:]]*$' \
            '^  PASS  claimed disconnect notice cancel met the claim[[:space:]]*$' \
            '^  PASS  claimed disconnect notice cancel keeps the delivery[[:space:]]*$' \
            '^  PASS  claimed disconnect notice cancel is acted on[[:space:]]*$' \
            '^  PASS  claimed notification kill met the claim[[:space:]]*$' \
            '^  PASS  claimed notification kill is acted on[[:space:]]*$' \
            '^  PASS  claimed disconnect notice kill met the claim[[:space:]]*$' \
            '^  PASS  claimed disconnect notice kill is acted on[[:space:]]*$' \
            '^  PASS  claimed faulting notification interrupt met the claim[[:space:]]*$' \
            '^  PASS  claimed faulting notification interrupt keeps the delivery[[:space:]]*$' \
            '^  PASS  claimed faulting notification interrupt leaves the next wait[[:space:]]*$' \
            '^  PASS  claimed faulting disconnect notice interrupt met the claim[[:space:]]*$' \
            '^  PASS  claimed faulting disconnect notice interrupt keeps the delivery[[:space:]]*$' \
            '^  PASS  claimed faulting disconnect notice interrupt leaves the next wait[[:space:]]*$' \
            '^  PASS  unqueued notification interrupt met the window[[:space:]]*$' \
            '^  PASS  unqueued notification interrupt keeps the delivery[[:space:]]*$' \
            '^  PASS  unqueued notification interrupt leaves the next wait[[:space:]]*$' \
            '^  PASS  unqueued disconnect notice interrupt met the window[[:space:]]*$' \
            '^  PASS  unqueued disconnect notice interrupt keeps the delivery[[:space:]]*$' \
            '^  PASS  unqueued disconnect notice interrupt leaves the next wait[[:space:]]*$' \
            '^  PASS  unqueued notification cancel met the window[[:space:]]*$' \
            '^  PASS  unqueued notification cancel keeps the delivery[[:space:]]*$' \
            '^  PASS  unqueued notification cancel is acted on[[:space:]]*$' \
            '^  PASS  unqueued disconnect notice cancel met the window[[:space:]]*$' \
            '^  PASS  unqueued disconnect notice cancel keeps the delivery[[:space:]]*$' \
            '^  PASS  unqueued disconnect notice cancel is acted on[[:space:]]*$' \
            '^  PASS  unqueued notification kill met the window[[:space:]]*$' \
            '^  PASS  unqueued notification kill is acted on[[:space:]]*$' \
            '^  PASS  unqueued disconnect notice kill met the window[[:space:]]*$' \
            '^  PASS  unqueued disconnect notice kill is acted on[[:space:]]*$' \
            '^  PASS  unqueued faulting notification interrupt met the window[[:space:]]*$' \
            '^  PASS  unqueued faulting notification interrupt keeps the delivery[[:space:]]*$' \
            '^  PASS  unqueued faulting notification interrupt leaves the next wait[[:space:]]*$' \
            '^  PASS  unqueued faulting disconnect notice interrupt met the window[[:space:]]*$' \
            '^  PASS  unqueued faulting disconnect notice interrupt keeps the delivery[[:space:]]*$' \
            '^  PASS  unqueued faulting disconnect notice interrupt leaves the next wait[[:space:]]*$' \
            '^  PASS  seen_ready_thread_parks window met[[:space:]]*$' \
            '^  PASS  seen_ready_thread_parks[[:space:]]*$' \
            '^  PASS  seen_ready_thread_parks receives afterwards[[:space:]]*$' \
            '^  PASS  seen_ready_keeps_timeout window met[[:space:]]*$' \
            '^  PASS  seen_ready_keeps_timeout[[:space:]]*$' \
            '^  PASS  seen_ready_thread_reaped window met[[:space:]]*$' \
            '^  PASS  seen_ready_thread_reaped[[:space:]]*$' \
            '^  PASS  seen_ready_keeps_copy send window met[[:space:]]*$' \
            '^  PASS  seen_ready_keeps_copy send[[:space:]]*$' \
            '^  PASS  seen_ready_keeps_copy receive window met[[:space:]]*$' \
            '^  PASS  seen_ready_keeps_copy receive[[:space:]]*$' \
            '^  PASS  seen_ready_keeps_copy reply window met[[:space:]]*$' \
            '^  PASS  seen_ready_keeps_copy reply[[:space:]]*$' \
            '^  PASS  long_send_destroyed_midway[[:space:]]*$' \
            '^  PASS  long_send_destroyed_midway ended within the hold[[:space:]]*$' \
            '^  PASS  long_send_destroyed_midway destroyed[[:space:]]*$' \
            '^  PASS  long_send_destroyed_midway gave the held job up[[:space:]]*$' \
            '^  PASS  reply_unblock_race timeout held in the window[[:space:]]*$' \
            '^  PASS  reply_unblock_race reply delivered[[:space:]]*$' \
            '^  PASS  reply_unblock_race reply held in the window[[:space:]]*$' \
            '^  PASS  reply_unblock_race[[:space:]]*$' \
            '^  PASS  IMTO bounce race fixture[[:space:]]*$' \
            '^  PASS  IMTO bounce leaves later send alone[[:space:]]*$' \
            '^  PASS  timeout_start_wake_race[[:space:]]*$' \
            '^  PASS  rejected stall arm deferred-fire[[:space:]]*$' \
            '^  PASS  rejected stall arm imto-pending[[:space:]]*$' \
            '^  PASS  rejected stall arm stop-park[[:space:]]*$' \
            '^  PASS  rejected stall arm stop-parked[[:space:]]*$' \
            '^  PASS  rejected stall arm thread-cont[[:space:]]*$' \
            '^  PASS  IMTO bounce waits for a queuing sender[[:space:]]*$' \
            '^  PASS  deferred timeout leaves a later receive alone[[:space:]]*$' \
            '^  PASS  block recheck race fixture[[:space:]]*$' \
            '^  PASS  stale block recheck leaves the new wait intact[[:space:]]*$' \
            '^  PASS  later cancel ends the new wait[[:space:]]*$' \
            '^  PASS  block recheck lost-claim fixture[[:space:]]*$' \
            '^  PASS  stale block recheck leaves the new wait intact \(lost claim\)[[:space:]]*$' \
            '^  PASS  lost cancel claims post no cancel[[:space:]]*$' \
            '^  PASS  rejected stall arm block-release[[:space:]]*$' \
            '^  PASS  block release race fixture[[:space:]]*$' \
            '^  PASS  block release leaves the next send blocked[[:space:]]*$' \
            '^  PASS  block release sender is received[[:space:]]*$' || return 1
    fi

    if [ "$MODE" = "long-send-destroy" ]; then
        # Account for every result, including duplicates and skipped checks.
        if ! awk -v laps="${LAPS:-1}" '
            BEGIN {
                name = "  PASS  long_send_destroyed_midway"
                expected[name] = expected[name " ended within the hold"] = 1
                expected[name " destroyed"] = expected[name " gave the held job up"] = 1
            }
            /^  (PASS|FAIL|SKIP|GAP) +/ {
                sub(/[[:space:]]+$/, "")
                if (!($0 in expected) || seen[$0]++) exit 1
            }
            /^=== Results:/ {
                for (line in expected) {
                    if (!seen[line]) exit 1
                    delete seen[line]
                }
                runs++
            }
            END {
                if (runs != laps) exit 1
                for (line in seen) exit 1
            }
        ' "$log"; then
            echo "  FAIL     expected four long_send_destroyed_midway passes per lap"
            return 1
        fi
    fi

    if [ "$MODE" = "spawn-storm" ]; then
        check_spawn_storm_loader "$log" || return 1
        if [ -n "$PROCS" ]; then
            report_spawn_storm_cost "$log" || return 1
        fi
    fi

    if [ "$MODE" = "logger-restart" ]; then
        if ! grep -Eq '^logger-restart: PASS first=[0-9]+ second=[0-9]+' "$log"; then
            echo "  FAIL     ${MODE} did not prove logger respawn"
            tail -n 160 "$log"
            return 1
        fi
    fi

    if [ "$MODE" = "timebase-24mhz" ]; then
        check_timer_path "$log" sstc 24000000 || return 1
    fi
    if [ "$MODE" = "sstc-absent" ] || [ "$MODE" = "sstc-partial" ]; then
        check_timer_path "$log" sbi || return 1
    fi

    if [ "$MODE" = "fdt-reserved-memory" ]; then
        check_fdt_resv "$log" || return 1
    fi

    if [ "$#" -gt 1 ]; then
        check_boot_reserve "$log" "${@:2}" || return 1
    fi
    if [ -n "${LIMIT_RAM_MB:-}" ]; then
        # The machine's RAM starts at 0x80000000; the limit keeps its first
        # LIMIT_RAM_MB MiB and leaves out the rest of EMU_MEM_MB.
        check_limit_ram "$log" \
            "$(printf '%x' $((0x80000000 + LIMIT_RAM_MB * 1048576)))" \
            "$(printf '%x' $((0x80000000 + EMU_MEM_MB * 1048576 - 1)))" || return 1
    fi

    # Here rather than in the caller: a passing log is removed below.
    if [ "$MODE" = "boot-reserve" ] && [[ $idx == *-split ]]; then
        require_log_patterns "$log" "split RAM bank fixture" \
            'fdt: reserved /memreserve/ \[84000000\.\.84001000\)' \
            'fdt: reserved /memreserve/ \[84400000\.\.8fe00000\)' || return 1
    fi

    case "$MODE" in
    smp-hart-start-fail|smp-hart-start-late|smp-ap-crash-early|smp-sparse-harts|smp-too-many-harts)
        check_smp_bringup "$log" || return 1
        ;;
    esac

    if [ "$MODE" = "no-plic-k3" ]; then
        require_log_patterns "$log" "K3 machine boot" \
            'Domain0 Next Address +: 0x0*102200000[[:space:]]*$' \
            'plic_init: the configured machine has no PLIC, external interrupts disabled' || return 1
    fi
    if [ "$MODE" = "no-plic" ] || [ "$MODE" = "no-plic-k3" ]; then
        require_log_patterns "$log" "PLIC-less boot" \
            'init_intrinfo: timer\(base=[0-9]+,n=1\), no PLIC' \
            'plic_init: (no PLIC in the device tree|the configured machine has no PLIC), external interrupts disabled' \
            "smp: ${CPUS} harts online[[:space:]]*$" \
            '\[ Welcome to RTMux \]' \
            'dev-nvme: interrupt_attach_thread\(vector=[0-9]+\) failed: Invalid argument' || return 1
    fi

    if [ "$MODE" = "boot-guard-split" ]; then
        require_log_patterns "$log" "guard page split" \
            'kernel_guard_page: split a level-1 leaf at ffffffc[0-9a-f]+' || return 1
    fi

    if [ "$MODE" = "no-plic-seip" ]; then
        # The inject prints the CPU it arms; the crash must name that CPU.
        seip_cpu=$(sed -n 's/.*seip-no-plic: arming cpu \([0-9]*\).*/\1/p' \
            "$log" | head -n 1)
        require_log_patterns "$log" "plic_claim() crash without a PLIC" \
            'plic_init: no PLIC in the device tree, external interrupts disabled' \
            'seip-no-plic: arming cpu [0-9]+' \
            "CRASH: .*plic\\.c:[0-9]+ .*plic_claim: external interrupt on cpu ${seip_cpu:-none} with no PLIC" \
            '=== END CRASH DUMP ===' || return 1
    fi

    if [ "$MODE" = "ram-pa-end-low" ]; then
        require_log_patterns "$log" "RAM bound crash" \
            'CRASH: startup/entry\.c:[0-9]+ .*RAM \[80200000\.\.90000000\) lies outside \[80000000\.\.88000000\) \(CONFIG_RAM_PA_START, CONFIG_RAM_PA_END\)' \
            '=== END CRASH DUMP ===' || return 1
    fi

    if [ "$MODE" = "load-pa-mismatch" ]; then
        require_log_patterns "$log" "load address crash" \
            'CRASH: startup/entry\.c:[0-9]+ .*kernel runs at 80200000 but is linked for 102200000 \(CONFIG_KERNEL_LOAD_PA\)' \
            '=== END CRASH DUMP ===' || return 1
    fi

    if [ "$MODE" = "tlb-shootdown-late" ]; then
        check_tlb_shootdown_late "$log" || return 1
    fi

    if [ "$MODE" = "startup-crash" ]; then
        require_log_patterns "$log" "startup crash dump" \
            'CRASH: startup/[a-z]+\.c:[0-9]+ .* injected startup crash' \
            'crash rendezvous: 1 arrived, 1 expected' \
            '=== END CRASH DUMP ===' || return 1
        if ! tr -d '\000' <"$log" | cmp -s - "$log"; then
            echo "  FAIL     ${MODE} NUL byte in the console output"
            return 1
        fi
    fi

    case "$MODE" in
    rt-check|rt-check-instr)
        check_rt_heap "$log" rt-check || return 1
        ;;
    rt-abuse|rt-abuse-instr)
        check_rt_heap "$log" rt-abuse || return 1
        ;;
    rt-abuse-hog)
        rt_abuse_hog_check "$log" "$steal_audit" && rc=0 || rc=$?
        if [ "$rc" -eq "$RC_INVALID_RUN" ]; then
            echo "  INVALID  ${MODE} run ${idx}: the host's own waits cover the starved wakes; not counted"
            return "$RC_INVALID_RUN"
        fi
        [ "$rc" -eq 0 ] || return 1
        ;;
    esac

    if [ "$MODE" = "fault-recovery" ]; then
        require_log_patterns_in_order "$log" "fault recovery probes" \
            '^  PASS  fault-recovery illegal_syscall[[:space:]]*$' \
            '^fault-event event_id=illegal-syscall severity=deny subject=self cause=unsupported-private-call action=return-EPERM authority_delta=none[[:space:]]*$' \
            '^  PASS  fault-recovery invalid_capability[[:space:]]*$' \
            '^fault-event event_id=invalid-capability severity=deny subject=self cause=malformed-cap action=return-EBADF authority_delta=none[[:space:]]*$' \
            '^  PASS  fault-recovery user_page_fault[[:space:]]*$' \
            '^fault-event event_id=user-page-fault severity=thread-fatal subject=self cause=--fault-sigsegv action=reported-signal authority_delta=none[[:space:]]*$' \
            '^  PASS  fault-recovery readonly_write_fault[[:space:]]*$' || return 1
        require_log_patterns "$log" "fault recovery readonly event" \
            '^fault-event event_id=user-page-fault severity=thread-fatal subject=self cause=--fault-mprotect-ro action=reported-signal authority_delta=none[[:space:]]*$' || return 1
        require_log_patterns_in_order "$log" "stack guard overflow" \
            '^  PASS  fault-recovery main_stack_overflow[[:space:]]*$' \
            '^fault-event event_id=user-page-fault severity=thread-fatal subject=self cause=--fault-main-stack-overflow action=reported-signal authority_delta=none[[:space:]]*$' \
            '^  PASS  fault-recovery worker_stack_overflow[[:space:]]*$' \
            '^fault-event event_id=user-page-fault severity=thread-fatal subject=self cause=--fault-worker-stack-overflow action=reported-signal authority_delta=none[[:space:]]*$' || return 1
        check_stack_guard_fault "$log" main || return 1
        check_stack_guard_fault "$log" worker || return 1
        # --fault-sigsegv stores to address 1: the report names that address,
        # not the signal number.
        require_log_patterns "$log" "fault address" \
            'user fault: pid=[0-9]+ tid=0 signo=11 code=1 fltno=11 addr=0000000000000001 ' || return 1
        # A CPU-limit kill (SIGXCPU, 30) is no memory fault: its report names no
        # address.
        require_log_patterns "$log" "cpu limit" \
            '^  PASS  fault-recovery cpu_limit[[:space:]]*$' \
            'user fault: pid=[0-9]+ tid=[0-9]+ signo=30 code=[0-9]+ fltno=0 addr=0000000000000000 ' || return 1
        require_log_patterns_in_order "$log" "fault recovery report floods" \
            '^  PASS  fault-recovery bad_syscall_enosys[[:space:]]*$' \
            '^fault-event event_id=illegal-syscall severity=deny subject=self cause=out-of-range-call action=return-ENOSYS authority_delta=none[[:space:]]*$' \
            '^  PASS  fault-recovery crash_loop[[:space:]]*$' || return 1
        check_fault_report_bound "$log" 'ecall: invalid syscall' $((100000 * ${LAPS:-1})) ||
            return 1
        # Five single faults above, then the crash loop's forty children, per lap.
        check_fault_report_bound "$log" 'user fault: ' $((45 * ${LAPS:-1})) || return 1
    fi

    if [ "$MODE" = "rcu-lookup-measure" ]; then
        require_log_patterns_in_order "$log" "RCU lookup measurements" \
            '^rcu-lookup-measure: measure-overhead samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: cap-attach-detach samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: msgsend-cap-roundtrip samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: msgsend-coid-roundtrip samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: connect-server-info-self samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: connect-server-info-pid samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: connect-flags-self samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: connect-flags-pid samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: sched-current-thread samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: sched-info-self samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: sched-info-pid samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: sched-pid-tid samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: sched-set-self samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: sched-set-pid-tid samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: sched-get-set-pid-tid samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: timer-info-pid samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: timer-info-self samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: clock-id-self samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: clock-id-pid-tid samples=1000 batch=64 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-join-post-store-self samples=1000 batch=1 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-stats label=thread-join-post-store-self calls=1000 rcu-wait-ns=[1-9][0-9]* pin-wait-ns=[1-9][0-9]* active-scan-ns=[1-9][0-9]* object-free-ns=[1-9][0-9]* object-free-heap=[0-9][0-9]* object-free-cache=[0-9][0-9]* rcu-waited=[0-9][0-9]* rcu-skipped=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-object-free-ns label=thread-join-post-store-self object-free-heap-ns=[0-9][0-9]* object-free-cache-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-object-free-cache label=thread-join-post-store-self clear-ns=[0-9][0-9]* link-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-pin label=thread-join-post-store-self pin-waited=[0-9][0-9]* pin-skipped=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-rcu-ns label=thread-join-post-store-self rcu-waited-ns=[0-9][0-9]* rcu-skipped-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-rcu-detail label=thread-join-post-store-self enroll-ns=[0-9][0-9]* scan-ns=[0-9][0-9]* post-scan-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-rcu-peers label=thread-join-post-store-self busy-peer-sum=[0-9][0-9]* busy-peer-max=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-rcu-busy label=thread-join-post-store-self thread=[0-9][0-9]* msg=[0-9][0-9]* sys=[0-9][0-9]* channel=[0-9][0-9]* connect=[0-9][0-9]* interrupt=[0-9][0-9]* sync=[0-9][0-9]* sched=[0-9][0-9]* time=[0-9][0-9]* idle=[0-9][0-9]* dispatch=[0-9][0-9]* timer=[0-9][0-9]* fault=[0-9][0-9]* priv=[0-9][0-9]* heartbeat=[0-9][0-9]* unstamped=[0-9][0-9]* other=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-rcu-priv label=thread-join-post-store-self system=[0-9][0-9]* vm=[0-9][0-9]* ipc=[0-9][0-9]* process=[0-9][0-9]* thread=[0-9][0-9]* pa=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-rcu-priv-pa label=thread-join-post-store-self alloc=[0-9][0-9]* free=[0-9][0-9]* zero=[0-9][0-9]* info=[0-9][0-9]* xlat=[0-9][0-9]* pq=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-claim label=thread-join-post-store-self active=[0-9][0-9]* reserved=[0-9][0-9]*[[:space:]]*$' \
	            '^rcu-lookup-measure: thread-destroy-join-wake label=thread-join-post-store-self count=[0-9][0-9]* ns=[0-9][0-9]*[[:space:]]*$' \
	            '^rcu-lookup-measure: thread-destroy-join-post-ready label=thread-join-post-store-self count=[0-9][0-9]* ns=[0-9][0-9]*[[:space:]]*$' \
	            '^rcu-lookup-measure: thread-destroy-post-ready-detail label=thread-join-post-store-self vector-ns=[0-9][0-9]* cpu-ns=[0-9][0-9]* name-ns=[0-9][0-9]* notify-ns=[0-9][0-9]*[[:space:]]*$' \
	            '^rcu-lookup-measure: thread-destroy-post-ready-residual label=thread-join-post-store-self named-ns=[0-9][0-9]* residual-ns=[0-9][0-9]* notify-ns=[0-9][0-9]*[[:space:]]*$' \
	            '^rcu-lookup-measure: thread-join-post-store-pid samples=1000 batch=1 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-stats label=thread-join-post-store-pid calls=1000 rcu-wait-ns=[1-9][0-9]* pin-wait-ns=[1-9][0-9]* active-scan-ns=[1-9][0-9]* object-free-ns=[1-9][0-9]* object-free-heap=[0-9][0-9]* object-free-cache=[0-9][0-9]* rcu-waited=[0-9][0-9]* rcu-skipped=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-object-free-ns label=thread-join-post-store-pid object-free-heap-ns=[0-9][0-9]* object-free-cache-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-object-free-cache label=thread-join-post-store-pid clear-ns=[0-9][0-9]* link-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-pin label=thread-join-post-store-pid pin-waited=[0-9][0-9]* pin-skipped=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-rcu-ns label=thread-join-post-store-pid rcu-waited-ns=[0-9][0-9]* rcu-skipped-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-rcu-detail label=thread-join-post-store-pid enroll-ns=[0-9][0-9]* scan-ns=[0-9][0-9]* post-scan-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-rcu-peers label=thread-join-post-store-pid busy-peer-sum=[0-9][0-9]* busy-peer-max=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-rcu-busy label=thread-join-post-store-pid thread=[0-9][0-9]* msg=[0-9][0-9]* sys=[0-9][0-9]* channel=[0-9][0-9]* connect=[0-9][0-9]* interrupt=[0-9][0-9]* sync=[0-9][0-9]* sched=[0-9][0-9]* time=[0-9][0-9]* idle=[0-9][0-9]* dispatch=[0-9][0-9]* timer=[0-9][0-9]* fault=[0-9][0-9]* priv=[0-9][0-9]* heartbeat=[0-9][0-9]* unstamped=[0-9][0-9]* other=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-rcu-priv label=thread-join-post-store-pid system=[0-9][0-9]* vm=[0-9][0-9]* ipc=[0-9][0-9]* process=[0-9][0-9]* thread=[0-9][0-9]* pa=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-rcu-priv-pa label=thread-join-post-store-pid alloc=[0-9][0-9]* free=[0-9][0-9]* zero=[0-9][0-9]* info=[0-9][0-9]* xlat=[0-9][0-9]* pq=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-destroy-claim label=thread-join-post-store-pid active=[0-9][0-9]* reserved=[0-9][0-9]*[[:space:]]*$' \
	            '^rcu-lookup-measure: thread-destroy-join-wake label=thread-join-post-store-pid count=[0-9][0-9]* ns=[0-9][0-9]*[[:space:]]*$' \
	            '^rcu-lookup-measure: thread-destroy-join-post-ready label=thread-join-post-store-pid count=[0-9][0-9]* ns=[0-9][0-9]*[[:space:]]*$' \
	            '^rcu-lookup-measure: thread-destroy-post-ready-detail label=thread-join-post-store-pid vector-ns=[0-9][0-9]* cpu-ns=[0-9][0-9]* name-ns=[0-9][0-9]* notify-ns=[0-9][0-9]*[[:space:]]*$' \
	            '^rcu-lookup-measure: thread-destroy-post-ready-residual label=thread-join-post-store-pid named-ns=[0-9][0-9]* residual-ns=[0-9][0-9]* notify-ns=[0-9][0-9]*[[:space:]]*$' \
	            '^rcu-lookup-measure: thread-create-return-self samples=1000 batch=1 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-create-return-pid samples=1000 batch=1 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-create-self samples=1000 batch=1 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-create-pid samples=1000 batch=1 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-create-join-self samples=1000 batch=1 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' \
            '^rcu-lookup-measure: thread-create-join-pid samples=1000 batch=1 min-ns=[0-9][0-9]* p50-ns=[0-9][0-9]* p99-ns=[0-9][0-9]* max-ns=[0-9][0-9]*[[:space:]]*$' || return 1
    fi

    if [ "$MODE" = "revoke-stress" ]; then
        require_log_patterns "$log" "endpoint revoke stress measurements" \
            '^revoke-stress: endpoint-detach samples=' \
            '^revoke-stress: unrelated-ipc samples=' || return 1
    fi

    if [ "$MODE" = "lock-debug" ]; then
        require_log_patterns "$log" "timed receive faults under lock ranks" \
            '^lock-rank-stress: timed receive fault from a send ok[[:space:]]*$' \
            '^lock-rank-stress: timed receive fault from a detach ok[[:space:]]*$' || return 1
    fi

    if [ "$MODE" = "smp-invariants" ]; then
        require_log_patterns_in_order "$log" "SMP invariant smoke" \
            '^lock-rank-stress: AB_workers=' \
            '^lock-rank-stress: malloc threads=4 .* held=0 ok[[:space:]]*$' \
            '^lock-rank-stress: timed receive fault from a send ok[[:space:]]*$' \
            '^lock-rank-stress: timed receive fault from a detach ok[[:space:]]*$' \
            '^rcu-lookup-measure: measure-overhead samples=100 ' \
            '^revoke-stress: PASS[[:space:]]*$' \
            '^preempt-latency: (PASS|AUDIT-REQUIRED) ' \
            '^ipc-contention: PASS ' || return 1
    fi

    local steal_rc=0
    if mode_has wake-probe; then
        check_preempt_latency "$log" "$steal_audit" || steal_rc=$?
        [ "$steal_rc" -ne 1 ] || return 1
    fi

    if [ "$MODE" = "lkl-netd-iommu-fail-closed" ]; then
        require_log_patterns_in_order "$log" "LKL IOMMU fail-closed handoff" \
            '^lkl: virtio-mmio IOMMU phandle=[1-9][0-9]* stream=42[[:space:]]*$' \
            '^lkl: system IOMMU MMIO @ 0x[0-9a-f]+ irq [1-9][0-9]* caps=0x[0-9a-f]+ ddtp=0x[0-9a-f]+ mode=[01] delegated[[:space:]]*$' \
            '^lkl: virtio-mmio IOMMU domain range 0 paddr=0x[0-9a-f]+ size=0x[0-9a-f]+[[:space:]]*$' \
            '^lkl: virtio-mmio IOMMU domain allowlist ranges=[1-9][0-9]* bytes=[1-9][0-9]*[[:space:]]*$' \
            '^lkl: virtio-mmio IOMMU domain programmed stream=42 allow=0x[0-9a-f]+ deny=0x[0-9a-f]+[[:space:]]*$' \
            '^lkl: virtio-mmio IOMMU domain cleared stream=42[[:space:]]*$' \
            '^lkl: virtio-mmio IOMMU domain enforcement unavailable[[:space:]]*$' || return 1
    fi

    if [ "$MODE" = "lkl-iommu-domain-preflight" ]; then
        require_log_patterns_in_order "$log" "LKL synthetic IOMMU domain preflight" \
            '^lkl-contain: virtio-net IOMMU metadata preserved[[:space:]]*$' \
            '^lkl-iommu-probe: Bare device context installed for DID 42[[:space:]]*$' \
            '^lkl-iommu-probe: translated IOVA 0x400000 resp=0x[0-9a-f]+ deny=0x[0-9a-f]+[[:space:]]*$' \
            '^lkl-iommu-probe: IOTINVAL.GVMA post-clear resp=0x[0-9a-f]+[[:space:]]*$' || return 1
    fi

    if [ "$MODE" = "tickless-idle" ]; then

        # Two conditions over the [tickless] lines emitted DURING the probe's
        # quiet phase (bounded by the window markers so a not-yet-active AP at
        # boot or an incidental low count at shutdown is ignored):
        #   1. No hart may take 500 or more STIMER interrupts in any report
        #      window. The periodic tick is CONFIG_TIMER_HZ (1000/s here) and a
        #      hart that fails to disarm spins far higher (about 4000/s was seen
        #      on the reference host before SIE_STIE masking), so a 500 ceiling catches both a
        #      lost tickless transition on any single hart and a spinning hart.
        #   2. At least one hart must drop below 100/s, proving the tick is truly
        #      gone and not merely reduced.
        # Checking every hart, not just the first quiet one, is deliberate: a
        # weaker one-hart check passed even while three harts spun at 4000/s.
        if ! awk '
            /tickless-idle: quiet window .* begins/ { win = 1 }
            /tickless-idle: quiet window done/      { win = 0 }
            win && match($0, /\[tickless\] cpu=[0-9]+ stimer=[0-9]+\/s/) {
                cnt = $0; sub(/.*stimer=/, "", cnt); sub(/\/s.*/, "", cnt)
                seen = 1
                if (cnt + 0 >= 500) spun = 1
                if (cnt + 0 < 100) low = 1
            }
            END { exit (seen && low && !spun) ? 0 : 1 }
        ' "$log"; then
            echo "  FAIL     ${MODE} a hart spun (>=500/s) or none went tickless"
            tail -n 160 "$log"
            return 1
        fi
    fi

    if [ "$MODE" = "irq-notify" ]; then
        require_log_patterns "$log" "IRQ attempt outcomes" \
            '^irq-notify: seed=[0-9]+ ' \
            '^irq-notify: outcomes ok=100 early=0 timeout=0 attempts=100 suppress_one=0[[:space:]]*$' \
            '^irq-notify: unmasked wakes chan=0/[0-9]+ ist=0/[0-9]+[[:space:]]*$' \
            '^irq-notify: PASS attach-flags undefined bits rejected[[:space:]]*$' \
            '^irq-notify: exclusive race ok_excl=[1-9][0-9]* ok_shared=[1-9][0-9]* busy=[0-9]+ other=0 violations=0[[:space:]]*$' \
            '^irq-notify: PASS exclusive attach enforced, sharing kept[[:space:]]*$' \
            '^irq-notify: PASS proc irqs list the event attachment[[:space:]]*$' \
            '^irq-notify: PASS attach limit 32 per level[[:space:]]*$' \
            '^irq-notify: PASS mask takes only the caller.s attachment[[:space:]]*$' \
            '^irq-notify: PASS hook vectors refused[[:space:]]*$' || return 1
    fi

    if [ "$MODE" = "trace-switch" ]; then
        require_log_patterns_in_order "$log" "kcall across a class change" \
            '^irq-latency: switched from KCALLEXIT to INT during nanosleep' \
            '^irq-latency: PASS ' || return 1
    fi
    if [ "$MODE" = "tracelogger-irq" ]; then
        local irq_run=(
            '^irq-latency: seed=[0-9]+ '
            '^irq-latency: outcomes ok=50 early=0 timeout=0 attempts=50[[:space:]]*$'
            '^irq-latency: rtc .* dispatches=(49|[5-9][0-9]|[1-9][0-9][0-9]+) '
        )
        require_log_patterns_in_order "$log" "kcall then two IRQ captures" \
            '^tracelogger: left THREAD enabled[[:space:]]*$' \
            '^tracelogger: PASS[[:space:]]*$' \
            '^irq-latency: trace classes cleared[[:space:]]*$' \
            '^tracelogger: left KCALLEXIT enabled[[:space:]]*$' \
            "${irq_run[@]}" \
            '^irq-latency: trace classes cleared[[:space:]]*$' \
            "${irq_run[@]}" \
            '^irq-latency: trace classes cleared[[:space:]]*$' || return 1
    fi

    if [ "$MODE" = "irq-notify-hold" ]; then
        require_log_patterns "$log" "held IRQ dispatches" \
            '^irq-notify: seed=[0-9]+ ' \
            '^irq-notify: outcomes ok=100 early=0 timeout=0 attempts=100 suppress_one=0[[:space:]]*$' \
            '^irq-notify: unmasked wakes chan=0/50 ist=0/50[[:space:]]*$' \
            '^irq-notify: hold-dispatch holds=5 released=5[[:space:]]*$' \
            '^irq-notify: PASS heir wake: ' \
            '^irq-notify: PASS claim racing the last detach ' \
            '^irq-notify: PASS claim racing a detach and attach ' \
            '^irq-notify: PASS interrupt class: ' \
            '^irq-notify: PASS take race: ' || return 1
    fi

    if [ "$MODE" = "irq-notify-suppress" ]; then

        # Exactly one timeout, and it is the suppressed attempt; the guest has
        # already checked the 1.0-1.1 s window and prints the elapsed time.
        require_log_patterns "$log" "suppressed IRQ attempt" \
            '^irq-notify: seed=[0-9]+ ' \
            '^irq-notify: suppress-one attempt=[0-9]+[[:space:]]*$' \
            'attempt path=(chan|ist) n=[0-9]+ .* outcome=timeout suppressed ' \
            '^irq-notify: outcomes ok=99 early=0 timeout=1 attempts=100 suppress_one=1[[:space:]]*$' \
            '^irq-notify: suppress-one timeout=1 elapsed_ns=1[01][0-9]{8} ' || return 1
    fi

    require_sync_log_oracle "$log" || return 1
    require_lkl_mode_oracle "$log" || return 1

    if [ "$steal_rc" -eq "$RC_INVALID_RUN" ]; then
        echo "  INVALID  ${MODE} run ${idx}: the host descheduled QEMU threads during wakes over the bound; not counted"
        return "$RC_INVALID_RUN"
    fi
    result="$(grep -E '=== Results:|RTMux .*: PASS|login:' "$log" | tail -n 1)"
    echo "  PASS     ${result:-$PASS_MARKER}"
    postprocess_trace_log "$log" || return 1
    # fdt-cpu-status inspects the log in the main loop, which removes it.
    if [ "$KEEP_LOGS" -eq 0 ] && [ "$MODE" != "fdt-cpu-status" ] &&
       { [ "$DIFFERENTIAL" -eq 0 ] || [ "$NET_LOG_DIFF" -eq 0 ]; }; then
        rm -f "$log" "${log}.steal-trace" "${log}.steal-sched" \
            "${log%.log}.nvme-trace" "${log%.log}.blkdebug"
    fi
}

if mode_has net-helpers; then
    "$PYTHON" -m http.server 8000 --bind 127.0.0.1 >/tmp/rtmux-lkl-http.log 2>&1 &
    http_pid=$!
    "$PYTHON" - <<'PY' >/tmp/rtmux-lkl-udp.log 2>&1 &
import socket

s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("127.0.0.1", 8001))
while True:
    data, addr = s.recvfrom(2048)
    s.sendto(b"udp:" + data, addr)
PY
    udp_pid=$!
    "$PYTHON" - <<'PY' >/tmp/rtmux-lkl-dns.log 2>&1 &
import socket

s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("127.0.0.1", 8002))
while True:
    data, addr = s.recvfrom(512)
    name_end = data.find(b"\x00", 12) + 1
    q = data[12:name_end + 4]
    answer = b"\xc0\x0c\x00\x01\x00\x01\x00\x00\x00\x3c\x00\x04\x0a\x00\x02\x02"
    resp = data[:2] + b"\x81\x80\x00\x01\x00\x01\x00\x00\x00\x00" + q + answer
    s.sendto(resp, addr)
PY
    dns_pid=$!
    sleep 1
    if ! kill -0 "$http_pid" 2>/dev/null; then
        echo "qemu-regress: failed to start HTTP helper on 127.0.0.1:8000" >&2
        cat /tmp/rtmux-lkl-http.log >&2
        exit 1
    fi
    if ! kill -0 "$udp_pid" 2>/dev/null; then
        echo "qemu-regress: failed to start UDP helper on 127.0.0.1:8001" >&2
        cat /tmp/rtmux-lkl-udp.log >&2
        exit 1
    fi
    if ! kill -0 "$dns_pid" 2>/dev/null; then
        echo "qemu-regress: failed to start DNS helper on 127.0.0.1:8002" >&2
        cat /tmp/rtmux-lkl-dns.log >&2
        exit 1
    fi
fi

# lkl-multi's cross-subsystem test (lkl-multi-test) fetches a fixed payload over
# TCP, so it needs a raw-TCP payload server the http.server helper does not
# provide. Serve exactly the 0..255 ramp the guest regenerates as its oracle.
# lkl-multi-stress runs the same test in a loop, so it needs the server too.
if mode_has payload-helper; then
    "$PYTHON" - <<'PY' >/tmp/rtmux-lkl-payload.log 2>&1 &
import socket

payload = bytes(i & 0xff for i in range(8192))
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("127.0.0.1", 8003))
s.listen(4)
while True:
    conn, _ = s.accept()
    conn.sendall(payload)
    conn.close()
PY
    payload_pid=$!
    sleep 1
    if ! kill -0 "$payload_pid" 2>/dev/null; then
        echo "qemu-regress: failed to start payload helper on 127.0.0.1:8003" >&2
        cat /tmp/rtmux-lkl-payload.log >&2
        exit 1
    fi
fi

# The poll peer of lkl-netd-poll: a TCP server per behaviour (see
# tests/userland/rt-latency/lkl-netd-poll-test.c and lkl-netd-block-test.c).
# 8004 is idle, 8005 sends "hello" a second after accept, 8006 resets after a
# second, 8007 closes after a second, 8008 sends "hello" after two seconds,
# 8009 after ten, and 8010 never reads. 8011 reads a stream's ID line, then the
# stream to its end, and records its length and whether a FIN or a reset ended
# it; 8012 reads an ID and sends that stream's record, waiting up to 30 s for
# it (lkl-netd-close-test.c). UDP 8013 sends each datagram back as it came,
# except "?max", which it answers with the length of the largest datagram it got
# since the last "?max" (lkl-netd-block-test.c).
if mode_has poll-helper; then
    "$PYTHON" - <<'PY' >/tmp/rtmux-lkl-poll.log 2>&1 &
import socket
import struct
import threading
import time

def peer(conn, delay, action):
    try:
        time.sleep(delay)
        if action == "send":
            conn.sendall(b"hello")
        elif action == "reset":
            conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                            struct.pack("ii", 1, 0))
            conn.close()
            return
        elif action == "fin":
            conn.close()
            return
        elif action == "sink":
            time.sleep(120)
            return
        conn.settimeout(60)
        while conn.recv(4096):
            pass
    except OSError:
        pass
    finally:
        conn.close()

records = {}
records_cv = threading.Condition()

# One byte at a time, so no stream byte after the line is taken.
def read_line(conn, deadline):
    line = b""
    conn.settimeout(max(deadline - time.monotonic(), 0.01))
    while not line.endswith(b"\n") and len(line) < 64:
        data = conn.recv(1)
        if not data:
            break
        line += data
    return line.decode(errors="replace").strip()

# The stream starts with its ID line; the record counts the bytes after it.
def count(conn, _delay, _action):
    deadline = time.monotonic() + 30
    sid, total, how = None, 0, "fin"
    try:
        sid = read_line(conn, deadline)
        while True:
            conn.settimeout(max(deadline - time.monotonic(), 0.01))
            data = conn.recv(65536)
            if not data:
                break
            total += len(data)
    except ConnectionResetError:
        how = "reset"
    except socket.timeout:
        how = "timeout"
    except OSError:
        how = "error"
    finally:
        conn.close()
    if sid:
        with records_cv:
            records[sid] = "%s %d %s\n" % (sid, total, how)
            records_cv.notify_all()

# The guest sends the stream's ID; the reply is that stream's record.
def report(conn, _delay, _action):
    deadline = time.monotonic() + 30
    try:
        sid = read_line(conn, deadline)
        with records_cv:
            records_cv.wait_for(lambda: sid in records,
                                timeout=max(deadline - time.monotonic(), 0))
            line = records.pop(sid, "%s none timeout\n" % sid)
        conn.sendall(line.encode())
    except OSError:
        pass
    finally:
        conn.close()

def listener(port):
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("127.0.0.1", port))
    s.listen(64)
    return s

def serve(s, delay, action):
    while True:
        conn, _ = s.accept()
        target = {"count": count, "report": report}.get(action, peer)
        threading.Thread(target=target, args=(conn, delay, action),
                         daemon=True).start()

# Bind every port here, so that one already taken ends the helper at once.
for port, delay, action in ((8004, 0, "idle"), (8005, 1, "send"),
                            (8006, 1, "reset"), (8007, 1, "fin"),
                            (8008, 2, "send"), (8009, 10, "send"),
                            (8010, 0, "sink"), (8011, 0, "count"),
                            (8012, 0, "report")):
    threading.Thread(target=serve, args=(listener(port), delay, action),
                     daemon=True).start()

def echo_udp(s):
    largest = 0
    while True:
        data, addr = s.recvfrom(65535)
        if data == b"?max":
            s.sendto(b"%d" % largest, addr)
            largest = 0
            continue
        largest = max(largest, len(data))
        s.sendto(data, addr)

u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
u.bind(("127.0.0.1", 8013))
threading.Thread(target=echo_udp, args=(u,), daemon=True).start()
while True:
    time.sleep(3600)
PY
    poll_pid=$!
    sleep 1
    if ! kill -0 "$poll_pid" 2>/dev/null; then
        echo "qemu-regress: failed to start poll helper on 127.0.0.1:8004-8013" >&2
        cat /tmp/rtmux-lkl-poll.log >&2
        exit 1
    fi
fi

# Rebuild the dedicated /usr image each run so it carries the just-built suite,
# not a stale cached copy. emu.sh regenerates it (with EMU_ROMFS_TESTS=1) when
# absent; the normal dev nvme.img is untouched. Derive the image dir exactly as
# emu.sh does (from BUILD_DIR) so a non-default OUT=/BUILD_DIR tree is honored.
if [ "$DISK_SUITE" -eq 1 ]; then
    disk_img_dir="${EMU_BUILD_DIR:-${BUILD_DIR:-$TOP_DIR/build}}/images"
    echo "  IMAGE    regenerating $disk_img_dir/nvme-tests.img with the suite on /usr"
    rm -f "$disk_img_dir/nvme-tests.img" \
          "$disk_img_dir/nvme-tests-pre.dat" \
          "$disk_img_dir/nvme-tests-p8.dat"
fi

# The differential oracle (opt-in) runs post-boot e2fsprogs checks for
# fs-producing modes, and a virtio-net log/stat oracle for lkl-netd-http.
if [ "$DIFFERENTIAL" -eq 1 ]; then
    case "$MODE" in
        lkl-netd-http) NET_LOG_DIFF=1 ;;
        *)
            mode_has fs-diff || {
                echo "qemu-regress: --differential has no oracle for mode '$MODE'" >&2
                exit 2
            }
            ;;
    esac
fi

i=1
INVALID_RUNS=0
FDT_CPU_BASE_OPTS="${EMU_QEMU_OPTS:-}"
while [ "$i" -le "$REPEAT" ]; do
    if [ "$MODE" = "boot-reserve" ]; then
        run_one "$i" $((1 << 32)) || exit 1

        for reserve_arg in -R512M -R17179869184G -R4K,17179869184G \
            -R1.5G -R08M -R4K,1.5M -RM --limit-ram=1.5G --limit-ram=M \
            --limit-ram=18446744073709551616; do
            (
                export EMU_MEM_MB=256 EMU_EXTRA_CMDLINE="$reserve_arg"
                IDLES_AT_LOGIN=0
                BAD_RE="$RTMUX_FATAL_RE|$RTMUX_SETUP_RE"
                BEGIN_MARKER="size suffix overflows physical address range"
                case "$reserve_arg" in
                    -R512M)
                        BEGIN_MARKER="reserve_ram: -R asks for 20000000 bytes, more than"
                        ;;
                    -R1.5G | -R08M | -R4K,1.5M | -RM)
                        BEGIN_MARKER="${reserve_arg#-}: expected size[,alignment]"
                        ;;
                    --limit-ram=18446744073709551616)
                        BEGIN_MARKER="size overflows physical address range"
                        ;;
                    --limit-ram=*)
                        # Without its dashes, which grep would take for an
                        # option.
                        BEGIN_MARKER="${reserve_arg#--}: expected a size"
                        ;;
                esac
                PASS_MARKER="=== END CRASH DUMP ==="
                PASS_GREP=-F
                FAIL_MARKER="Startup complete, entering kernel"
                run_one "$i$reserve_arg"
            ) || exit 1
        done

        # RAM that --limit-ram leaves out is still RAM in the asinfo, so that a
        # physical mapping of it is not taken for device space: 512 MiB from
        # 0x80000000 limited to 384 MiB must list [98000000..9fffffff] as ram.
        (
            export EMU_MEM_MB=512
            LIMIT_RAM_MB=384
            export EMU_EXTRA_CMDLINE="-T -vvv -Sasinfo -Sstrings --limit-ram=${LIMIT_RAM_MB}M"
            run_one "$i-limit-ram"
        ) || exit 1

        # Last: without dtc this leaves the mode, after the cases above ran.
        if [ -z "$FDT_RESV_DTB" ]; then
            FDT_RESV_DTB="$(mktemp /tmp/rtmux-boot-reserve.XXXXXX)"
            FDT_RESV_DTS="$(mktemp /tmp/rtmux-boot-reserve.XXXXXX)"
        fi
        # Every run: the split bank below reuses the files.
        build_patched_dtb "$FDT_RESV_DTB" "$FDT_RESV_DTS" patch_boot_reserve_dts ||
            fixture_unsupported "cannot build aligned reservation fixture"
        (
            export EMU_MEM_MB=256
            export EMU_QEMU_OPTS="${EMU_QEMU_OPTS:+$EMU_QEMU_OPTS }-dtb $FDT_RESV_DTB"
            export EMU_EXTRA_CMDLINE="-T -vvv -Sasinfo -Sstrings -R1048575,128M"
            run_one "$i-aligned" $((1 << 20)) 0x88000000
        ) || exit 1
        (
            build_patched_dtb "$FDT_RESV_DTB" "$FDT_RESV_DTS" patch_boot_split_dts ||
                fixture_unsupported "cannot build split bank fixture"
            export EMU_MEM_MB=256
            export EMU_QEMU_OPTS="${EMU_QEMU_OPTS:+$EMU_QEMU_OPTS }-dtb $FDT_RESV_DTB"
            export EMU_EXTRA_CMDLINE="-T"
            run_one "$i-split"
        ) || exit 1
        i=$((i + 1))
        continue
    fi
    if [ "$MODE" = "fdt-cpu-status" ]; then
        FDT_CPU_SEEN=
        for placement in first last; do
            setup_fdt_cpu_status_or_skip "$placement" "$FDT_CPU_BASE_OPTS"
            run_one "$i" || exit 1
            check_fdt_cpu_status "$LAST_LOG" "status-$placement" || exit 1
            [ "$KEEP_LOGS" -eq 1 ] || rm -f "$LAST_LOG"
        done
        i=$((i + 1))
        continue
    fi
    run_rc=0
    run_one "$i" || run_rc=$?
    if [ "$run_rc" -eq "$RC_INVALID_RUN" ]; then
        # A run the host was too loaded to judge is repeated, and its log kept
        # beside the others. More invalid runs than requested ones means this
        # host cannot measure wake latency at all.
        INVALID_RUNS=$((INVALID_RUNS + 1))
        if [ "$KEEP_LOGS" -eq 1 ]; then
            invalid_log="${LAST_LOG%.log}-invalid${INVALID_RUNS}.log"
            for suffix in "" .steal-trace .steal-sched; do
                [ ! -e "${LAST_LOG}${suffix}" ] ||
                    mv "${LAST_LOG}${suffix}" "${invalid_log}${suffix}"
            done
        else
            rm -f "$LAST_LOG" "${LAST_LOG}.steal-trace" "${LAST_LOG}.steal-sched"
        fi
        if [ "$INVALID_RUNS" -gt "$REPEAT" ]; then
            echo "  FAIL     ${MODE}: ${INVALID_RUNS} invalid runs for $((i - 1)) valid ones; the host is too loaded to measure wake latency"
            exit 1
        fi
        continue
    fi
    [ "$run_rc" -eq 0 ] || exit 1
    if [ "$DIFFERENTIAL" -eq 1 ]; then
        if [ "$NET_LOG_DIFF" -eq 1 ]; then
            differential_net_check || exit 1
            [ "$KEEP_LOGS" -eq 1 ] || rm -f "$LAST_LOG"
        elif [ "$MODE" = "shutdown-sync" ] ||
             [ "$MODE" = "shutdown-sync-negative" ] ||
             [ "$MODE" = "shutdown-sync-ignore" ]; then
            differential_sync_check || exit 1
        else
            differential_fs_check || exit 1
        fi
    fi
    i=$((i + 1))
done
if [ "$INVALID_RUNS" -gt 0 ]; then
    echo "  NOTE     ${MODE}: ${REPEAT} valid runs passed, ${INVALID_RUNS} invalid runs were repeated"
fi
