# RT budget negative fixture

Consumed only by `scripts/rt-budgets-check.py --expect-fail --expect-error`:
conditions that state a budget the rt-budget block does not carry.

```rt-budget
class: periodic task lateness under abuse
command: c
config-hash: sha256:abc
target: t
platform: qemu-only PB-TIMER-RDTIME
opensbi: o
kernel-git-sha: s
samples: 1
max-ns: 2
p99-ns: 1
histogram-artifact: x
```

```rt-conditions
class: periodic task lateness under abuse
board: b
harts: 4
load: l
duration: 1 period of 1 ns
method: m
instrumentation: none
max-ns: 2
budget-ns: 5
```
