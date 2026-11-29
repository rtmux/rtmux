#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# fu740-crash-storm.sh: the crash storm on a HiFive Unmatched. Runs the QEMU
# crash-storm mode as a preflight, then the supplied board command, and judges
# the board's log with scripts/crash-storm-check.sh, the verdict the QEMU mode
# uses.
set -eu

log=build/fu740-logs/crash-storm.log
runner=${FU740_RUNNER:-}
skip_preflight=0
timeout=3600
iterations=5000

usage()
{
    cat <<'EOF'
usage: scripts/fu740-crash-storm.sh [--log path] [--runner command]
                                    [--iterations count] [--skip-preflight]
                                    [--timeout seconds]

Runs the QEMU crash-storm preflight, then the supplied FU740 board command. The
command must boot rtmux.run=crash-storm rtmux.crash_iterations=<count> and
stream the RTMux serial log to stdout, which must include:
  crash-storm-board: ... FU740 ...
EOF
}

need_arg()
{
    if [ "$#" -lt 2 ] || [ "${2#--}" != "$2" ]; then
        echo "fu740-crash-storm: $1 requires an argument" >&2
        usage >&2
        exit 2
    fi
}

need_uint()
{
    case "$2" in
        ''|*[!0-9]*|0)
            echo "fu740-crash-storm: $1 must be a positive integer" >&2
            exit 2
            ;;
    esac
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --log) need_arg "$@"; log=$2; shift 2 ;;
        --runner) need_arg "$@"; runner=$2; shift 2 ;;
        --iterations) need_arg "$@"; iterations=$2; shift 2 ;;
        --skip-preflight) skip_preflight=1; shift ;;
        --timeout) need_arg "$@"; timeout=$2; shift 2 ;;
        --help|-h) usage; exit 0 ;;
        *)
            echo "fu740-crash-storm: unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done
need_uint --timeout "$timeout"
need_uint --iterations "$iterations"

if [ "$skip_preflight" -eq 0 ]; then
    scripts/qemu-regress.sh --mode crash-storm --crash-iterations "$iterations" \
        --timeout "$timeout"
fi
if [ -z "$runner" ]; then
    echo "fu740-crash-storm: set FU740_RUNNER or pass --runner" >&2
    exit 2
fi

mkdir -p "$(dirname "$log")"
echo "fu740-crash-storm: running FU740 crash storm ($iterations children)"
echo "fu740-crash-storm: log $log"
set +e
if command -v timeout >/dev/null 2>&1; then
    timeout "$timeout" sh -c "$runner" >"$log" 2>&1
elif command -v gtimeout >/dev/null 2>&1; then
    gtimeout "$timeout" sh -c "$runner" >"$log" 2>&1
else
    sh -c "$runner" >"$log" 2>&1
fi
rc=$?
set -e
cat "$log"
if [ "$rc" -ne 0 ]; then
    echo "fu740-crash-storm: board runner failed with status $rc" >&2
    exit "$rc"
fi

grep -Eq 'crash-storm-board: .*FU740' "$log" || {
    echo "fu740-crash-storm: missing FU740 board metadata" >&2
    exit 1
}
grep -q 'RTMux crash-storm: PASS' "$log" || {
    echo "fu740-crash-storm: missing crash-storm PASS marker" >&2
    exit 1
}
scripts/crash-storm-check.sh "$log" "$iterations"
echo "fu740-crash-storm: PASS"
