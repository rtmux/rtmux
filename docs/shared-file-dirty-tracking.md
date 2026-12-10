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
  the bit clear and drops the page, and the bytes are gone with no error. It is
  the same window (a few instructions between the copy and the mark) and a
  program that reads into a range it invalidates has no defined result either;
  the page is not freed under the copy. A caller that holds `as_slock` (the
  robust hand-off) calls the variant that does not take it.
* The robust-mutex hand-off writes a lock word through the direct map when the
  holder dies (`kernel/sync/wait.c`). It marks that word's page the same way.
  Nothing else in the kernel stores into a user page through the direct map
  except the transfer, device DMA and physical zeroing (`kernel_page_zero`,
  `pa.c`): the zeroing of a page that is not mapped yet, and roottask's
  `zero_lost` of live cached pages past a new size, which leaves alone every
  page with a dirty bit set (see below), so the next collection finds the store
  and the write-back that follows decides what becomes of it.
* A store by a device (DMA), and roottask's own fill of a page from the file
  through the direct map, are not seen and are not user stores: a driver that
  fills a user page of a tracked mapping by DMA has to mark it itself, and a
  page read from the file is clean by definition.

`PTE_D` is therefore "stored to since the last collection", per entry. The
object's page (`pa_quantum`) keeps its own flag, `PAQ_FLAG_MODIFIED`, now with
one meaning for a file: a store was seen and has not reached the file.

## Collecting

Roottask turns the entries' bits into the pages' flag when it is about to need
them: before a write-back and when a mapping goes away. Before a reload and
when the object's size changes it only looks (`PTE_OP_PEEK`), and leaves the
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
an atomic exchange as it removes the entry, so the unmap that
`msync(MS_INVALIDATE)` needs loses no store made before it and refuses every
store after. `munmap()` and exit do the same to the mapping's own entries,
before the write-back, which may wait on the file's server for long: a store by
another thread after that faults, and none sets a bit that the unmap that
follows would discard. A mapping that cannot have had a store, one of a file
opened read-only (the loader's aside), is not collected at all: every process
unmaps its program's text and libraries at exit.

## Writing back

What a write-back writes is the pages of its range that are `MODIFIED` after the
collection, by whichever mapping asked: a store is a store, and a page that a
read-only mapping's `msync()` finds stored to by a writable one is written
once, by anyone, and then clean. A write-back collects first, then asks for the
file's size (`fstat()`), then writes, each page up to that size. The order is
the rule that keeps stores:

**A size drops, truncates, zeros or cleans a stored page only if it was asked
for after the store was collected.** A growth that put a store inside the file
came before the store, so before its collection, and a stat after the
collection sees it. A store made later has its dirty bit still set, whatever
this write-back does to the page's flag. The rule is about what a size can
lose: after a failed stat an unmap's write-back (below) still writes, and
cleans, a page that lies wholly below the old size, as all of that page goes to
the file.

A stat fails here when the server answers it with an error (`EIO`, or `EINTR`
from a server that was interrupted) or with a size that cannot be taken
(`EOVERFLOW`). The one that follows a short read in a growth, to learn whether
the file shrank, counts the same. `msync()` then writes nothing of that
mapping, drops no page and returns the stat's error (a failed collection's
first); the pages stay `MODIFIED` for a later call. After a first stat that
failed no size has been taken, so nothing is zeroed either, and the stamp the
collection left (`size_seq`) stays, so a size asked for before the collection
is still refused. A second stat comes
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
held past the new end, unless an entry of the page has its dirty bit set, as in
a shrink that succeeds; the others are untouched. When the stat succeeds and a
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

`MS_INVALIDATE` writes the range back (with `MS_SYNC` or `MS_ASYNC`) while the
mappings are still there, and returns its error with them intact; then unmaps
every mapping of the range, whatever its protection (a `PROT_NONE` mapping has
entries too) and in the same step takes the bits of the entries, asks for the
size again (the stores that step found may be newer than the first answer; one
more `fstat()` per such call), writes once more what that found, and drops the
cached pages that are not `MODIFIED`. If the
first stat fails nothing is written and the mappings stay; if the second does,
the entries are gone already, as when a write of the second write-back fails,
and nothing more is written and no page is dropped. A
page with a store that did not reach the file is not dropped: nothing a process
stored below the end of the file is thrown away because someone asked for the
cache to go. Stores through a `MAP_NOSYNCFILE` mapping are the exception: they
are not recorded, so an invalidation or a reload drops them with their page. A
store past a size the write-back asked for and got is not part of
the file and goes with its page, as in any write-back (below); after a failed
question the page stays `MODIFIED`. If the step
that removes the entries fails, `msync()` returns its error, the entries it did
not remove stay with their bits, nothing is counted as stored for them, and no
page is dropped.

## The file changing under the mappings

Cached pages hold the file's bytes below the size roottask last took
(`mm.size`) and, past it, zeros but for what was stored there since and the
cases a shrink keeps (below). Taking a new size is one function:

* A shrink zeros what the cached pages hold past the new size, so that no later
  write-back returns it. Every size taken, the same one again too, zeros what
  its last page holds past it, before any read of a growth waits. Both leave a
  page as it is when the size may be older than a store in it: when an entry of
  the page has its dirty bit set, or the look fails. A size that an `mmap()`
  asked for before the last collection that found a store anywhere in the object
  is not taken at all (`fdmem.size_seq`), so an `mmap()` that races such a
  collection with no size query of its own after it (an invalidating `msync()`
  that writes nothing, a failed query) can use the size the object had before.
  An object no writable mapping was ever made of
  (`needssync`) has no dirty bit, and is not looked at. A write-back collects
  such a store and asks again; it then zeros the page, as it does a stored page wholly
  past the size when it drops the flag. Until then the page keeps the bytes a
  truncation removed, and if the file grows again before any write-back has
  collected the page's store, those that are not zero go back into the file
  with it.
* A growth reads the new bytes into the cached pages one page at a time: all of
  a page's new bytes into a buffer of roottask's own, then roottask looks for
  stores to the page (the bit stays: the size in hand is older than such a
  store), then the bytes go into the page and the size follows.
  A page takes none of the file's bytes before all its reads are in, so a read
  or a look that fails leaves it, and every page after it, not grown, with the
  size at the end of the last page done. Only the zeroing past the new size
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
  look and the copy into the page are not one step: a store that
  lands between them, with no wait on the server in between, is lost if the
  page held no store before, and so is one that lands in a 256-byte piece of a
  stored page between its merge and its write. The pages are taken in steps of
  at most 16, which go on until the size is reached; a failure stops them and
  fails the call that asked (`mmap()` or `msync()`); a read that finds the file shorter takes the file's size once
  more and goes on with that. The steps run under the object's lock, which is
  not dropped between them: each reads at most 16 cached pages in pieces of 256
  bytes, each piece waiting up to one second for its server, and the first that
  fails ends the call. A hung server therefore holds the lock for one wait in the reads. A short
  answer is asked again for the rest, so one that gives a byte at a time, each
  late, holds it for as many waits as the growth has cached pages times 4096
  (16 per page if it answers whole). The stats the size comes from (the one before a write-back
  and the one after a failed read) have no time limit of their own, so a server that
  never answers them holds the lock for as long. A growth over many cached pages takes as many steps as it
  needs, and each cached page it reads costs one walk of the object's mappings,
  to look for that page's stores. The write-back of `munmap()`
  and exit has no caller to stop it (an exit has already begun, and `munmap()`
  is the same call the exit makes, so the process cannot be named to stop it), and its writes
  to the file's server wait for it as any write does. A shrink drops the stores
  past the new size that it may (above), as a store past the end of the file is
  not part of it. Zeroing is not one step with the look before it either: a
  store that lands between the two, with no wait for a server in between, is
  lost, and so are the bytes of a kernel transfer that has been copied and not
  yet marked. Closing that would take write access away from live mappings. A
  size that is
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
* A reload decision looks at the entries without clearing the bits, so the
  stores are not forgotten should the reload not happen, and no hart is
  flushed for it. It visits the pages the object holds and no others (a store
  lies in a page the object has), however large the file or its mappings. It
  cannot take the entries instead: the mappings' pages stay initialized, and
  nothing maps them again. A store that lands between an answer of no and the
  end of the reload (the two resizes, which unmap every mapping's entries past
  the end and free the pages, and map nothing back) is lost with the page; the
  window is the whole of those resizes, not a few operations, and it is
  accepted for a file that was changed under its mappings.
* A page wholly past the size the object last took keeps a store made to it:
  the size may have lagged (the file was already longer) or the file may cover
  the page later (a second mapping that saw it short took the size, and the
  entry of a page past a size that shrank is left in place), and the two cannot
  be told apart. A write-back of a range that holds the page, which collects
  the store and then takes the size, drops it if the file is still short.
* A collection that could not take a mapping's entries (an error from the
  kernel) makes the `msync()` that asked fail. A write-back that returns
  success has taken the size its stat gave to the end (the growth goes on in
  steps until it has, or takes a shorter size the file has got meanwhile), so
  every store it collected below that size is in the file. A store made after
  the collection is still to be collected, wherever it lies.
* A reload on a changed mtime waits while any page holds a store, as before.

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
  changed with write permission), `munmap()` and exit collect nothing, and an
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

## Not done, and why

* A byte-accurate merge of a grown file into a page with stores in it, and
  with it a way to tell a store the file could hold (its size lagged) from one
  past its end: the entry holds a bit per page, not per byte, and no time.
* A DMA or direct-map store being seen (see above).
* Stores through a mapping in a process that has exited are collected when the
  mapping goes (`munmap()`/exit), not later.
