# RT budget negative fixture

Consumed only by `scripts/rt-budgets-check.py --expect-fail --expect-error`:
conditions for a `unit: count` block that carry a worst case in ns, which the
count block does not measure.

```rt-budget
class: malloc backing requests
unit: count
command: c
config-hash: sha256:abc
target: t
platform: qemu-only PB-TLB-SFENCE
opensbi: o
kernel-git-sha: s
samples: 1
max-count: 3
p99-count: 2
budget-count: 64
histogram-artifact: x
```

```rt-conditions
class: malloc backing requests
board: b
harts: 4
load: l
duration: 1 period of 1 ns
method: m
instrumentation: none
max-count: 3
max-ns: 999
```
