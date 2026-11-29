# RT budget negative fixture

Consumed only by `scripts/rt-budgets-check.py --expect-fail --expect-error`:
an ordinary (ns) block that carries a `-count` field, which only a
`unit: count` block takes.

```rt-budget
class: interrupt-to-ist dispatch
command: c
config-hash: sha256:abc
target: t
platform: qemu-only PB-TIMER-RDTIME
opensbi: o
kernel-git-sha: s
samples: 1
max-ns: 10
p99-ns: 5
budget-ns: 20
max-count: 999
histogram-artifact: x
```
