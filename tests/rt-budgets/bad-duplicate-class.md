# RT budget negative fixture

Consumed only by `scripts/rt-budgets-check.py --expect-fail --expect-error`:
two rt-budget blocks of one class, which an rt-conditions block could not tell
apart.

```rt-budget
class: periodic task lateness at rest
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

```rt-budget
class: periodic task lateness at rest
command: c
config-hash: sha256:abc
target: t
platform: qemu-only PB-TIMER-RDTIME
opensbi: o
kernel-git-sha: s
samples: 1
max-ns: 1
p99-ns: 1
histogram-artifact: x
```
