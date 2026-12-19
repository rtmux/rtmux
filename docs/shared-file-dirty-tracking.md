# Dirty Tracking For Shared File Mappings

A writable `MAP_SHARED` mapping of a file has to put what was stored through it
into the file, at `msync()`, at `munmap()` and at exit, and only that. RTMux
used to know nothing of a store, so every page such a mapping covered counted as
modified for as long as it was there, and the code around that (a size and an
unread tail to guess which bytes of a page the file had, a merge of a grown
file's bytes into cached pages) existed to make a guess safe. This note records
the replacement: the page table entry says whether the page was stored to.

## What the platform gives

Sv39 has a dirty bit, `PTE_D`, in every leaf entry. The privileged architecture
lets an implementation either set it itself when a store goes through an entry
(Svadu) or raise a store page fault for a writable entry that has it clear
(Svade) and leave the setting to software. QEMU `virt`, the SiFive U74 and the
T-Head cores RTMux runs on differ here, and the existing code is written for the
second kind: every writable entry is created with `PTE_A` and `PTE_D` set
(`prot_to_pte_bits`), and `user_fault_stale` (arch/riscv/trap-handler.c) says in
so many words that an entry that allows the access cannot fault again once
fenced. The tracking below needs of the hardware that a store through a
writable entry with `PTE_D` clear either faults or sets the bit, so that both
end with the bit set, and that a translation cleared by a flush is not used for
a store after the flush returns. The kernel's own stores through the direct map
have no entry to set a bit: they are recorded by software, after a fence (see
the transfer below).

## The record

A leaf entry of a shared file mapping that is to reach the file carries a
software bit, `PTE_SW_TRK` (RSW bit 8, free on a leaf), and a writable one is
created with `PTE_D` clear:

* `PTE_OP_MAP` and `PTE_OP_PROT` with the `PTE_OP_TRACK` modifier build the
  entries that way. The modifier is not a caller's choice: `mm-pte.c` derives it
  from the object (a file) and the mapping flags (`MAP_SHARED`, not
  `MAP_NOSYNCFILE`). A read-only mapping is tracked too, since `mprotect()` can
  make it writable.
* `PTE_OP_PROT` and a `MAP` over the same frame keep the `PTE_D` they find, so a
  change of protection or a second reference of a page neither loses nor invents
  a store. A mapping that is read-only keeps the bit as it was.
* The first store to a clean page takes a store page fault. `user_fault_stale`
  already sits in front of both the user fault and the xfer recovery path for
  every page fault, and decides whether an entry now allows the access; it
  learns one more case: a valid, user, accessed, readable, writable, tracked
  leaf with `PTE_D` clear takes the bit with a compare-and-swap and the access
  is retried after a local `sfence.vma`. Nothing is allocated, no lock is taken,
  nothing waits for roottask, and the cost of the first store after a clean is
  one trap. Where the hardware sets the bit itself the case is
  never reached.
* A `PROT_NONE` tracked page is the same entry with no R, W or X: the hardware
  faults on it, and it keeps the bit its stores left, which clean and harvest
  read like any other.
* The kernel's own stores through the user virtual address with `SUM` set
  (`as_memcpy`, a transfer between a thread and its own address space) take the
  same fault, recovered by the same path before the xfer handler is asked.
* A transfer into another process (the reply of a file, pipe or socket served
  by a server, `mm_map_xfer`) writes through the kernel's direct map, which no
  entry sees. `mm_map_xfer` hands back the user ranges it translated, and the
  transfer calls `mm_xfer_stored` after the copy to set `PTE_D` of each
  tracked entry with one compare-and-swap, for the bytes the copy moved and no
  more: a page the reply did not reach is not marked, so a 100-byte reply into
  a megabyte buffer marks one page, not every page of the buffer. The copy
  counts the bytes it moved in chunks of up to 4 KiB, after each chunk. A copy
  that stopped on a fault in its source has written an unknown part of the
  chunk it was in, from the first byte it did not count, so it counts one byte
  more than it knew it had moved, and the page of that byte is marked: the
  only page the chunk can have reached, as a chunk lies within one entry and
  a tracked entry is a 4 KiB leaf. If the chunk wrote nothing the page is
  marked without a store, and the write-back writes it whole. A yield counts
  whole chunks and is exact, and so does a fault in reading a source vector
  entry, or a refused one, which stops between chunks: neither adds the byte.
  Entries for kernel addresses count their bytes and mark nothing. The
  entry's write permission is not looked at when marking: `mprotect(PROT_READ)`
  between the copy and the mark must not lose the store. Before the copy,
  `mm_map_xfer` fails the transfer (`EFAULT`) when a page of its destination
  has no `PTE_W`, as a store would: a `PROT_READ` mapping, or a private page
  that waits for its copy, is shared with others that must not see the bytes.
  The mark is a walk and a compare-and-swap for each tracked page the copy has
  just moved. A step names at most `XFER_IOV_NUM` (32) entries, each in one page
  of 4 KiB (a superpage is never tracked), and a yield marks what the step moved
  so far, so the mark is bounded by the step the transfer already runs in and
  needs no preemption point or cap of its own. `mm_map_xfer` leaves the user
  address out of the entries for pages that are not tracked, and a transfer into
  none takes no lock and no fence, which is the usual one. Marking after the copy
  matters: a bit set before it could be cleared by a collection that reads the
  page before the data lands, leaving the data in a page that looks clean. A
  fence (`fence rw,rw`) comes between the copy and the first read of an entry:
  without it the hart may read `PTE_D` ahead of its own data stores (RISC-V lets
  a store be passed by a later load), take the bit as set and mark nothing,
  while a collection on another hart clears the bit and reads the page before
  the data is in it. The marking compare-and-swap is itself ordered, which
  covers the case of a clear bit. The walk runs under `as_slock`, which
  `mm_mdestroy` takes before it frees the tables, so a process that exits
  between the copy and the mark has none to walk. The lock is held for at most 32
  pages, one step's entries each being a range of one page. The entry marked
  is the one that still maps the page the copy wrote (its address is compared
  with the entry's), so a remap between the copy and the mark does not mark
  another page. Not closed:
  the kernel has no big lock, so an `munmap()` or exit of the destination on
  another hart between the copy and the mark takes the bits before the mark and
  loses the store, which is as if the store had come after the unmap, a store
  racing an unmap, of which no outcome is defined. For `msync(MS_INVALIDATE)`
  the same race has a visible result: `read()` succeeds, the invalidation finds
  the bit clear and reads the file's bytes over the page, and the bytes are gone
  with no error. It is the same window (a few instructions between the copy and
  the mark) and a program that reads into a range it invalidates has no defined
  result either; the page is not freed under the copy. A caller that holds `as_slock` (the
  robust hand-off) calls the variant that does not take it.
* The robust-mutex hand-off writes a lock word through the direct map when the
  holder dies (`kernel/sync/wait.c`). It marks that word's page the same way.
  Nothing else in the kernel stores into a user page through the direct map
  except the transfer, device DMA and physical zeroing (`kernel_page_zero`,
  `pa.c`): the zeroing of a page that is not mapped yet, and roottask's
  merge into live cached pages (`kernel_page_merge`) when the file's size
  changes, which leaves alone what a mapping has stored (see below), so the next
  collection finds the store and the write-back that follows decides what
  becomes of it.
* A store by a device (DMA), and roottask's own fill of a page from the file
  through the direct map, are not seen and are not user stores: a driver that
  fills a user page of a tracked mapping by DMA has to mark it itself, and a
  page read from the file is clean by definition.

`PTE_D` is therefore "stored to since the last collection", per entry. The
object's page (`pa_quantum`) keeps its own flag, `PAQ_FLAG_MODIFIED`, now with
one meaning for a file: a store was seen and has not reached the file.

## Collecting

Roottask turns the entries' bits into the pages' flag when it is about to need
them: before a write-back and when a mapping goes away. When the file or its
size has changed it only looks (`PTE_OP_PEEK`), and leaves the
bits for the next collection.

`PTE_OP_CLEAN` (arch/riscv/cpu-pte.c, `sv39_clean_pages`) takes at most 64
pages, which roottask cuts at 2 MiB boundaries as it does every call, clears `PTE_D` in each tracked leaf with an
atomic and, so the old translation is gone, has the call flush the harts that
run the address space before it returns (the flush every `PROT` already
gets). It answers with a 64-bit map of the pages that had the bit. The order
that matters is clear, flush, then read the page: a hart that still holds the
old entry cannot store without that being visible in the page by the time it is
read, and one that stores after the flush faults and sets the bit again. A store
that races the read is written twice at worst.

For one object roottask walks its windows of 64 pages (`collect`), for each
window each mapping of the object in every process (`memref_walk`, which holds
no address-space lock; the object lock is held), and asks `PTE_OP_CLEAN` of the
part of each mapping the window covers, in pieces that stay in one 2 MiB
region. The bits go into the pages' `PAQ_FLAG_MODIFIED`, in one
`memobj_pmem_walk`. The cost is a kernel call per mapping per window, and so
grows with the range synced and the mappings of it, not with what is
stored; a clean page costs no write. Nothing here runs with interrupts off for
more than one call's 64 pages, under the same `as_slock` hold a `PROT` of that
range takes.

`PTE_OP_UNMAP` with `PTE_OP_TRACK` takes the bit from each tracked entry with
an atomic exchange as it removes the entry, so `munmap()` and exit lose no
store made before the unmap and refuse every store after. They do so to the
mapping's own entries before the write-back, which may wait on the file's
server for long: a store by another thread after that faults, and none sets a
bit that the unmap that follows would discard. A mapping that cannot have had a store, one of a file
opened read-only (the loader's aside), is not collected at all: every process
unmaps its program's text and libraries at exit.

## Writing back

What a write-back writes is the pages of its range that are `MODIFIED` after the
collection, by whichever mapping asked: a store is a store, and a page that a
read-only mapping's `msync()` finds stored to by a writable one is written
once, by anyone, and then clean. A write-back collects first, then asks for the
file's size (`fstat()`), then writes, each page up to that size. The order is
the rule that keeps stores:

**A size that decides about a stored page was asked for after the store was
collected, and under the object's lock.** A growth that put a store inside the
file came before the store, so before its collection, and a stat after the
collection sees it. A store made later has its dirty bit still set, whatever
this write-back does to the page's flag. Every size but an object's first is
asked for while the lock is held, so the answers come in the order in which the
sizes are taken, and none is older than the size the object has. An `mmap()`
has asked for the file's status before it takes the lock; when that does not
give the size the object has, it asks again with the lock held, and takes that
answer. The rule is about what a size can
lose: after a failed stat an unmap's write-back (below) still writes, and
cleans, a page that lies wholly below the old size, as all of that page goes to
the file.

One store can still be lost: the file is truncated, then grows again, and the
store is made in the bytes it got back, all between the moment the server
answers one `fstat()` with the short size and the moment the pages are zeroed
for it, under the same hold of the lock. The answer is true of a moment before
the store, and the store goes with the bytes the truncation took.

A stat fails here when the server answers it with an error (`EIO`, or `EINTR`
from a server that was interrupted), with a size that cannot be taken
(`EOVERFLOW`), or not in time (`ETIMEDOUT`, see the growth below). The one that follows a short read in a growth, to learn whether
the file shrank, counts the same. `msync()` then writes nothing of that
mapping, drops no page and returns the stat's error (a failed collection's
first); the pages stay `MODIFIED` for a later call. After a first stat that
failed no size has been taken, so nothing is zeroed either. A second stat comes
after the first answer was applied: what the last page of that size holds past
it has been zeroed, as with every size taken. The size the
object had is not the file's: another writer may have truncated the file, and a
write up to that size would extend it again. `msync()` has a caller to tell, who
can retry. A range of several mappings is one write-back each, so a later one
whose own stat succeeds is still written.

`munmap()` and exit have no later chance to count on, so they write what lies
below the size the object had, and a page that reaches past that size stays
`MODIFIED`. This write does extend a truncated file again. A shrink that
cannot be applied (the zeroing past the new size fails) counts as a failed
query for `msync()` too, as the size the object keeps is then above the
file's. The pages the zeroing had reached before it failed have lost what they
held past the new end; the others are untouched. When the stat succeeds and a
read of the growth it calls for fails, `msync()` too writes up to the size the
object has, which is then below the file's, unless the follow-up query finds
that the file shrank meanwhile: the object then takes the size the file has.

A page kept `MODIFIED` for these or any other failure is written whole (up to
the size) by the next write-back, over whatever another writer has put there
with `write()` in the meantime, below the old size too. A page that does not
reach the file stays `MODIFIED`, the walk goes on to the pages after it, and
the first error is returned (`msync()`) or logged (`munmap()` and exit, which
unmap anyway). The page and its flag outlive the mapping in the object for as
long as the object lives; any later write-back through any mapping writes it.

`MS_INVALIDATE` writes the range back (with `MS_SYNC` or `MS_ASYNC`) and returns
its error with the mappings as they were; then (asking for the file's size
first when no write-back has, one `fstat()`, and failing as a write-back does
without it) it reads the cached pages of the range below that size again from
the file, in place, as an `mmap()` does after the file has changed (below): no entry is taken and no page freed,
so this mapping and every other one of the range, in this process or another,
reads the file's bytes after the call without a fault. A page with a store that
did not reach the file is left as it is, a `MODIFIED` page or one whose entries
have a dirty bit (`MS_INVALIDATE` alone writes nothing, a write failed, or the
store came after the write-back): nothing a process stored below the end of the
file is thrown away because someone asked for the cache to go, and a later
write-back takes it. A store that lands between the look and the change of the
page stays too (`kernel_page_merge`), unless it stores the byte that was read,
which the merge cannot tell from no store: the file's byte goes over it. Stores through a `MAP_NOSYNCFILE` mapping
are the exception: they are not recorded, so the file's bytes go over them, as
a reload would. A page whose look at the dirty bits fails is left as it is too,
and the call goes on with the other pages and then fails with that error
(`ENOMEM`, as when a write-back's collection fails; one outside `ENOMEM`,
`EBUSY` and `EINVAL` reads as `EIO`). A page the file no longer reaches is left
with what it holds (a file that shrinks while the call reads ends it there,
after the part of a page it still has is read again, with the size a stat
gives, at most 3 times before the call fails with `EIO`; the next call that
asks for the size takes the rest), and a read that fails fails the call with
the pages before it read again. The waits for every mapping of the range (its
object's lock, the size each write-back asks for and its sync), the size the
invalidation asks for and its reads have 5 seconds in all, from the start of
the call, before the first object lock: each such wait ends by then, and past
it the call issues no more I/O, and the mappings left are not written back
either. A page write is the exception: none is begun past that time, but one
begun is waited for, as one given up (without its server being told) could
still land after a later write of the page and put its older bytes back. A read
the file ends before is the only failed read that asks for the size; a
server's error fails the call. The first error of the call is what it returns,
so `ETIMEDOUT` only when none came before; within a write-back a failed
collection's error comes first, then a write's, then that of a growth that
could not be read in (the pages below the size are written all the same). The
object's file time is left alone, since it says when every page was last read
and the range may not cover them: the next `mmap()` after the file changed
reads them all again. A debug build can have a process's `MS_INVALIDATE` unmap
the range and drop its clean pages instead (`PGRP_DEBUG_MSYNC_DISCARD`), so
that the cases of a mapped page initialized again can get one.

## The file changing under the mappings

Cached pages hold the file's bytes below the size roottask last took
(`mm.size`) and, past it, zeros but for what was stored there since and the
cases a shrink keeps (below). Taking a new size is one function:

* A shrink zeros what the cached pages hold from the new size to the end of the
  last page of the old one, so that no later write-back returns it. Stores go
  with the rest, whether collected or not: a store there was in the part of the
  file that the truncation took, and if it stayed it would come back when the
  file grows again, over what another writer has put there. The entries of a
  page wholly past the new size lose their dirty bits with it, or the page would
  count as stored once the file has grown over it, and be written back over a
  later change of the file.
* Every size taken, the same one again (by a write-back) and a larger one too,
  zeros what its last page holds past it, before any read of a growth waits.
  Those bytes were never the file's, and the file may have grown over them
  since, so this leaves a page as it is when an entry of the page has its dirty
  bit set, or the look fails. A write-back collects such a store and asks again;
  it then zeros the page, as it does a stored page wholly past the size when it
  drops the flag.
* A growth reads the new bytes into the cached pages one page at a time: all of
  a page's new bytes into a buffer of roottask's own, then roottask looks for
  stores to the page (the bit stays: the size in hand is older than such a
  store), then the bytes go into the page and the size follows.
  A page takes none of the file's bytes before all its reads are in, so a read
  or a look that fails leaves it, and every page after it, not grown, with the
  size at the end of the last page done (a merge that fails can leave it inside
  a page, below). Only the zeroing past the new size
  (above), which comes before any read, may already have changed the last page
  of the target. The write-back that asked for
  the growth still writes what lies below that size; a page that reaches past
  it is written up to it and stays `MODIFIED`, so that, while the object lives,
  the growth that does bring in its bytes keeps what was stored past the size
  (an unmap's failed stat is the same case; an `msync()` with no stat writes
  nothing, above). The look comes after the server's waits, so
  a store made while they ran is seen. A page with a
  store takes the file's bytes only where the page holds
  zeros: the entry does not say which bytes were stored, and a byte of a page
  that is not zero is not the file's, as the page was zero past the old end.
  This is a guess by the value of a byte, and its limits are these. A store
  made while the object knew the file as shorter, to a byte past that size,
  is kept if it is not zero, whether the file really was longer then (the
  size lagged) or grew since (the store was past its end when it was made, and
  POSIX would not have it in the file): the object cannot tell the two apart,
  and it does not ask the server when the store was made. So a byte another
  writer appended there is overwritten by such a store, if it is not zero, and
  a store of a zero over an appended byte is lost. A store made through an
  entry that outlives a shrink, to a page past the size, is the same store. The
  look and the change of the page are not one step, and no write access is taken
  from the mappings between them. So roottask reads the page before the look,
  and the kernel then changes each byte only if it still holds what was read
  (`kernel_page_merge`, a compare-and-swap of each 8-byte word), and in a page
  that holds a store only if that was zero: a store that lands in between stays, with
  its dirty bit, unless the byte holds again what was read when the kernel gets
  to it. A thread that stores to one word without a pause can keep the kernel
  from changing it; after many tries the growth fails with `EAGAIN` and the size
  ends at that word, inside the page, so that no byte of the file lies past it,
  and the next call goes on from there. The pages are taken in steps of
  at most 16, which go on until the size is reached; a failure stops them and
  fails the call that asked (`mmap()` or `msync()`); a read that finds the file shorter takes the file's size once
  more and goes on with that. The steps run under the object's lock, which is
  not dropped between them: each reads at most 16 cached pages in pieces of 256
  bytes, each piece waiting up to one second for its server, and the first that
  fails ends the call. A short answer is asked again for the rest. Each step
  has 5 seconds in all (`MM_SIZE_WAIT_MAX_NS`), the same for every call that
  takes a size: a stat under the lock, whether the one of a write-back or the
  one after a failed read, and the reads of one cached page. So a server that
  stops answering, or that gives a page byte by byte, ends the call with
  `ETIMEDOUT`. If a stat was late there is no size, as when it fails (above); if
  a read was, the growth ends at the last page done and the next call goes on
  from there. One that goes on giving pages is waited for until the size is
  reached, however long that takes, so a healthy server does not fail a call
  for a large growth. What remains is that a server which gives each page just
  inside its 5 seconds holds the object's lock for 5 seconds for each cached
  page of the growth, and every `mmap()` and `msync()` of the file waits for
  that long. `munmap()` and exit have no next call: when their stat gets no
  answer in 5 seconds, or a page of the growth does not come, a store past the
  last size known is not written. It is lost when the object goes, which logs
  it (`mmap: discarding`). An `mmap()` first asks for the size without the
  lock, and that has no limit. The writes and the `fdatasync()` of a
  write-back have no such limit, on purpose: a write that was given up can still
  reach the file later, over newer data. A server that hangs in one of them
  holds the lock for as long as it does. A growth over many cached pages takes
  as many steps as it needs, and each cached page it reads costs one walk of the object's mappings,
  to look for that page's stores. The write-back of `munmap()`
  and exit has no caller to stop it (an exit has already begun, and `munmap()`
  is the same call the exit makes, so the process cannot be named to stop it), and its writes
  to the file's server wait for it as any write does. A shrink drops the stores
  past the new size that it may (above), as a store past the end of the file is
  not part of it. The zeroing is the same merge, with zeros for the new
  bytes, so a store that lands between the look and the zeroing stays, and a
  page whose stores do not let the zeroing finish keeps the rest, as one whose
  dirty bit is set does. The
  bytes of a kernel transfer that has been copied and not yet marked are not
  seen as a store by either and are lost. A size that is
  negative or too near the top of the range to round up is refused
  (`EOVERFLOW`).
* Exit takes the mappings' last stores in the unmap step, which removes each
  mapping's reference from the object under its lock, before the address
  space's tables are freed; the other threads of the process are gone by then.
  Nothing in that sequence can leave a reference behind: `map_isolate` of the
  whole space cannot fail, `ms_unmap` removes every mapping's reference
  whatever the page table calls return, and `proc_wlock_adp` always succeeds.
  The warning in `as_mdestroy_pid` for a mapping that is still there is
  defensive; if it ever fired the stale address space pointer would be a
  use after free, and no such path is known.
* A file whose time (`st_mtime`) has changed when an `mmap()` asks is read
  again. With mappings of the object there, that happens in place (`refresh` in
  `msync.c`): the cached pages below the size are read one at a time, each
  asked for in one message (a short answer is asked again for the rest) and with
  the 5 seconds a page of a growth has (all of them under the object lock,
  however many there are: one limit for them all would have a call that fails
  start again from the first page, and a large file on a slow server never read
  again), and each goes in with the merge a growth
  uses (above), so no entry is removed, no page is freed, and a thread that
  loads from one meanwhile reads the old bytes or the new ones, in any mix of
  8-byte words, as from a file that is being written. A page that holds a store
  (or may: a look that failed, or stores that do not let the change finish) is
  passed over, and a store made as its page changes stays. A file that has
  become shorter than its pages meanwhile ends the reading there, after the
  part of a page it still has, and the next call that asks for its size takes
  that. The object takes
  the file's new time only once every page was read: after a page was passed
  over, or a read failed, the next `mmap()` reads the file again. Any other read
  that fails or comes too late fails the `mmap()` with its error and leaves the
  mappings as they are, some pages with the new bytes and the others with the
  old. If a mapping can be executed, every hart's instruction cache is
  synchronized after the change. With no mapping of the object left, its clean
  pages are dropped instead, and read when they are mapped.
* A page of a mapping that the file did not reach when it was mapped is marked
  in the page table, and touching it is `SIGBUS`. Once a growth has been taken,
  by the `mmap()`, `msync()`, `munmap()`, exec or exit that asked for the size, the
  marked pages below the new size are mapped in every mapping of the object, as
  those of a shared memory object that grows are (`grow_pending`,
  `vm_grow_drain`). That comes after the locks are dropped, and its first
  reads of those pages go to the file's server. So it is left to the thread of
  roottask that took the growth, or to one whose client waits for that file: no
  other request, the file server's own least of all, waits for that server. An
  `mmap()` and an `msync()` that succeed
  are answered once it is done; an exec, a `munmap()` or an exit may end while
  roottask is still at it. Nothing else looks at the size: a file that has grown is not noticed
  until one of these calls asks, and an `msync()` without `MS_INVALIDATE` asks
  only when a writable mapping of the file was made. A page that cannot be read in then stays marked
  until it is mapped again, and with it the pages after one that the server takes
  too long to give (it is asked for with its neighbours and then once alone), or
  after 16 in a row that it fails; the
  mappings after that one get the pages that are cached already, and wait for none.
  The address-space lock of each process that maps the file is waited for without
  a limit, as for a shared memory object: one whose own write-back waits for a
  server that is stuck holds up the `mmap()`, `msync()` or `munmap()` that found
  the growth, but not a process that waits for an exit.
* A page wholly past the size the object last took keeps a store made to it:
  the size may have lagged (the file was already longer) or the file may cover
  the page later (the entry of a page past a size that shrank is left in
  place, and can be stored to), and the two cannot
  be told apart. A write-back of a range that holds the page, which collects
  the store and then takes the size, drops it if the file is still short.
* A collection that could not take a mapping's entries (an error from the
  kernel) makes the `msync()` that asked fail. A write-back that returns
  success has taken the size its stat gave to the end (the growth goes on in
  steps until it has, or takes a shorter size the file has got meanwhile), so
  every store it collected below that size is in the file. A store made after
  the collection is still to be collected, wherever it lies.

## Everything else that touches the entries

* `mprotect()` changes the entries of a shared file mapping with a
  compare-and-swap that carries `PTE_D`, so a store at any point of the change
  is kept, and nothing needs the object's lock for it (the word that tells an
  `msync()` a writable mapping was made is its own, set atomically): the write-back reads
  only what the change leaves alone (the mapping's type). Taking write away
  keeps `PTE_D`; giving it back does not mark anything.
* `fork`/`spawn` of a process with a shared file mapping makes a mapping of the
  same pages in the child, tracked and clean; the parent's entries keep their
  bits and the next collection finds both.
* `MAP_PRIVATE` and `MAP_NOSYNCFILE` mappings are not tracked and write nothing.
  Referencing a page through a shared mapping of a file marks nothing, so a
  no-sync mapping does not make another mapping's write-back write a page.
* A mapping split or joined by `map_isolate` keeps its entries; `split_one` and
  `coalese_one` change the mapping list under `map_mutex`, which the object
  walk takes in each step, so a walk sees a range whole or starts again. They
  take `map_mutex` first and the map head's spin lock after it, and nothing
  takes `map_mutex` with the head's lock held, so a thread that spins for the
  head waits for list operations only and never for a thread that sleeps on
  `map_mutex`.
* A mapping of a file opened read-only is not collected (its entries never have
  the dirty bit: `can_store`). A read-only mapping of a file opened for writing
  is, as `mprotect()` can give it write later. For an object no writable
  mapping was ever made of (`needssync`, set when a tracked entry is made or
  changed with write permission, or a page of a writable mapping is marked past
  the end of the file), `munmap()` and exit collect nothing, and an
  `msync()` without `MS_INVALIDATE` asks the file's server nothing (with it
  and `MS_SYNC` or `MS_ASYNC`, the write-back asks for the size as always).
* A collection by `munmap()` or exit that fails leaves the entries it did not
  reach in place, with their bits, and counts nothing for them. The write-back
  that follows collects them with a step that leaves the entries (as `msync()`
  does) and writes those pages at once. The unmap after it removes what is left
  and takes the bits into the pages' flag, so a store made while the pages were
  written is not dropped: it stays modified for a later write-back while the
  object lives. The call logs the error. If that unmap cannot take a window's
  entries either (no table to split a past-end mark with, say), write access is
  taken away and the bits are looked at without removing anything
  (`PTE_OP_PEEK`, which needs no table), and the plain unmap follows. Only if
  even that look fails are the bits lost for good, and every filled page of the
  window then counts as stored, so a page nobody stored to is written (the
  other case is the page the kernel marks for a copy that faulted in its source
  before writing any of it, above). The entries never outlive the call, so no
  page the object may free stays reachable.
* The cleaner and the object's life: a page that is `MODIFIED` when its object
  is freed is lost, as before; the cleaner does not write. If a mapping of the
  object went with a failed write-back, the cleaner logs how many pages are
  lost, of which file (its device and inode, and its name when one is known)
  and from which offset, at most 8 such lines in 10 seconds; the next line says
  how many were left out.

## Realtime paths

The trap path gains one test, taken only for a store page fault, which no
fault-free path takes, on the entry its walk has found already; a fault that is
not a tracked first store pays that comparison and no more. The first store to each clean page of a tracked mapping pays a trap
and a local fence, which is the cost a copy-on-write or lazily mapped page
already has; a task that must not take it stores once before it runs, or maps
the file without the mapping being shared and writable. A write-back's kernel
calls are 64-page and one-region bounded, as `PTE_OP_PREEMPT` already makes
every `MAP` and `PROT`. `munmap()` and exit of a writable tracked mapping take
one such call per 64 pages (1 GiB is 4096 of them, under the object's lock);
an object that no writable mapping was ever made of is skipped whole.

## Exit status and write-back

An exit publishes the process's status at its start, before the unmap writes
back what the process stored through its tracked shared file mappings (not
`MAP_NOSYNCFILE` ones; `ProcessExitMark` in `servers/roottask/proc/exit.c`).
So a `wait()`, `waitpid()` or `waitid()` that the parent calls while the child
is between the two can return the status before those stores are in the file.
A parent that was already blocked in the wait is answered only once the exit's
write-back is over, when the exit wakes its waiters; a write that failed there
is logged and not retried (above), so even then a store may be missing. Holding
every wait until the write-back would let a file server that does not answer
hold the parent too, since the writes have no time limit; the window is kept
and documented instead. A child whose parent must find its stores in the file
calls `msync(MS_SYNC)` on the range before it exits and checks that it
succeeded: it then has written what the child stored before the call, up to the
file's size.

## Not done, and why

* A byte-accurate merge of a grown file into a page with stores in it, and
  with it a way to tell a store the file could hold (its size lagged) from one
  past its end: the entry holds a bit per page, not per byte, and no time.
* A DMA or direct-map store being seen (see above).
* Stores through a mapping in a process that has exited are collected when the
  mapping goes (`munmap()`/exit), not later.
