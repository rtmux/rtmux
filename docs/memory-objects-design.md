# RTMux Memory Objects As Files Design

RTMux grows file-backed memory objects without replacing POSIX `mmap()` in one
step.  The first target was explicit metadata for typed memory and `/dev/mem`;
the current target adds private memory-object handles for mapping authority.

## Current Baseline

`/dev/mem`, `/dev/shmem`, and `/dev/tymem` are I/O-service files.  The
first explicit metadata surface is `DEVCTL_MEM_OBJECT_INFO`: callers can query
whether a descriptor is physical, typed, privilege-gated, resource-database
backed, and what cacheability policy the object advertises.  This keeps policy
on the file object before the mapping path consumes the descriptor.

A `read()`, `write()` or `lseek()` on one of these descriptors and the change it
makes to the file offset are one step.  Transfers at the offset of one open file
description run one after the other, so two threads that share a descriptor get
consecutive ranges; the offset moves by the bytes a transfer moved, and a failed
one leaves it.  An `O_APPEND` write orders with them when it commits, at the end
of the object.  `pread()` and `pwrite()` neither wait for the offset nor move it.
roottask's read-only file servers, the boot archive at `/`, `/sys` and `/cap`,
do the same for `read()`, `lseek()` and directory reads, and their `pread()`
leaves the offset alone; a `pread()` of one of their directories fails with
`EISDIR`, as a directory has no offset but its cursor.  A directory read of
the boot archive goes on from where the last one stopped in the archive, from
its start only after a seek back, and holds the description for 64 archive
entries at most at a time, the entries it gives taken in one hold.  A read of a `/sys` entry made at open or streamed
(`/sys/kstats`, `/sys/log`) holds the description until its bytes are copied
to the reader, so a read or a seek to the start behind it cannot change them,
and the offset moves by the bytes copied.  The other reads of these servers
move it by what they send: when their reply cannot be copied into the reader's
buffer, `read()` fails and the offset has moved all the same.  A copy to the
reader may need another worker of roottask for the reader's pages, so a call
that has to wait for the offset of `/dev/mem` or of such a `/sys` entry takes
a spare worker first and fails with `EAGAIN` when none is left.  On the boot
archive, `/sys`, `/cap`, `/dev/mem` and shared and typed memory objects, a
seek whose offset cannot be represented fails with `EOVERFLOW`, and one to a
negative offset or with an unknown `whence` with `EINVAL`; neither moves the
offset.

For now `/dev/mem` reports a privileged physical aperture over the known
physical address space.  The next tightening step is to replace that single
range with an allow-list from platform/resource metadata.

The file-backed mapping path also preserves descriptor authority after the
mapping is established: a read-only shared mapping is tagged read-only, and
`mprotect()` cannot later add `PROT_WRITE`.

For FD-backed objects, `msync(MS_INVALIDATE)` reads the cached pages of the
requested object-offset range again from the file, in place, below the file's
size (asked for first): every mapping of them, this one, a shorter or longer alias and those
of other processes, keeps its entries and reads the file's bytes after the call.
With `MS_SYNC` or `MS_ASYNC` it writes back first, and a failure returns before
any page is read again. A page below the size the call takes that holds a store
not written (`MS_INVALIDATE` alone writes nothing, a write failed, or the store
came meanwhile, whatever byte it stores: the kernel takes the write access of
the page's tracked entries while it changes the page, and a store through one
breaks that, with no wait) is left as it is, with the store, for a later write-back; a page
mapped by more than `PAGE_REFRESH_ALIAS_MAX` tracked mappings that can store is
left too, as is one whose refresh cannot take that access in time, and one that a
store through an untracked mapping keeps from taking all the new bytes is left
in part; each has the call fail with `EAGAIN` after the other pages (`ENOMEM`
for a page the kernel has no memory to stage); a store
past that size is zeroed, and a page wholly past it dropped, as a write-back
drops it, and when the size cannot be taken the call fails as a write-back does, reads
nothing again and leaves the pages modified. Stores through a `MAP_NOSYNCFILE`
mapping are not recorded, and the file's bytes go over them. A page whose look
at the dirty bits fails is left too, and the call fails with that error after
the other pages (`ENOMEM`, `EBUSY` or `EINVAL` as the look gives it, else
`EIO`). A read that fails fails the call, and so do waits (for each object's
lock, the sizes, the `MS_SYNC` flush and the reads of every mapping of the
range) that together take more than 5 seconds from the start of the call
(`ETIMEDOUT`). No page write is begun past that time, but one begun is waited
for, as a write given up could still land later over a newer one. The object's file time is not changed by it, so the next
`mmap()` after the file changed still reads every page again. The `pte-partial`
guest mode exercises these cases with a shared-object test server; a debug
build can have a process's `MS_INVALIDATE` unmap the range and drop the clean
pages instead (`PGRP_DEBUG_MSYNC_DISCARD`), for the cases that need a mapped
page to be initialized again.

A page of a shared file mapping counts as modified when a store to it is
recorded. The entry of a tracked page carries the dirty bit as that record,
the first store since the last collection sets it (see
[shared-file-dirty-tracking.md](shared-file-dirty-tracking.md)), and `msync()`
collects the bits of every mapping of its range of the object, then writes the
modified pages, once. `munmap()` and exit first take the bits of the mapping
that goes; only when its range then holds a modified page do they write it
back, collecting the other mappings of the range as `msync()` does. The kernel
sets the bit itself for what it stores in such a page, and after a transfer
whose source faulted during a copy it marks the page that copy had reached,
though it may have stored nothing there. A page with no recorded store is not
written (unless a mapping goes while its dirty bits cannot be read at all),
so a `write()` to the file under it is not overwritten (a store by
device DMA is not recorded, and the file reads roottask makes itself are not
stores), and a
read-only mapping's `msync()` writes what a writable one stored (its `munmap()`
takes only the stores made through it).
`mprotect()` keeps the bit across the change of a shared file mapping's entries
(a compare-and-swap that carries it), so a store made at any point of the
change is still seen. A later `mmap()`
that finds the file's mtime changed reads the file again into the cached pages,
in place under their mappings, and passes over a page that holds a store.

A cached page holds the file's bytes below the size roottask last took and, past
it, zeros and what mappings have stored there since. A new size, from the
`fstat()` each write-back makes after it has collected the stores, or from an
`mmap()`, is asked for and taken under the object lock (an `mmap()` that
learned another size before it had the lock asks again): a shrink zeros what the cached pages
hold of the lost part, stores included, and a
growth reads the file's new bytes into the cached pages (in steps of at most
16 pages under the object lock, which is held through all of them, each read
of 256 bytes waiting up to a second for the server, and each page, like each
`fstat()` for the size, up to 5 seconds in all before the call fails with
`ETIMEDOUT`; a page takes the file's bytes only once all its
new ones are in, and the size follows it. When the file gives fewer than it
claimed, one `fstat()` asks for its size again and the growth goes on to a
changed one; otherwise the call fails with `EIO`, with the size at the end of
the last page done). What the last page holds past the size is zeroed with each size
taken, except in a page with an uncollected store, which is left for a later
write-back. The write-back of `munmap()` and exit has no
caller to
stop it, and waits on the file's server as any write to it does. A page with a
store takes the file's bytes where the page holds zeros: an append to the
same page is kept where the page has no non-zero byte, and the store is kept
where it is not zero, so a store and an append that fall on the same byte
leave the store, and a store of a zero over an appended byte is lost
(docs/shared-file-dirty-tracking.md says why the two cannot be told apart). The
write-back writes nothing past the size it took. When the file's server gives
no size (the `fstat()` fails or is not answered in time, its answer cannot be taken, or a shrink it
reports cannot be applied), `msync()` writes nothing and returns the error (a
failed collection's first): the pages stay modified for a later write-back, and
a store past the size is discarded with its page only when the size was
obtained. `munmap()` and exit write up to the size the object had, which can
extend a file another writer has truncated. A
truncation, or a write to the file, that lands after the size is taken is not
seen: the page's write overwrites it, as any `write()` under a resident
page. An external truncation does not turn later accesses through existing
mappings into `SIGBUS`. A page that was past the end of the file when it was
mapped is `SIGBUS` until one of these calls finds that the file has grown over
it, and is then mapped in every mapping of the file.

A write-back that cannot map a modified page, or whose write fails, goes on with
the other pages and makes `msync()` fail with the first error (`ENOSPC` for a
short write); the page stays modified. It stops between pages when the process
that called `msync()` is exiting. `munmap()` and exit log a failed write-back
and unmap anyway. The page then stays modified in the file's memory object,
where a write-back through any mapping of it writes it, a read-only one
included, over what another writer has put there with `write()` meanwhile. With
no mapping left, a later `mmap()` that finds the file changed
drops the other pages and leaves this one alone. It is lost if the object is discarded first: roottask keeps an
unmapped file's object only until its cleaner reaps it. When it frees an
object that lost pages this way, the cleaner logs one summary line for the
object (device, inode, number of pages, first offset), rate-limited.

A `MAP_PRIVATE` mapping of a shared or file object maps the object's pages
read-only until its private copy is made: when `mmap()` maps it writable, when
`mprotect()` adds `PROT_WRITE`, or when the object grows under a writable one.
One exception: a private `MAP_ELF | MAP_FIXED` mapping that ends inside a page
gets a private copy of that last page when it is first referenced, even when
read-only, so its BSS tail is zeroed without writing to the object.
When the caller holds the object's lock, as `mprotect()` does, the copy is
mapped over the object's pages in place, so another thread reading the range
meanwhile reads the object's bytes rather than faulting. The pages are unmapped
first when the caller does not hold that lock, or when the copy frees pages of
the object: typed memory, or an unlinked shared object, with no other mapping
of them. `pte-partial` covers the in-place case with a roottask debug window.

Current revocation coverage also checks stale user mappings after unmap.  The
VFS suite spawns a helper that maps `/dev/zero`, unmaps it, and then reads the
old address; the parent must observe `WIFSIGNALED`/`SIGSEGV`.  This is coverage
for today's PTE removal path, not yet a replacement for the future
handle-backed memory-object revoke contract.

Handle-backed memory objects now sit beside POSIX fd mappings.  A process can
derive a private memory-object handle from an already-open concrete memory
object with `memobj_handle_from_fd()`, map it with `mmap_handle()`, and revoke it
with `memobj_handle_close()`.  Handles carry explicit map rights:
`RTMUX_CAP_MEM_MAP_READ`, `RTMUX_CAP_MEM_MAP_WRITE`, and
`RTMUX_CAP_MEM_MAP_EXEC`.  Stale handles fail with `EBADF`; handles whose rights
do not cover the requested `PROT_*` bits fail before a mapping is installed.

The current handle mapping path is validated for `/dev/shmem` shared-memory
objects.  Typed-memory descriptors can mint and revoke handles, but typed-memory
page allocation remains on the existing fd `mmap()` path until its allocator is
hardened for handle-backed entry.  `posix_typed_mem_open()` takes an access
mode as `open()` does and grants it to mappings of the descriptor; `O_ACCMODE`
fails with `EINVAL`.  Raw `/dev/mem` physical aperture mappings
remain fd/privilege gated; the handle model should not become ambient physical
memory authority until platform/resource metadata can provide an explicit
allow-list of ranges, cacheability, and DMA rights.

PTE changes that remove or restrict mappings now bind revocation to arch TLB
completion.  The PTE state machine marks pending TLB work while serialized,
then the kernel drops the PTE serialization lock before running the RISC-V
completion helper.  That helper performs local `sfence.vma`, sends
`IPI_TLB_FLUSH` to peer harts, and waits until each peer increments its
completion counter after executing `sfence.vma`.

## Object Types

| Type | Backing | Required metadata |
| --- | --- | --- |
| anonymous memory | roottask memory service | size, owner, permissions |
| boot-image slice | boot/initramfs archive | offset, size, immutable flag |
| typed memory | physical memory class | class name, cacheability, allowed operations |
| device range | physical device aperture | physical address, size, cacheability, required privilege |

## Interface

Opening a memory object returns a file descriptor that can be passed to
`mmap()`.  The file object carries permission and cacheability metadata so the
mapping path does not infer policy from raw physical addresses.  Code that needs
to delegate mapping authority without keeping fd authority can derive a
memory-object handle:

```c
uint64_t h = memobj_handle_from_fd(fd, RTMUX_CAP_MEM_MAP_READ);
void *p = mmap_handle(NULL, len, PROT_READ, MAP_SHARED, h, 0);
memobj_handle_close(h);
```

This API is RTMux-specific; POSIX `mmap()`, `munmap()`, `mprotect()`, fork/spawn
inheritance, and errno behavior for fd mappings remain unchanged.

`/dev/mem` is restricted to explicitly permitted ranges.  It is not a generic
ambient authority over all physical memory.

## Realtime Constraint

No hard-IRQ, scheduler, or trap-context path may depend on server paging or
unbounded memory-object RPC.  Memory-object operations remain roottask/I/O-service
policy paths; mapped access is the hot path.
