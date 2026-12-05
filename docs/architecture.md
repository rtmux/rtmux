# RTMux Architecture

RTMux is a 64-bit RISC-V microkernel. The design rule is that the S-mode kernel
keeps only what must be privileged, and everything else is an ordinary user-mode
process that talks to its clients over synchronous IPC. A filesystem bug is
therefore in `userland/romfs/`, not in the kernel. The strategic rationale is in
[manifesto.md](manifesto.md); this page is the structural map.

## Privilege split

```mermaid
flowchart TD
    subgraph U["User mode (U-mode)"]
        P["Programs<br/>toolbox, tests"]
        R["Roottask<br/>process, memory, namespace"]
        S["Native servers and drivers<br/>pci, logger, dev-*, romfs, pipe"]
        L["LKL domains<br/>lkl-fsd, lkl-netd"]
    end
    K["Kernel (S-mode)<br/>IPC rendezvous, scheduling, sync<br/>capabilities, timers, IRQ, traps<br/>minimal VM, kernel object lifetime"]
    P -->|ecall| K
    R -->|ecall| K
    S -->|ecall| K
    L -->|ecall| K
```

**Kernel.** Brokers IPC rendezvous (`MsgSend`/`MsgReceive`/`MsgReply`),
schedules threads (FIFO, round-robin and other policies with priority
inheritance), implements synchronization primitives, checks capabilities,
drives timers, and takes traps and interrupts. It contains no filesystem,
network stack, or path-management policy.

**Roottask.** The first user-mode process. It owns process management (spawn,
wait, detach), memory policy (address spaces, page tables, allocator), and the
namespace service (`/dev`, `/proc`, `/sys`, named semaphores). It enters the
kernel through the same `ecall` path as any other program; the privileged
operations it needs are granted by the bootstrap capability manifest
([boot-manifest.md](boot-manifest.md)).

**Servers and drivers.** Filesystems (`romfs`), block and serial drivers
(`dev-nvme`, `dev-serial-8250`, `dev-serial-sifive`), the PCIe server, the
system logger, and the pipe service are separate processes. Opening a file or
reading a block is an IPC round trip to the relevant service
([service-frontend-abi.md](service-frontend-abi.md), [vfs-contract.md](vfs-contract.md)).

The roottask console and serial drivers share the input discipline in
`lib/libc/ioserv/tty-ldisc.c`. In canonical mode it queues complete lines,
supports erase and kill, and delivers an empty EOF as a zero-byte read.
In noncanonical mode reads use the terminal's VMIN and VTIME settings.
The serial server arms a timer for a pending read. The polled console
checks the same monotonic deadline when it samples input.

A terminal has one holder: root, until a session takes it as its controlling
terminal, and then that session leader's user. The device is mode 0620 and
owned by the holder. Anybody who can open it for writing may write; only root
and the holder may open it for reading, by its own name or as `/dev/tty`, read
it, or change it (`tcsetattr`, `tcflush`, `tcflow`, `tcsendbreak`), and every
such call is checked, so a descriptor passed on to another user gains nothing.
A read left waiting is checked again when input arrives, against the credentials
its process has then. A read open or a read is refused with `EACCES`, a control
call with `EPERM`.

The binding ends when the session leader exits, when root takes the line away,
or when the holder detaches it. The line goes back to root, and unless root
itself let its own terminal go, it moves to a new generation: what was open on
it before can still be written to, but reads and control calls fail with `EIO`,
a read left waiting ends that way, and unread input is dropped. This cuts off
descriptors, not users: a process left over from an ended login can open the
line anew whenever its user holds it again. When the leader exits, the
foreground group also gets `SIGHUP` and `SIGCONT`. roottask tells the terminal
server who holds a line (`DEVCTL_TTY_SET_OWNER`), and the server accepts that
from roottask alone. The line changes after the rest of an exiting leader's
cleanup, so a wait for the leader can return first; taking the line from such a
session, as `getty` does next, hangs it up the same way. Taking a line that no
session holds moves it to a new generation too, which also ends what a release
that failed left behind.

`tcsetsid` asks the terminal's server whether the descriptor is a terminal open
for reading before it reserves that server's terminal, so a request that can
only fail holds up nobody else's. A session has one such request under way, and
a user eight, each counted until the request ends: a server that stops
answering after the first question stays within the same bound.

`getty` keeps no controlling terminal. Before each prompt it has roottask take
the line, whether or not a session holds it, opens it anew, restores the cooked
settings and discards typed-ahead input. It tries again for as long as that
fails, and starts over when the line is taken from under its prompt: after a
second, then, while it keeps losing a line it has held for under a minute,
after twice as long each time up to 32 seconds, so two of them on one line do
not take it from each other without pause. It starts
`login` in a new session, and `login` takes the line as the user's once it has
dropped to that user, waiting a few seconds out a refusal that may pass; if it
cannot, it ends without starting a shell. A `login` run inside a session leaves
the terminal with that session, so it refuses to log in a user other than root
whom the terminal is not held for. Should `getty` end, `init` takes the console
back the same way (`getty -r`) before its fallback shell opens it.

**LKL domains.** Optional `lkl-fsd` and `lkl-netd` servers run the Linux Kernel
Library in user mode to reuse Linux ext4 and TCP/IP. Clients never call LKL
directly; the kernel stays outside the Linux domain
([lkl-domain.md](lkl-domain.md)).

## Cross-cutting contracts

| Concern | Summary | Document |
|---------|---------|----------|
| SMP and locking | No big kernel lock. Per-object locks (channel, connection, per-process thread vector, per-CPU run queues, kernel heap); IPC and sync paths coordinate with per-thread bridge bits and `fence rw, rw` rather than mutual exclusion; RCU-sched for pid/receive-id lookup. | [smp-contract.md](smp-contract.md), [smp-invariants.md](smp-invariants.md) |
| Capabilities | Handles carry explicit rights, rights can be attenuated before delegation, and delegation is visible and revocable. | [capability-law.md](capability-law.md), [capability-abi.md](capability-abi.md) |
| Priority inheritance | PI across synchronous IPC and sync objects. | [pi-pc-design.md](pi-pc-design.md) |
| Interrupts | Kernel acknowledges and wakes; handling runs in user-mode interrupt threads. | [irq-contract.md](irq-contract.md) |
| Realtime budgets | Measured scheduler, IPC, timer, and trace budgets with generated evidence. | [rt-budgets.md](rt-budgets.md) |
| Syscall ABI | `ecall`, number in `a7`, arguments in `a0-a5`. | [syscalls.md](syscalls.md) |
| Fault recovery | Server restart and fault-containment rules. | [fault-recovery.md](fault-recovery.md), [server-restart-contract.md](server-restart-contract.md) |

## Kernel subsystems

| Subsystem | Files |
|-----------|-------|
| Message passing | `kernel/ipc/message.c`, `fastmsg.c`, `message-core.c` |
| Channels and connections | `kernel/ipc/channel.c`, `connect.c`, `connect-core.c` |
| Threads and scheduling | `kernel/thread/lifecycle.c`, `kernel/sched/policy.c`, `dispatch.c` |
| Synchronization | `kernel/sync/wait.c`, `core.c`, `rcu.c` |
| Capabilities and credentials | `kernel/cap/table.c`, `kernel/security/cred.c` |
| Memory and transfer | `kernel/mm/core.c`, `map-xfer.c`, `kernel/xfer/` |
| Fault handling | `kernel/fault/core.c` |
| Timers and clocks | `kernel/time/timer.c`, `timer-core.c`, `clock.c`, `clock-core.c` |
| Interrupts | `kernel/irq/interrupt.c`, `core.c` |
| Syscall dispatch | `kernel/core/sys.c`, `arch/riscv/calls.c` |
| Object allocator | `kernel/object/alloc.c`, `core.c`, `vector.c` |
| ELF program loader | `kernel/module/initramfs-elf.c` (ET_DYN) |

## Source layout

```
arch/riscv/              RISC-V port: vectors, traps, SBI, context switch
    startup/                 head.S, startup entry, MMU setup
    include/                 CPU headers (context.h, cpu-paging.h, sbi.h)
    platform/qemu_virt/      QEMU virt platform code
kernel/                  Linked into rtmux-kernel
    startup/ init/ core/     Boot, object setup, syscall entry, shutdown
    ipc/ sched/ thread/      Message passing, scheduler, thread lifecycle
    sync/ time/ irq/         Sync kcalls and RCU-sched, timers, interrupts
    object/ cap/ security/   Allocation and lookup, capability table, credentials
    mm/ xfer/ fault/         Kernel memory, cross-AS copy, fault handling
    module/ ext/             ELF loader, kernel extensions
    printk/ debug/ trace/    kprintf, lock debug and stall detector, tracing
    lib/ include/            Kernel-internal helpers and headers
servers/                 User-mode servers
    roottask/                sys/ proc/ mem/ path/
    pci/ logger/             PCIe enumeration, system logger
    lkl/ lkl-fsd/ lkl-netd/  LKL host glue and the two personality servers
    virtio-mmio/             virtio-mmio support
userland/                Programs and drivers
    utils/                   toolbox applets (sh, vi, getty, login, ls, ps, top, ...)
    dev-serial-8250/ dev-serial-sifive/ dev-nvme/ romfs/ pipe/
    init                     first-stage /sbin/init
lib/libc/  lib/ldso/     C library (libc.so) and runtime linker (ld-rtmux.so)
include/                 Public user-visible headers
tests/                   syscall_testing and focused suites
tools/                   Host utilities (mkromfs, treeromfs, mkasmoff, Kconfiglib)
scripts/                 Host scripts: emulation, gates, generators, probes
mk/                      Shared make fragments
configs/                 defconfig, POSIX profile and LKL config fragments
formal/                  Formal models used by the check-formal gates
boot/                    U-Boot boot script
docs/                    Design notes and contracts
```
