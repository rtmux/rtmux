# RTMux Syscall ABI

RTMux RV64 kcalls use `ecall` with the syscall number in `a7`, up to six
argument words in `a0-a5`, and the return value in `a0`.  The private
kernel/libc slot numbers live in `internal/include/sys/calls.h`; the kernel
dispatch table is built from the slot list in `kernel/include/core/call-table.h`,
which also names the slots for `CONFIG_TRACE_SYSCALLS`; libc stubs live in
`lib/libc/riscv/syscalls.c`.

The six argument words are represented on the kernel side by `KARGSLOT(...)`
fields in `kernel/include/core/args.h`.  Pointer-width fields are carried as one
RV64 word.  Wider payloads must cross as pointers to copy/iov objects, not extra
trap-register arguments.

`scripts/check-syscall-abi.py` is the pre-boot drift gate.  It checks enum/table
alignment, active-slot libc coverage, the `KARGSLOT` word budget, and the trap
handler's `a0-a5` restart snapshot.

## Trap-Boundary Arithmetic Edges

| Path | Edge | Guard | Failure |
| --- | --- | --- | --- |
| Private kcall ABI | More than six scalar/pointer argument words | `scripts/check-syscall-abi.py` counts `KARGSLOT` fields and the RV64 trap snapshot | Host check fails before boot |
| Private kcall ABI | Enum, dispatch table, and libc stub drift | `scripts/check-syscall-abi.py` compares `internal/include/sys/calls.h`, `kernel/include/core/call-table.h`, and `lib/libc/riscv/syscalls.c` | Host check fails before boot |
| Roottask executable loader | `e_phnum * sizeof(Elf64_Phdr)` wrap or oversized stack copy | `elf_range` phdr-size checks before `alloca()` / `proc_read()` | `ENOEXEC` / `ELIBBAD` |
| Roottask executable loader | `p_vaddr + p_memsz` wrap across reserved roottask window check | `elf_addr_range_overflows()` before `mmap()` | `ENOEXEC` |
| Roottask interpreter loader | `p_memsz + page_delta` or page round-up wrap | `elf_addr_range_overflows()` plus `elf_roundup_overflows()` before `mmap()` | `ELIBBAD` |
| Roottask interpreter loader | Relocated segment address wraps under ET_DYN bias | `elf_addr_reloc_overflows()` before page rounding | `ELIBBAD` |
| Kernel initramfs loader | Program-header table runs past module image | `elf_phdr_table_overflows()` before deriving `phdr` | Loader rejects module |
| Kernel initramfs loader | `PT_LOAD` file range `p_offset + p_filesz` wraps or exceeds CPIO member | `elf_file_range_overflows()` before pointer arithmetic / `memcpy()` | Loader rejects module |
| Kernel initramfs loader | `PT_LOAD` VA range, load bias, or page allocation size wraps | `elf_addr_range_overflows()` plus `elf_roundup_overflows()` before allocation / `cpu_map_pages()` | Loader rejects module |
| Memory manager mapping validation | User VA plus length wraps | `as_validate()` rejects `end < vaddr` before map isolation | `EFAULT` / `EINVAL` by operation |

## msg_readiov

`msg_readiov(rcvid, iov, parts, offset, flags, cursor)` takes six argument
words (a0-a5). The sixth, `cursor`, points at a `struct _iov_cursor` (entry
index and byte count of the client's iov before it, plus a reserved word that
must be zero). The kernel reads it only when `flags` has
`RTMUX_READIOV_CURSOR`; the libc wrapper sets that bit whenever `cursor` is not
NULL, so a caller that passes NULL, or one built against the five-argument
form, is unaffected. The call updates the cursor, so a continuation does not
rescan the iov entries before its offset. Results: the part count; 0 when no
bytes remain; `EINTR` when the call spent its skip budget before reaching a
part (call again, same arguments); `E2BIG` for the same without a cursor;
`EINVAL` for undefined flag bits or a cursor that does not fit the iov and offset. See `msg_readiov`
in `sys/rtmux-core.h`.

## sync_type_create condition attributes

The first three integers of a sync attribute are the base form. A condition
attribute without `RTMUX_ATTR_EXTRA_FLAG` uses `CLOCK_REALTIME` and does not
read a clock field. Set the flag when supplying `clockid`; an unreadable clock
field fails with `EFAULT`, and an unsupported clock fails with `EINVAL`.
`pthread_condattr_init` initializes the full attribute and marks the extension;
direct `sync_type_create` callers must set the flag when providing a clock.
`pthread_condattr_init` and `pthread_condattr_setclock` require storage for a
complete `pthread_condattr_t`; initialize it before calling the setter. The
three-integer form can be passed to `sync_type_create`; `pthread_condattr_getclock`
also returns the realtime default for an unmarked base form.
For mutex and condition attributes, `RTMUX_SYNC_ATTR_FLAGS_ALL` identifies the
defined flag and type-field bits; undefined bits and undefined attribute type
encodings fail with `EINVAL` before the synchronization word is initialized.
The type field is a value, not a set of bits. A mutex gets priority
inheritance (protocol 0) only from an attribute of type `RTMUX_ATTR_MUTEX`;
with any other type, `RTMUX_ATTR_RWLOCK` included, a protocol of
`PTHREAD_PRIO_INHERIT` reads like a zero-filled attribute and creates a
`PTHREAD_PRIO_NONE` mutex. Other protocols are not affected by the type.
A process-shared mutex must use `PTHREAD_PRIO_NONE`: `pthread_mutex_init`
returns `ENOTSUP` for a process-shared attribute with `PTHREAD_PRIO_INHERIT` or
`PTHREAD_PRIO_PROTECT`. That check is in libc: `sync_type_create` does not
refuse the combination, so a direct caller gets a cross-process PI or PP mutex,
which is unsupported.

`__clock_period` requires its reserved argument to be zero. A nonzero value
returns `EINVAL` before copying out the current period or changing it.

`__timer_create` rejects undefined event notify bits and unsupported event types
before allocating a timer. A `SIGEV_THREAD` timer returns `EINVAL`, including
when the process is at its thread limit. `SIGEV_FLAG_CRITICAL` remains supported.

Thread creation rejects attribute flag bits outside `PTHREAD_ATTR_FLAGS_ALL`
before allocating a thread. Each successful admission reserves one slot against
the target process's soft `RLIMIT_NTHR`. With one slot left, concurrent creates
can admit only one thread. A create at the limit returns `EAGAIN`.

For a valid rcvid of a local client, `msg_deliver_event` and
`msg_verify_event` return `EINVAL` for a `SIGEV_THREAD` event, including when
the receiving process is at its thread limit; an rcvid that the lookup refuses
fails there first. On a network (remote IPC) connection `msg_verify_event`
returns `EREMOTE` and `msg_deliver_event` forwards the event to the remote
service. No kernel event starts a thread.

`channel_create` rejects undefined channel flag bits before allocating a channel.

`interrupt_wait` rejects flag bits outside `RTMUX_INTR_WAIT_FLAGS_ALL`.

`__timer_timeout` rejects undefined event notify bits, and event types timer
expiry cannot deliver (any but `SIGEV_NONE`, `SIGEV_NOTIFICATION` and
`SIGEV_UNBLOCK`), before changing the current thread timeout. Except for a
nanosleep, which returns the sleep's result, it returns the thread's previous
timeout flags, which a new timeout replaces (a disarm can also report
`RTMUX_TIMEOUT_LOCAL_EXPIRED`, for roottask), so a caller treats only a negative
return as an error. A call with flags 0 disarms and leaves nothing armed. A call
with flags and no time, or a deadline already past, expires at once: some paths
(IPC, join, interrupt and mutex waits) return `ETIMEDOUT` before blocking in a
state the flags name, whatever the timeout's event (a `SIGEV_NONE` or
notification event is then not delivered; a mutex lock queues no waiter and
lends no priority, as a trylock does), and a wait that blocks in such a state (a
condition variable, for one) starts the thread's timer with a deadline of now,
never the one left from the thread's previous timed wait, so the timer expires
as soon as the wait starts it and, with the default `SIGEV_UNBLOCK` event, wakes
the thread. A reply wait forwarded to the remote IPC service is the exception:
the expiry can come before the wait is published, and the thread then waits for
the reply. The kernel ends the timeout when the wait it bounds ends, when a
mutex, condition variable or semaphore call fails (other calls, such as a join,
can fail with it still armed), and when a mutex lock the flags name takes the
mutex without blocking; another call that returns without blocking can leave it
armed, so libc disarms after a lock taken in user space or a wait that can
succeed at once. `__KSYS_SYNC_MUTEX_TRYLOCK` (101) is a mutex lock that never
blocks: a busy mutex is `EBUSY`, with no waiter queued and no priority lent, so
it needs no timeout.

`connect_flags` rejects undefined bits in its mask and value before modifying
the connection. Its defined bits are CLOEXEC and REVOKE_SEND.

Interrupt attachment rejects undefined flag bits before creating an attachment.
An event attachment takes only the event types the interrupt path delivers,
`SIGEV_NONE`, `SIGEV_NOTIFICATION` and `SIGEV_UNBLOCK`; any other fails with
`EINVAL`.
An EXCLUSIVE attachment needs a level with no other occupant, and no attachment
joins a level that holds an exclusive one; either conflict fails with `EBUSY`.
The kernel placeholder on a PREATTACH level is no occupant. Thread and event
attachments share a level freely otherwise, up to 32 entries per level, the
placeholder included (`EAGAIN`). A synthetic hook vector takes only a kernel
callback, so attaching to one, masking or unmasking it fails with `EINVAL`
(after the privilege and argument checks, which fail first as for any vector).

`__interrupt_mask` and `__interrupt_unmask` change the level's mask count and,
when the id names an attachment, that attachment's own count. A named
attachment must belong to the caller's process (`EPERM`) and be on the level
the vector names (`EINVAL`); an id that names no attachment, such as -1,
changes the level count alone. An unmask of that kind on a level with no
attachment fails with `EINVAL`, since it would enable the source with no
handler to take it.

A `RTMUX_INTR_FLAGS_PROCESS` attachment outlives the thread that made it: when
that thread exits it passes to another live thread of the process, or to one
being created that can no longer fail to start, and is detached when none is
left to take it. An interrupt the attachment took for the exiting thread, and
that the thread never waited for, passes on with it: the dispatch is drained
first, and the pending interrupt is then delivered to the new thread, waking it
if it waits in `interrupt_wait`. A thread that its process's exit takes
down while it waits in a send or reply releases its attachments the same way.
An exec detaches every attachment of the old image, the caller's own and those
passed to it by the threads the exec took down.

A process timer (`timer_create`) armed by a thread that exits passes the same
way: to another live thread of the process, or to one being created that can
no longer fail to start, and is stopped when none is left. A thread that its
process's exit, or an exec, takes down while it waits in a send or reply
passes its timers on, or stops them, the same way.

Timer settime flags are zero, for a relative time, or `TIMER_ABSTIME`, the only
defined bit; any other bit is rejected. Timer info accepts SEARCH and
RESET_OVERRUNS. Timer timeout accepts the defined wait-state bits and
`TIMER_ABSTIME`; undefined bits are rejected.

`msg_key_data` accepts only `RTMUX_KEYDATA_VERIFY` (0) and
`RTMUX_KEYDATA_CALCULATE` (1). Any other operation value fails with `EINVAL`
before the capability check, key stirring, user-memory access, or any change to
the thread's key or failure count.

The rcvid is resolved as the other rcvid calls resolve it: one whose client is
gone (a disconnect notice, or the client's last reference dropped) fails with
`ESRCH`. The secret and its failure count belong to the client thread the rcvid
names, except on a network (remote IPC) connection, whose rcvids name virtual
threads: there the call is answered from the connection, with one secret for
all its rcvids that a CALCULATE on any of them replaces, and nothing is
forwarded to the remote IPC service.

Behavior change: previously every nonzero operation value was treated as
CALCULATE. A caller holding `RTMUX_PRIV_CAP_IPC` that passed such a value got a
newly minted key (and the thread's old key was replaced); a caller without the
capability got `EPERM`. Both now get `EINVAL`.
