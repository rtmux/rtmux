#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Judge a board's syscall-testing run against its board test list.
# See "Board test list" in docs/building.md.
set -eu

# Seconds to wait for the suite's marker, power cycle included.
timeout=600

usage()
{
    [ "${1:-2}" = 0 ] || exec >&2
    cat <<EOF
usage: $0 [--timeout <seconds>] duo|k3 <tty>

  --timeout   seconds to wait for the end of the suite (default: $timeout)
  <tty>       device node of the board's UART adapter, such as /dev/ttyUSB0

Start it first, then power-cycle the board. With <b> for the board, reads
build/board/<b>/qemu-tests.txt and docs/board-<b>-exclusions.md, writes
build/board/<b>/check.log and build/board/<b>/summary.txt.

Exit status: 0 no listed case failed, 1 a listed case failed, 2 no verdict.
EOF
    exit "${1:-2}"
}

board=
tty=
while [ $# -gt 0 ]; do
    case $1 in
    --timeout) [ $# -ge 2 ] || usage; timeout=$2; shift 2 ;;
    -h | --help) usage 0 ;;
    -*) usage ;;
    *)
        if [ -z "$board" ]; then board=$1
        elif [ -z "$tty" ]; then tty=$1
        else usage
        fi
        shift
        ;;
    esac
done
[ -n "$tty" ] || usage
case $timeout in '' | *[!0-9]* | 0) usage ;; esac

case $board in
duo) baud=115200 ;;
k3) baud=115200 ;; # the console row of docs/spacemit-k3.md
*) usage ;;
esac

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"

exec "${PYTHON:-python3}" - "$board" "$tty" "$baud" "$timeout" <<'EOF'
import collections
import fcntl
import os
import pathlib
import re
import select
import sys
import termios
import time

BEGIN = re.compile(rb"(?m)^RTMux syscall-testing: BEGIN\r*\n")
MARKER = re.compile(rb"(?m)^RTMux syscall-testing: (PASS|FAIL)\r*\n")
COLUMNS = ["case", "reason", "failing output", "PB-ID"]

board, tty = sys.argv[1:3]
baud, timeout = map(int, sys.argv[3:])
out = pathlib.Path("build/board", board)
tests = out / "qemu-tests.txt"
exclusions = pathlib.Path(f"docs/board-{board}-exclusions.md")
check_log = out / "check.log"
summary = out / "summary.txt"


def die(msg):
    try:
        summary.unlink(missing_ok=True)
    except OSError:
        pass
    print(f"board-check: no verdict: {msg}", file=sys.stderr)
    # Else a broken stdout, as under "| head", fails the flush at exit: status 120.
    sys.stdout = None
    sys.exit(2)


def lines(data):
    """Lines without control characters: "\\r" ends them, and the tcflow case
    sends ^S^Q in front of its PASS line."""
    text = data.decode(errors="replace")
    return [re.sub(r"[\x00-\x1f\x7f]", "", line).rstrip() for line in text.split("\n")]


def read_tests():
    try:
        header, *names = lines(tests.read_bytes())
    except OSError as e:
        die(f"{tests}: {e.strerror}")
    names = [name for name in names if name]
    if not header.startswith("#") or not names:
        die(f"{tests}: needs a '#' header line and at least one case")
    return names


def read_exclusions():
    """How many rows the exclusions file has for each case."""
    rows = collections.Counter()
    if not exclusions.exists():
        return rows
    in_table = False
    for n, line in enumerate(lines(exclusions.read_bytes()), 1):
        if not line.startswith("|"):
            in_table = False
            continue
        cells = [c.strip().replace(r"\|", "|") for c in re.split(r"(?<!\\)\|", line)[1:-1]]
        if cells == COLUMNS:
            in_table = True
        elif in_table and not all(re.fullmatch(":?-+:?", c) for c in cells):
            if len(cells) != len(COLUMNS) or not all(cells):
                die(f"{exclusions}:{n}: needs {len(COLUMNS)} filled cells")
            rows[re.sub(r"^`(.*)`$", r"\1", cells[0]).rstrip()] += 1
    if not rows:
        die(f"{exclusions}: no rows under '| {' | '.join(COLUMNS)} |'")
    return rows


def open_console():
    try:
        fd = os.open(tty, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
        speed = getattr(termios, f"B{baud}")
        attr = termios.tcgetattr(fd)
        attr[0] = attr[1] = attr[3] = 0
        attr[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        attr[4] = attr[5] = speed
        attr[6][termios.VMIN] = 1
        attr[6][termios.VTIME] = 0
        termios.tcsetattr(fd, termios.TCSANOW, attr)
        if termios.tcgetattr(fd)[4:6] != [speed, speed]:
            die(f"{tty}: does not run at {baud} baud")
        termios.tcflush(fd, termios.TCIFLUSH)
        # A second reader would take part of the output.
        fcntl.ioctl(fd, termios.TIOCEXCL)
    except (OSError, termios.error) as e:
        die(f"{tty}: {e.args[-1] if isinstance(e, termios.error) else e.strerror}")
    return fd


def capture(fd):
    """Log the console up to the marker; return the log and the marker."""
    data = bytearray()
    deadline = time.monotonic() + timeout
    with open(check_log, "wb", buffering=0) as log:
        print(f"board-check: listening on {tty} at {baud} baud for up to {timeout} s; "
              f"power-cycle the board now", flush=True)
        print(f"board-check: console log in {check_log}", flush=True)
        while (left := deadline - time.monotonic()) > 0:
            if not select.select([fd], [], [], left)[0]:
                break
            try:
                chunk = os.read(fd, 65536)
            except BlockingIOError:
                continue
            except OSError as e:
                die(f"{tty}: {e.strerror}; see {check_log}")
            if not chunk:
                die(f"{tty}: the device is gone; see {check_log}")
            log.write(chunk)
            seen = max(0, len(data) - 64)
            data += chunk
            if marker := MARKER.search(data, seen):
                return bytes(data), marker
    die(f"no end of syscall-testing within {timeout} s; see {check_log}")


def failed_case(text, names):
    """The case of a "<name>: <detail>" line. Both parts may contain ": ", so
    take the longest listed name."""
    ends = [m.start() for m in re.finditer(": ", text + " ")]
    prefixes = [text[:end].rstrip() for end in ends]
    return next((p for p in reversed(prefixes) if p in names), None)


def judge(run, names, excluded):
    """The outcome of each listed case, by count: names repeat. A FAIL line
    always costs its case one PASS, however many PASS lines there are."""
    listed = collections.Counter(names)
    passed = collections.Counter()
    failed = collections.defaultdict(list)
    for line in lines(run):
        if line.startswith("  PASS  "):
            passed[line[8:]] += 1
        elif line.startswith("  FAIL  "):
            failed[failed_case(line[8:], listed)].append(line)

    left = {n: min(passed[n], listed[n] - len(failed[n])) for n in listed}
    # A surplus FAIL line takes an exclusion row, so that each row still turns
    # only one FAIL into EXCLUDED.
    excluded = collections.Counter(
        {n: c - max(0, len(failed[n]) - listed[n]) for n, c in excluded.items()})
    results = []
    for name in names:
        if left[name] > 0:
            left[name] -= 1
            results.append((name, "PASS"))
        elif excluded[name] > 0:
            excluded[name] -= 1
            results.append((name, "EXCLUDED"))
        else:
            results.append((name, "FAIL"))
    return results, failed


def main():
    summary.unlink(missing_ok=True)
    names = read_tests()
    excluded = read_exclusions()
    fd = open_console()
    log, marker = capture(fd)

    _, *runs = BEGIN.split(log[:marker.start()])
    if not runs:
        die(f"the suite was already running; start this before the power cycle; see {check_log}")
    if len(runs) > 1:
        die(f"the suite started {len(runs)} times, so the board rebooted during it; "
            f"see {check_log}")

    results, failed = judge(runs[0], names, excluded)
    count = collections.Counter(outcome for _, outcome in results)
    total = (f"total {len(results)} pass {count['PASS']} fail {count['FAIL']} "
             f"excluded {count['EXCLUDED']}")
    for name in dict.fromkeys(n for n, o in results if o == "FAIL"):
        print(f"FAIL: {name}")
        for line in failed[name] or [
                "  (too few PASS lines, no FAIL line; other console output may have split "
                f"the line, see {check_log})"]:
            print(line)
    if failed[None]:
        print("board-check: failed but not in the list, so not counted:")
        print("\n".join(failed[None]))
    print(f"board-check: the suite's own verdict: {marker[1].decode()}")
    print(f"board-check: {total}; see {summary}")
    sys.stdout.flush()
    summary.write_text("".join(f"{n} {o}\n" for n, o in results) + total + "\n", encoding="utf-8")
    return 1 if count["FAIL"] else 0


try:
    sys.exit(main())
except KeyboardInterrupt:
    die("interrupted")
except Exception as e:  # Python would exit 1, which means a failed case here.
    die(f"{type(e).__name__}: {e}")
EOF
