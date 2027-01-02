#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Judge a board's syscall-testing run against its board test list.
# See "Board test list" in docs/building.md.
set -eu

# Seconds to wait for the suite's marker, including the power-cycle wait,
# or after sending the --send line.
timeout=600

usage()
{
    [ "${1:-2}" = 0 ] || exec >&2
    cat <<EOF
usage: $0 [--timeout <seconds>] [--send <line>] duo|k3 <tty>

  --timeout   seconds to wait for the end of the suite (default: $timeout)
  --send      a line to send once the port is open, such as the final U-Boot
              command on the K3 (see "Board check" in docs/spacemit-k3.md)
  <tty>       device node of the board's UART adapter, such as /dev/ttyUSB0

Start it first, then power-cycle the board, or give the board's last boot
command with --send. With <b> for the board, reads
build/board/<b>/qemu-tests.txt and docs/board-<b>-exclusions.md, writes
build/board/<b>/check.log and build/board/<b>/summary.txt.

Exit status: 0 no listed case failed, 1 a listed case failed, 2 no verdict.
EOF
    exit "${1:-2}"
}

board=
tty=
send=
bad=
while [ $# -gt 0 ]; do
    case $1 in
    --timeout)
        if [ $# -ge 2 ]; then timeout=$2; shift 2
        else bad=1; shift
        fi
        ;;
    --send)
        # An empty line would be no --send at all, one that starts with - is
        # likely the next option, and a control character would end the line
        # early (CR, LF) or act on U-Boot's line editing (^C, ESC): refuse
        # them, and take the value off too, so that a refused -h is not then
        # read as a request for help.
        case ${2-} in
        '' | -* | *[[:cntrl:]]*) bad=1; shift; [ $# -gt 0 ] && shift ;;
        *) send=$2; shift 2 ;;
        esac
        ;;
    -h | --help) usage 0 ;;
    -*) bad=1; shift ;;
    *)
        if [ -z "$board" ]; then board=$1
        elif [ -z "$tty" ]; then tty=$1
        else bad=1
        fi
        shift
        ;;
    esac
done

case $board in
duo | k3) baud=115200 ;;
*) usage ;;
esac

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
case $tty in '' | /*) ;; *) tty=$PWD/$tty ;; esac
# A bare name like python3.12 still goes through PATH.
case ${PYTHON-} in '' | /*) ;; */*) PYTHON=$PWD/$PYTHON ;; esac
cd "$root"

# Before the checks below: their exit 2 must not leave the last run's verdict.
rm -f "build/board/$board/summary.txt" 2>/dev/null || :
[ -z "$bad" ] && [ -n "$tty" ] || usage
case $timeout in '' | *[!0-9]* | 0*) usage ;; esac

command -v "${PYTHON:-python3}" >/dev/null ||
    { echo "board-check: no verdict: ${PYTHON:-python3} not found" >&2; exit 2; }
exec "${PYTHON:-python3}" - "$board" "$tty" "$baud" "$timeout" "$send" <<'EOF'
import collections
import fcntl
import itertools
import math
import os
import pathlib
import re
import select
import sys
import termios
import time

BEGIN = re.compile(rb"(?m)^RTMux syscall-testing: BEGIN\r*\n")
MARKER = re.compile(rb"(?m)^RTMux syscall-testing: (PASS|FAIL)\r*\n")
# From run_laps() and run_mode_laps(); not at ^, as other output may lead the line.
LAP = re.compile(rb"lap=\d+ BEGIN\b|laps=\d+ cumulative_failures=")
COLUMNS = ["case", "reason", "failing output", "PB-ID"]

board, tty = sys.argv[1:3]
baud, timeout = map(int, sys.argv[3:5])
send = sys.argv[5]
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


def read_exclusions(listed):
    """How many rows the exclusions file has for each case."""
    rows = collections.Counter()
    if not exclusions.exists():
        return rows
    in_table = False
    for n, line in enumerate(lines(exclusions.read_bytes()), 1):
        if not line.startswith("|"):
            in_table = False
            continue
        parts = re.split(r"(?<!\\)\|", line)[1:]
        # GFM allows a row without its trailing pipe.
        if parts and not parts[-1].strip():
            parts.pop()
        cells = [c.strip().replace(r"\|", "|") for c in parts]
        if cells == COLUMNS:
            in_table = True
        elif in_table and not (cells and all(re.fullmatch(":?-+:?", c) for c in cells)):
            if len(cells) != len(COLUMNS) or not all(cells):
                die(f"{exclusions}:{n}: needs {len(COLUMNS)} filled cells")
            case = re.sub(r"^`(.*)`$", r"\1", cells[0]).rstrip()
            rows[case] += 1
            if not listed[case]:
                die(f"{exclusions}:{n}: `{case}` is not in {tests}")
            if rows[case] > listed[case]:
                die(f"{exclusions}:{n}: more rows for `{case}` than {tests} has lines")
        elif not in_table and rows:
            die(f"{exclusions}:{n}: row outside the table (a blank line ends a Markdown table)")
    if not rows:
        die(f"{exclusions}: no rows under '| {' | '.join(COLUMNS)} |'")
    return rows


def open_console():
    try:
        # Read-only without --send, so a plain run cannot write to the board.
        mode = os.O_RDWR if send else os.O_RDONLY
        fd = os.open(tty, mode | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            die(f"{tty}: another program has the port locked; close it first")
        # Only now: TIOCEXCL marks the tty, so a refused run would leave it set.
        fcntl.ioctl(fd, termios.TIOCEXCL)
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
    except (OSError, termios.error) as e:
        die(f"{tty}: {e.args[-1] if isinstance(e, termios.error) else e.strerror}")
    return fd


def capture(fd):
    """Log the console up to the marker; return the log and the marker."""
    data = bytearray()
    with open(check_log, "wb", buffering=0) as log:
        print(f"board-check: listening on {tty} at {baud} baud for up to {timeout} s; "
              + ("sending the boot command" if send else "power-cycle the board now"),
              flush=True)
        print(f"board-check: console log in {check_log}", flush=True)
        if send:
            # The port is non-blocking, so a write may take only part. The
            # send has its own bound, and the run's starts after it.
            line = os.fsencode(send) + b"\r"
            send_secs = 10
            send_by = time.monotonic() + send_secs
            try:
                while line and time.monotonic() < send_by:
                    try:
                        line = line[os.write(fd, line):]
                    except BlockingIOError:
                        select.select([], [fd], [], 1)
            except OSError as e:
                die(f"{tty}: cannot send the boot command: {e.strerror}")
            if line:
                die(f"{tty}: the boot command was not sent in {send_secs} s")
        deadline = time.monotonic() + timeout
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


def listed_cases(text, names, sep):
    """The cases a "<name><sep><detail>" line may be of, longest first, or
    [None]. Both parts may contain sep, so more than one name may fit."""
    ends = [m.start() for m in re.finditer(re.escape(sep), text + " ")]
    prefixes = dict.fromkeys(text[:end].rstrip() for end in reversed(ends))
    return [p for p in prefixes if p in names] or [None]


def judge(run, listed, names, excluded):
    """judge_as() with each FAIL line on the longest name that fits, if no
    other fit changes the verdict."""
    passed = collections.Counter()
    fails = []
    noted = collections.defaultdict(list)
    for line in lines(run):
        if line.startswith("  PASS  "):
            passed[line[8:]] += 1
        elif line.startswith("  FAIL  "):
            fails.append((line, listed_cases(line[8:], listed, ": ")))
        elif line.startswith(("  SKIP  ", "  GAP   ")):
            noted[listed_cases(line[8:], listed, " (")[0]].append(line)

    ambiguous = [(line, cases) for line, cases in fails if len(cases) > 1]
    if math.prod(len(cases) for _, cases in ambiguous) > 4096:
        die(f"{len(ambiguous)} FAIL lines fit more than one listed name, too many to try "
            f"every fit; see {check_log}")

    verdicts = set()
    unused = None
    for pick in itertools.product(*(cases for _, cases in fails)):
        results, _, left = judge_as(fails, pick, passed, listed, names, excluded)
        verdicts.add(any(outcome == "FAIL" for _, outcome in results))
        # A row is reported unused only if no choice would use it.
        unused = left if unused is None else unused & left
    if len(verdicts) > 1:
        die("the verdict depends on which listed name these FAIL lines are of: "
            + "; ".join(f"`{line.strip()}` ({' or '.join(cases)})" for line, cases in ambiguous))
    for line, cases in ambiguous:
        print(f"board-check: `{line.strip()}` may be of {' or '.join(cases)}; "
              f"counted for {cases[0]}")
    results, failed, _ = judge_as(fails, [c[0] for _, c in fails], passed, listed, names,
                                  excluded)
    return results, failed, noted, unused


def judge_as(fails, pick, passed, listed, names, excluded):
    """The outcome of each listed case, by count: names repeat, with FAIL line
    i of case pick[i]. A FAIL line always costs its case one PASS, however many
    PASS lines there are."""
    failed = collections.defaultdict(list)
    for (line, _), case in zip(fails, pick):
        failed[case].append(line)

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
    return results, failed, excluded


def main():
    summary.unlink(missing_ok=True)
    names = read_tests()
    listed = collections.Counter(names)
    excluded = read_exclusions(listed)
    fd = open_console()
    log, marker = capture(fd)

    _, *runs = BEGIN.split(log[:marker.start()])
    if not runs:
        die(("the end of the suite came without its start; check that the boot command "
             "started it" if send else
             "the suite was already running; start this before the power cycle")
            + f"; see {check_log}")
    if len(runs) > 1:
        die(f"the suite started {len(runs)} times, so the board rebooted during it; "
            f"see {check_log}")
    if LAP.search(runs[0]):
        die(f"rtmux.laps is set, but {tests} is for one lap; see {check_log}")

    results, failed, noted, unused = judge(runs[0], listed, names, excluded)
    count = collections.Counter(outcome for _, outcome in results)
    total = (f"total {len(results)} pass {count['PASS']} fail {count['FAIL']} "
             f"excluded {count['EXCLUDED']}")
    for name in dict.fromkeys(n for n, o in results if o == "FAIL"):
        print(f"FAIL: {name}")
        for line in failed[name] + noted[name] or [
                "  (too few PASS lines, no FAIL line; other console output may have split "
                f"the line, see {check_log})"]:
            print(line)
    if failed[None]:
        print("board-check: failed but not in the list, so not counted:")
        print("\n".join(failed[None]))
    for name in unused.elements():
        print(f"board-check: {name} passed, so one of its rows in {exclusions} is unused")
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
