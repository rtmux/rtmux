# Porting to RTMux

RTMux is a capability microkernel with a POSIX userland built on top. This guide
is for someone bringing an existing POSIX program: what to use instead of the
interfaces that are deliberately absent, and what behaves differently. The
claimed profiles and per-interface status are generated in the
[POSIX compliance matrix](https://rtmux.github.io/rtmux/posix-compliance.html) (`make posix-matrix` writes it to
`build/docs/posix-compliance.md`); this page covers what that table does not
say.

## Process creation

There is no `fork`. Start a child with `posix_spawn`, or `posix_spawnp` for a
`PATH` search; `exec*` replace the calling process. `posix_spawn` file actions
(`adddup2`, `addclose`, `addopen`) set up the child's descriptors, and the
spawn attributes set its scheduling policy, process group, and signal masks.
As POSIX asks, the child keeps the signals the caller ignores ignored, less
those in the attribute's sigdefault under `POSIX_SPAWN_SETSIGDEF`, starts a
caught signal at `SIG_DFL`, and inherits the calling thread's mask unless
`POSIX_SPAWN_SETSIGMASK` gives the attribute's. `SIGKILL` and `SIGSTOP` are
never ignored or blocked in the child, whatever either set names. A program that ignores
`SIGINT` or the job-control signals for itself resets them with
`POSIX_SPAWN_SETSIGDEF` for the children that should have them, as `sh` and
`login` do.
Descriptors without `FD_CLOEXEC` are inherited. libc lists them and roottask
validates the list afterwards, so a thread in another part of the program that
closes one of them during the call can make the spawn fail with `EBADF`. Create
pipes shared with children close-on-exec and keep them open across the spawn.

`ARG_MAX` is 98,304 bytes (96 KiB) and is what `sysconf(_SC_ARG_MAX)` returns.
It counts every argument and environment string with its terminating NUL, plus
one pointer for each string and for the null pointer that ends each of the two
vectors. `posix_spawn`, `posix_spawnp` and the `exec*` functions fail with
`E2BIG` when the list is larger, before anything is sent, and roottask refuses
an oversized request from a client that skips the check. The arguments are
placed on the new program's stack, which is enlarged by their size, so they do
not reduce the stack the program asked for. A spawn within the limit can still
fail with `ENOMEM`: roottask copies a `posix_spawn` request into its fixed heap
while it starts the child. Large requests are admitted in turn against half of
that heap, and may wait there or fail with `EAGAIN` when too many queue, but
the heap is shared with everything else roottask allocates, so a request can
still meet a heap the rest of roottask has filled.

## Shell command lists

The toolbox shell parses command lists before expanding or executing them.
Nested conditions, case arms, function bodies and trailing redirections share
the grammar in `userland/utils/sh-parse.c`. Patterns carry a separate quote
mask so every non-NUL byte remains available as data. The guest `sh-posix` suite exercises
compound redirections and nested grammar. Its `gaps.sh` cases also run under dash.

## Profiles and what is claimed

The generated matrix is the source of truth. An interface
not listed there is not claimed; an unclaimed interface fails closed with the
documented errno, or is absent from libc entirely (see the omission table).

## Dynamic linking

Programs link against `libc.so` and start through `ld-rtmux.so`. A set-id image
runs the loader in secure mode and ignores `LD_*` overrides (`issetugid()`
reports it; it finds the auxiliary vector through `environ`, so a start file
must set `environ` to the initial envp before calling `__rtmux_syschan_init()`,
as `crt0.S` does). The loader identifies a library already loaded by name, and
by device and inode only when the filesystem reports a non-zero inode (the
initramfs reports 0 for every file). `dlopen`, `dlsym` and the loader's other
exports are provided by the loader library, not libc: a program or shared object
reaches them through its ordinary undefined references. Shared objects must
carry a hash table the loader understands.

A program, or an `LD_PRELOAD` object, that defines a function libc also exports
replaces it for the program and its other libraries, but not for libc itself:
libc's calls to its own functions are bound when `libc.so` is linked. The
exceptions are the functions `docs/abi/libc.exports` lists as `WEAK`, mostly the
system call wrappers and the allocator, whose replacement serves libc's calls
too. This holds for a `libc.so` linked by lld, the default. GNU ld lacks the
option that binds those calls, so there every replacement serves libc too
(`docs/building.md`). `<dlfcn.h>` has no `RTLD_NEXT`, so a replacement that
forwards to libc looks the function up with `dlsym` on
`dlopen("libc.so", RTLD_LAZY)`, as `tests/userland/readdir-inject.c` does.

A program that brings its own allocator must define all of `malloc`, `calloc`,
`realloc`, `free` and `posix_memalign`. libc then allocates from it as well, so
memory from `strdup` or `getcwd(NULL, 0)` can be given to the program's `free`.
Defining only some of them does not work: memory from one allocator reaches the
other's `free`. To change only where libc's allocator gets its memory, define
`__crt_morecore` and `__crt_lesscore`, which are weak too.

## Filesystem differences

Names resolve through roottask's namespace and servers, not a single kernel
filesystem. The initramfs is mounted at `/`; do not assume a writable `/tmp`.
`/dev/shmem` is the writable scratch area. Raw block devices under
`/dev/nvme*` are root-only. `/sys/kstats` and `/sys/version` are read-only
status files; `/sys/log` (mode 0400, root only) is roottask's log ring.

## Signals

Handlers do not interrupt the target thread. libc runs them on a per-process
system thread, so a handler runs concurrently with the main thread, at the
process's starting scheduling priority. A process whose system thread cannot
start (its channel cannot be created or registered, or the thread cannot be
created) exits with status 127 before `main`, as it could take no signal,
after writing `libc: no system thread: ...` to standard error (the write is
given a second; a stalled server for standard error can still hold it). The
system thread counts against `RLIMIT_NTHR`, so a limit of 1, inherited by a
child or kept across `exec`, stops every image from starting. A handler on the
system thread that waits for a thread ending in `pthread_exit`, while that
thread's cleanup waits for a signal no other thread takes, waits for good (see
Signal Model Divergences in `docs/posix-compliance.md`). `SA_SIGINFO`
handlers receive
`si_signo`, `si_code`, and `si_pid`, with no interrupted-context argument. A
caught signal whose handler was installed without `SA_RESTART` ends an
`open()` or a `read()` that a service is holding with `EINTR`. An `open()`
with `O_CREAT` or `O_TRUNC` is the exception: once sent it is not
interrupted, because the server may already have created or truncated the
file, and `EINTR` would say that nothing happened. A service that holds such an
open for good (a FIFO opened with `O_CREAT` while no reader comes) therefore
keeps the caller until it answers: open an existing FIFO without `O_CREAT`, or
end the wait with `pthread_cancel`, which still applies. Other blocked calls are not
yet interrupted; code that relies on that needs a different wakeup (a timeout
or a notification).

The full build profile advertises `_POSIX_JOB_CONTROL` in `<unistd.h>`, and
`sysconf(_SC_JOB_CONTROL)` returns the same value. A child that leaves `SIGTSTP`
unblocked at its default disposition stops when its parent sends that signal
with `kill`. A `SIGTSTP`, `SIGTTIN` or `SIGTTOU` that would stop a member of an
orphaned process group is discarded, whether the terminal or `kill` sent it; a
member that catches it still runs its handler, and `SIGSTOP` still stops it.
An exit that orphans a group with a member stopped, or about to stop, sends the
group `SIGHUP` and then `SIGCONT`. Poll with `waitpid(child, &status, WUNTRACED |
WNOHANG)`. When it returns `child` and `WIFSTOPPED(status)` is true,
`WSTOPSIG(status)` identifies the signal. `SIGCONT` resumes the child. Poll with
`WCONTINUED | WNOHANG` and check `WIFCONTINUED(status)` when the wait returns
`child`. An explicit `SIGSTOP` also stops a child that blocks and ignores
`SIGTSTP`. To exercise the stop and continue of a child sent with `kill` in the
guest, run `syscall_testing --jobctl-stop-continue`. That run covers no
terminal or orphaned process group behavior.

## Memory

Mappings are populated eagerly: `mmap` allocates and maps every page up front
and there is no demand paging, so a large mapping costs its full size at call
time and fails with `ENOMEM` if physical memory is short. malloc grows its heap
by mapping chunks of 32, 64 and 128 KiB, then of 256 KiB each. A step smaller
than the block it is mapped for is raised to that block's size, so a program
whose first request needs a 128 KiB block starts with a 128 KiB chunk. malloc
maps directly any request that, with its 8-byte header, does not fit a 128 KiB
block (131,065 bytes or more).
malloc is not async-signal-safe.

Stacks are populated the same way. A program starts with 512 KiB, all of it
backed, unless it states another size in an ELF note: put
`RTMUX_STACK_SIZE(bytes);` from `<elf/notes.h>` (an internal header) at file
scope in one of its sources. The loader rounds the size up to whole pages,
raises a smaller one to 64 KiB (`RTMUX_STACK_MIN`) and refuses an image that
asks for more than 64 MiB (`RTMUX_STACK_MAX`) with `ENOEXEC` and a line in
`/sys/log`. The guard page below the stack and the room for the arguments come
on top. The auxiliary vector, the thread-local storage and the dynamic linker,
which needs about 7 KiB before `main`, use the stack itself. A stack does not
grow, and an overflow ends the process with `SIGSEGV`, so measure the deepest
use first. The note does not change thread stacks: `pthread_attr_setstacksize`
sets those. The servers that use it, with what they were measured to need, are
listed under `RTMUX_STACK_SIZE` in `docs/assumptions.md`.

A private `MAP_ELF | MAP_FIXED` mapping whose file-backed part ends inside a
page is copied, every page of it, when it is mapped, so that the bytes past
that end can be zeroed (a part past the end of the object is anonymous memory).
Physical memory mapped directly (a `SHMCTL_PHYS` shared memory object,
`MAP_PHYS`, or typed memory not taken from system RAM) is never copied that
way, so such a mapping fails with `ENOTSUP`; one ending on a page boundary
maps the memory itself. A private `MAP_ELF | MAP_FIXED` mapping of a file or
shared memory object at an offset at or past the object's end holds none of it
and fails with `ENXIO`, leaving the address range as it was. `mem_offset` of
an address with no mapped page behind it, or outside the user address range,
fails with `EACCES`; the contiguous length it reports ends at the end of the
mapping, even for physical memory mapped directly.

Any other private mapping of a file or shared memory object that is mapped
without `PROT_WRITE` shows the object's own pages. An `mprotect` that adds
`PROT_WRITE` copies them into private memory first, as `mmap` does for a
mapping writable from the start, so a store never reaches the object. Physical
memory mapped directly is not copied, by `mmap` or by `mprotect`, so a store
through a private writable mapping of it does reach the memory.

## Omitted interfaces

These interfaces are absent from libc by design. The gate
`make check-porting-contract` compiles a probe for each and requires a link
failure, so adding one without updating this table fails the build.

| interface | alternative | expected outcome | fixture |
| --- | --- | --- | --- |
| `fork` | `posix_spawn` or `posix_spawnp` | undefined reference at link time | `scripts/check-porting-contract.sh` |
| `brk` | `malloc`, or `mmap` for a large region | undefined reference at link time | `scripts/check-porting-contract.sh` |
| `sbrk` | `malloc`, or `mmap` for a large region | undefined reference at link time | `scripts/check-porting-contract.sh` |
| `link` | `symlink`, or copy the file | undefined reference at link time | `scripts/check-porting-contract.sh` |
| `regcomp` | a bundled regex library | undefined reference at link time | `scripts/check-porting-contract.sh` |
| `regexec` | a bundled regex library | undefined reference at link time | `scripts/check-porting-contract.sh` |
| `regerror` | a bundled regex library | undefined reference at link time | `scripts/check-porting-contract.sh` |
| `regfree` | a bundled regex library | undefined reference at link time | `scripts/check-porting-contract.sh` |
| `system` | `posix_spawn` of the shell with `-c` | undefined reference at link time | `scripts/check-porting-contract.sh` |
| `popen` | `pipe` plus `posix_spawn` with `adddup2` | undefined reference at link time | `scripts/check-porting-contract.sh` |
| `pclose` | `waitpid` on the spawned child | undefined reference at link time | `scripts/check-porting-contract.sh` |
