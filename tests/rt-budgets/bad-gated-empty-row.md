# RT budget negative fixture

Consumed only by `scripts/rt-budgets-check.py --expect-fail --expect-error`: the
row is labelled gated, but the block it names has an empty `gate-row`.

| Class | Initial budget | Measurement owner | Platform | Gate |
| --- | --- | --- | --- | --- |
| Null kernel call instruction count | exact | icount gate | qemu-only PB-TIMER-RDTIME | gated: Null kernel call instruction count |

```rt-budget
class: Null kernel call instruction count
unit: count
gate-row:
command: c
config-hash: sha256:abc
target: t
platform: qemu-only PB-TIMER-RDTIME
opensbi: o
kernel-git-sha: s
samples: 10
max-count: 5
p99-count: 5
budget-count: 5
histogram-artifact: x
```
