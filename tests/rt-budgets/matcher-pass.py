"""Verify one matcher fixture run and report nearest-rank timings."""

import argparse
import re
from pathlib import Path


def summarize(log):
    # Kernel records may have a bracketed prefix. Ignore unrelated serial
    # output, including the initramfs listing for bin/matcher-pass.
    records = re.findall(
        r"^(?:\[[^\]\n]*\] )?matcher-pass: (.*)$",
        log.read_text(errors="replace"),
        re.MULTILINE,
    )
    begin = re.fullmatch(r"begin pid=(\d+) chid=(\d+)", records[0]) if records else None
    if not begin:
        raise SystemExit("expected matcher-pass begin")
    if records[-1] != "rounds=32 PASS":
        raise SystemExit("expected 32 completed timeout rounds")

    pid, chid = begin.groups()
    sample = re.compile(
        rf"pid={pid} chid={chid} recv=64 info=32 send=64 stop_ticks=(\d+) hz=(\d+)"
    )
    ticks = []
    rates = set()
    for record in records[1:-1]:
        match = sample.fullmatch(record)
        if not match:
            raise SystemExit(f"unexpected matcher-pass record: {record}")
        elapsed, hz = map(int, match.groups())
        if elapsed == 0:
            raise SystemExit("expected a positive tick count")
        ticks.append(elapsed)
        rates.add(hz)

    if len(ticks) != 32:
        raise SystemExit(f"expected 32 positive qualified samples, got {len(ticks)}")
    if len(rates) != 1 or 0 in rates:
        raise SystemExit("expected one positive timebase")
    hz = rates.pop()
    ns = sorted(t * 10**9 // hz for t in ticks)
    # With 32 observations, nearest-rank p50 and p99 are ranks 16 and 32.
    print(f"pid={pid} chid={chid} receivers=64 with_info=32 senders=64 samples=32 hz={hz}")
    print("ticks_in_order=" + ",".join(map(str, ticks)))
    print(f"min_ns={ns[0]} p50_ns={ns[15]} p99_ns={ns[-1]} max_ns={ns[-1]}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path, help="guest serial log or archived fixture records")
    summarize(parser.parse_args().log)
