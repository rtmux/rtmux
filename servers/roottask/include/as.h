/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _ROOTTASK_AS_H
#define _ROOTTASK_AS_H

#include "mm-internal.h"
#if defined(CONFIG_INSTRUMENTATION)
#include <sys/rtmux-core.h>
#endif

/* Address-space data structures */

/* struct mm_map_head moved to mm-map-head.h so root-process.h can hold one by
 * value without dragging the whole of as.h in.
 */
#include "mm-map-head.h"

struct map_set {
    struct mm_map_head *head;
    struct mm_map *first;
    struct mm_map *last;
    struct mm_map *prev;
    int flags;
};

struct mm_object_ref {
    struct mm_object_ref *next;
    struct mm_as *adp;

    /* Pid of the process owning "adp". Set at memref_add time so U-mode
     * roottask doesn't have to deref adp->owner (gone post-split) to discover
     * which root_process_t slot to consult.
     */
    pid_t pid;
    path_object_t *obp;
    struct mm_map *first_ref;
    int fd;
};


#define EXTRA_FLAG_MADV_MASK 0x000f /* bottom 4 bits are madvise advice */
#define EXTRA_FLAG_RDONLY 0x0020
#define EXTRA_FLAG_LOADER 0x0040
#define EXTRA_FLAG_NOINHERIT 0x0080 /* for minherit(), if we implement it */
#define EXTRA_FLAG_SPECIAL 0x0100
#define EXTRA_FLAG_PRIMARY_STK                                                 \
    0x0200 /* Can indicate with MAP_STACK & EXTRA_FLAG_LOADER if we need a bit \
            */
#define EXTRA_FLAG_CACHE_CLEANED 0x0400 /* Only used with direct mappings */
#define EXTRA_FLAG_RLIMIT_DATA 0x1000   /* include in rlimit accounting */
#define EXTRA_FLAG_COW_LAZY 0x2000      /* read-only private file: lazy copy */
#define EXTRA_FLAG_STACK_KEPT 0x4000    /* a thread stack kept for reuse */

struct mm_map {
    struct mm_map *next;
    struct mm_object_ref *obj_ref;
    off64_t offset;
    struct {
        struct mm_map *next;
        struct mm_map **owner;
    } ref;
    uintptr_t start;
    uintptr_t end;
    intptr_t reloc;
    unsigned mmap_flags;
    unsigned extra_flags;
    unsigned short last_page_bss;
    uint8_t spare;
    volatile uint8_t inuse;

    /* If things get added, there is code that needs to be modified... Grep for
     * "MAPFIELDS:" to find the places.
     */
};


/* struct mm_as (a.k.a. address_t) — kernel-half of a process as.
 *
 * Pre-PTE_U=0 this struct held both kernel state (cpu pgdir, asid) and a heap
 * of roottask-managed bookkeeping (map list, rlimit, anon, rwlock, tmap
 * scratch). All of that has migrated to root_process_t; only the kernel-touched
 * cpu state remains here. The struct stays kernel- allocated (PTE_U=0) because
 * the satp swap reads cpu.pgdir from S-mode.
 */
struct mm_as {
    struct cpu_mm_as cpu;

    /* Load state (kernel/ext/manipulate.c), kernel-only like cpu. load_prp is
     * the process being loaded into this address space, set at its creation and
     * cleared by mm_load_settle before its first thread runs; while it is set,
     * a PTE change that frees no page flushes only the harts running in the
     * address space and leaves the rest owed (load_owed) to the start.
     */
    void *load_prp;
    unsigned load_owed;         /* a TLB flush of the other harts */
    unsigned load_icache_owed;  /* a fence.i broadcast */
    unsigned load_windows;      /* PTE changes that needed a TLB flush */
    unsigned load_shootdowns;   /* remote shootdowns sent for them */
    unsigned load_full_flushes; /* those of every hart */
    unsigned load_icache_syncs; /* fence.i broadcasts sent for it */
    /* Broadcasts for the load still in flight, and the settle while it pays
     * what was owed (kernel/ext/load-stats.c); the last to finish after the
     * settle began (load_settling) folds the counts above.
     */
    unsigned load_inflight;
    unsigned load_settling;
#if defined(CONFIG_INSTRUMENTATION)
    struct _pte_range_stats pte_range; /* as_slock; durations stored in ticks */
#endif
};


/* Sync object identification from physical address, using a single global
 * object (syspage). This will need a proper hash table later.
 */
#define PADDR_TO_SYNC_OBJ(addr) ((void *) _syspage_ptr)
#define PADDR_TO_SYNC_OFF(addr) ((paddr_t) (addr))

#ifndef CPU_ZERO_PAGE
#define CPU_ZERO_PAGE(d, l, mm) memset((d), 0, (l))
#endif

#ifndef CPU_FAULT_ON_WRITE_WORKS
#define CPU_FAULT_ON_WRITE_WORKS 1
#endif

#ifndef CPU_1TO1_FLUSH
#define CPU_1TO1_FLUSH(v, l)
#endif

extern unsigned cpu_as_vaddrinfo(process_t *, uintptr_t, paddr_t *, size_t *);


#include "pte-op.h"

struct mm_pte_manipulate {
    paddr_t paddr;
    address_t *adp;
    uintptr_t start;
    uintptr_t end;
    uintptr_t split_end;
    uintptr_t first;
    unsigned prot;
    unsigned op;
    unsigned special;
    unsigned shmem_flags;
    unsigned tlb_flush_pending;

    /* CONFIG_DEBUG_INJECT: set on return from __KSYS_PRIV_MANIPULATE when its
     * failure was injected by a test, not a want of memory; else unused.
     */
    unsigned injected;
    /* PTE_OP_CLEAN, PEEK and a tracked UNMAP: bit n is the range's page n */
    uint64_t dirty;
};

/* Set in tlb_flush_pending on return from __KSYS_PRIV_MANIPULATE when the
 * change was to an address space being loaded and its flush, and for a MAP or
 * PROT that left the range executable its fence.i broadcast, are owed to the
 * start.
 */
#define TLB_FLUSH_LOAD_DEFERRED 0x80000000u

/* Kernel-side PTE ops. Live in arch/riscv/cpu-pte.c; called from
 * kernel/ext/manipulate.c. Declared here because the shared as.h is included by
 * both roottask and the kernel manipulate code.
 */
extern int cpu_pte_manipulate(struct mm_pte_manipulate *);
extern unsigned cpu_tlb_flush_complete(void);

int map_init(struct mm_map_head *, uintptr_t start, uintptr_t end);
int map_fini(struct mm_map_head *);
int map_create(struct map_set *,
               struct map_set *,
               struct mm_map_head *,
               uintptr_t va,
               uintptr_t size,
               uintptr_t mask,
               unsigned flags);
uintptr_t map_find_va(struct mm_map_head *,
                      uintptr_t va,
                      uintptr_t size,
                      uintptr_t mask,
                      unsigned flags);
int map_split(struct map_set *, size_t);
int map_add(struct map_set *);
int map_remove(struct map_set *);
int map_coalese(struct map_set *);
int map_destroy(struct map_set *);
void map_set_update(struct map_set *, struct mm_map *, struct mm_map *);

/* sat_sub — a - b, or 0 if b > a: rlimit usage never wraps below zero. */
static inline size_t sat_sub(size_t a, size_t b)
{
    return a > b ? a - b : 0;
}

/* map_unmap_keeps — ms_unmap leaves an EXTRA_FLAG_SPECIAL entry mapped (and
 * charged) unless the process is loading or terminating. proc_flags is the
 * process_query_info flags word, or 0 if no snapshot is available.
 */
static inline int map_unmap_keeps(const struct mm_map *mm, unsigned proc_flags)
{
    return (mm->extra_flags & EXTRA_FLAG_SPECIAL) &&
           !(proc_flags & (RTMUX_FLG_PROC_LOADING | RTMUX_FLG_PROC_TERMING));
}

struct root_proc_info;
int rdecl rlimit_blown(pid_t pid,
                       const struct root_proc_info *info,
                       int which,
                       size_t cur,
                       size_t add);

void sysaddr_map(void *);

#define MI_NONE 0x00
#define MI_SPLIT 0x01
#define MI_NEXT 0x02
#define MI_SKIP_SPECIAL 0x04

int map_isolate(struct map_set *,
                struct mm_map_head *,
                uintptr_t start,
                size_t size,
                int flags);

extern int pte_map(address_t *,
                   uintptr_t,
                   uintptr_t,
                   int,
                   path_object_t *,
                   paddr_t,
                   unsigned);
extern int pte_map_deferred(unsigned *deferred,
                            address_t *,
                            uintptr_t,
                            uintptr_t,
                            int,
                            path_object_t *,
                            paddr_t,
                            unsigned);
extern int pte_prot(unsigned *deferred,
                    address_t *,
                    uintptr_t,
                    uintptr_t,
                    unsigned,
                    path_object_t *);
#ifdef CONFIG_DEBUG_INJECT
/* How many page-table manipulations have failed by a test's injection. */
unsigned long pte_injected_failures(void);
#endif

/* Whether stores through a mapping of a file with these flags are tracked, by
 * the dirty bit of its page table entries (PTE_SW_TRK), and are to reach the
 * file.
 */
static inline bool mm_flags_tracked(unsigned mmap_flags)
{
    return (mmap_flags & MAP_TYPE) == MAP_SHARED &&
           !(mmap_flags & MAP_NOSYNCFILE);
}

/* The most a single kernel call manipulates: one 2 MiB region, so the time
 * spent with interrupts off under the kernel's as_slock, and the tables it
 * reserves for the walk before taking it, stay bounded.
 */
#define PTE_CHUNK ((uintptr_t) 2 * 1024 * 1024)

extern int pte_clean(address_t *, uintptr_t, uintptr_t, uint64_t *);
extern int pte_peek(address_t *, uintptr_t, uintptr_t, uint64_t *);
extern int pte_unmap_harvest(address_t *, uintptr_t, uintptr_t, uint64_t *);
extern int pte_unmap(address_t *, uintptr_t, uintptr_t, path_object_t *);
extern int pte_bad(address_t *, uintptr_t, uintptr_t);
extern int pte_prealloc(address_t *, uintptr_t, uintptr_t);
extern int pte_split_marks(address_t *, uintptr_t, uintptr_t);
extern int munmap_split_marks(address_t *, struct map_set *);
extern int pte_temp_map(address_t *,
                        uintptr_t,
                        struct pa_quantum *,
                        struct mm_map *,
                        size_t,
                        int (*func)(void *, size_t, void *),
                        void *);

extern int memref_add(struct mm_map *,
                      path_object_t *,
                      pid_t pid,
                      address_t *,
                      int fd);
extern void memref_del(struct mm_map *);
extern int memref_walk(path_object_t *,
                       int (*)(struct mm_object_ref *, struct mm_map *, void *),
                       void *);
extern void memref_walk_restart(struct mm_map_head *);

extern off64_t anmem_offset(path_object_t *, uintptr_t, size_t);
extern void anmem_unoffset(path_object_t *, off64_t, size_t);

extern int memobj_pmem_del_len(path_object_t *, off64_t, uint64_t);
extern int memobj_pmem_del_end(path_object_t *, off64_t, off64_t);
extern int memobj_pmem_add(path_object_t *, off64_t, size_t, int);
extern int memobj_pmem_add_pq(path_object_t *, off64_t, struct pa_quantum *);
extern int memobj_pmem_split(path_object_t *obp,
                             struct pa_quantum *pq,
                             unsigned);
extern int memobj_offset_check(path_object_t *, off64_t, uint64_t);

#define MPW_HOLES 0x01
#define MPW_PHYS 0x02
#define MPW_SYSRAM 0x04
/* The function neither changes the list nor lets go of the object lock. */
#define MPW_KEEPS 0x08

extern int memobj_pmem_walk(
    int,
    path_object_t *,
    off64_t,
    off64_t,
    int (*func)(path_object_t *, off64_t, struct pa_quantum *, size_t, void *),
    void *);
extern int memobj_pmem_walk_mm(
    int,
    struct mm_map *,
    int (*func)(path_object_t *, off64_t, struct pa_quantum *, size_t, void *),
    void *);

/* These defines have to be different from all the user visible unmap flags */
#define UNMAP_PRIVATIZE 0x80000000u
#define UNMAP_NORLIMIT 0x40000000u
#define UNMAP_KEEPNONE 0x20000000u /* unmap special entries too */

extern int ms_unmap(pid_t pid,
                    address_t *adp,
                    struct map_set *ms,
                    unsigned unmap_flags);
extern int mm_sync_unmapping(path_object_t *, struct mm_map *);
extern void grow_pending(path_object_t *, uint64_t);
extern int mm_unmap_stored(path_object_t *, struct mm_map *);
extern void mm_fd_log_discard(path_object_t *);

/* A file whose last mapping went with pages its write-back could not write
 * keeps them for this many more write-backs, made by the mapped-file cleaner
 * MM_FD_RETRY_S to MM_FD_RETRY_S + 1 seconds apart (mm_fd_write_retry), before
 * they are discarded.
 */
#define MM_FD_WRITE_TRIES 3
#define MM_FD_RETRY_S 1
extern bool mm_fd_write_due(const path_object_t *);
extern void mm_fd_write_retry(path_object_t *);
struct stat;
extern int mm_fd_take_stat(path_object_t *,
                           struct stat *,
                           uint64_t *seq,
                           pid_t caller);
extern uint64_t vm_fd_stat_ticket(void);

#define MR_NONE 0x0000
#define MR_WRITE 0x0001
#define MR_NOINIT 0x0002
/* define unused     0x0004 */
#define MR_TRUNC 0x0008

extern int memory_reference(struct mm_map **,
                            uintptr_t,
                            uintptr_t,
                            unsigned,
                            struct map_set *);

#undef MMF
#define MMF(r, f, p, e) MMF_PROTO(r, f, p, e)
AS_FUNCS(as)
extern void as_init_mem(int phase);
extern int as_mcreate_pid(pid_t);
extern void as_mdestroy_pid(pid_t);
extern int munmap_flags_default;

/* Default-size thread stacks kept mapped per process (mem/as/stkcache.c). */
bool as_stack_cache_put(pid_t pid, uintptr_t base, size_t size);
bool as_stack_cache_take(pid_t pid,
                         size_t size,
                         size_t guard,
                         uintptr_t *basep);
unsigned as_stack_cache_purge(pid_t pid);
bool as_stack_cache_reclaim(pid_t self);
void as_stack_cache_forget(pid_t pid);

/* map_spin (intrspin_t) was replaced with map_mutex (pthread_mutex_t) for
 * U-mode roottask: csrr/csrw sstatus is illegal in U-mode. pthread_mutex_t =
 * sync_t — use the underlying type to avoid pulling in <pthread.h> from this
 * internal header.
 */
extern sync_t map_mutex;
extern struct vaddr_range system_code_vaddr;
extern struct vaddr_range system_data_vaddr;

/* We can save some time by not locking the anonymous object sometimes if there
 * aren't multiple address spaces referencing it ("/proc/<pid>/as" mappings).
 * However, there's a gotcha. With the debug version of roottask, the
 * VERIFY_OBJ_LOCK() macros will start complaining that the object isn't locked.
 * So, if we're building a debug version, we pretend that the anon object is
 * always has multiple references, so it always gets locked and
 * VERIFY_OBJ_LOCK() is happy
 */
#ifdef NDEBUG
#define ANMEM_MULTI_REFS(obp) ((obp)->mem.mm.flags & MM_ANMEM_MULTI_REFS)
#else
#define ANMEM_MULTI_REFS(obp) 1
#endif

#endif /* _ROOTTASK_AS_H */
