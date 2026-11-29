# RT budget negative fixture

Consumed only by `scripts/rt-budgets-check.py --expect-fail --expect-error`.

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
max-count: 65
p99-count: 64
budget-count: 64
histogram-artifact: x
```
