# RT budget negative fixture

Consumed only by `scripts/rt-budgets-check.py --expect-fail --expect-error`: the
table header is written `|Class|`, and the
second row has neither a `gated:` nor an `observation-only:` label. A header
with other spacing must be checked all the same.

|Class| Initial budget | Measurement owner | Platform | Gate |
| --- | --- | --- | --- | --- |
| Timer expiry error | under 250 us | timer-jitter test | qemu-only PB-TIMER-RDTIME | observation-only: wall-clock on shared TCG |
| Mutex uncontended lock/unlock | measured | mutex-uncontended | qemu-only PB-TIMER-RDTIME | measured, TCG-dependent |
