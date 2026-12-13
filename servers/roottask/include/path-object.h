/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef PATH_OBJECT_H
#define PATH_OBJECT_H

#include <generated/autoconf.h>
#include <path-node.h>

enum {
    OBJECT_NONE,
    OBJECT_SERVER,
    OBJECT_NAME,
    OBJECT_PROC_SYMLINK,
    OBJECT_MEM_ANON,
    OBJECT_MEM_SHARED,
    OBJECT_MEM_FD,
    OBJECT_MEM_TYPED,
    OBJECT_POISONED = 0xa5, /* CONFIG_DEBUG_INJECT: set on a freed object */
};

/* Max size of a path object is limited by the uint8_t we use to keep track of
 * it's length in object_header.len
 */
#define PATH_MAX_OBJECT_LEN UINT8_MAX

#include "fdmem-index.h"
#include "fdmem-key.h"

typedef union path_object path_object_t;

struct object_header {
    path_object_t *next;
    node_t *node;
    uint8_t type;
    uint8_t len;
    uint16_t flags;
    pid_t creator;
    unsigned refs;
};

struct server_object {
    struct object_header hdr;
    uint32_t nd;
    pid_t pid;
    int chid;
    unsigned handle;
    unsigned file_type;
    dev_t devno;
};

struct symlink_object {
    struct object_header hdr;
    int len;
    char name[1];
};

/* This structure is used by both the path and memory subsystems of proc. I'd
 * really like to split it into two, but I can't see a clean way of doing that
 * :-(.
 */
struct mm_object {
    struct object_header hdr;

    struct path_info {
        time_t mtime;
        mode_t mode; /* Permissions should all live elsewhere */
        uid_t uid;
        gid_t gid;

        /* A shared memory object is being created from its attach until the
         * open that made it, and every open that found it meanwhile, has ended;
         * creating counts those. It stays if one of them succeeded and is
         * abandoned if none did. Under path_mutex.
         */
        uint16_t creating;
        uint8_t kept;
        uint8_t abandoned;
    } pm;

    struct vm_stuff {
        struct proc_mux_lock *mux;
        struct pa_quantum *pmem;

        /* Walk-resume hint: the predecessor pa_quantum visited by the last
         * memobj_pmem_walk / memobj_pmem_del* / memobj_pmem_add call. NULL
         * means "start at head". Pre-U-mode-roottask this was "pa_quantum **"
         * (a pointer to the .next slot of the predecessor, typed for direct
         * *cache = newval mutation). That was a kernel-VA pointer for any
         * non-head position; U-mode roottask cannot deref it. Now we hold the
         * predecessor pq* directly and use pa_pq_inuse_next() to advance.
         */
        struct pa_quantum *pmem_cache;
        struct mm_object_ref *refs;

        /* RUSH2: Another restriction list for where to allocate COR memory
         * from?
         */
        struct pa_restrict *restriction;
        _Atomic off64_t size; /* committed EOF, sampled by lockless readers */
        unsigned flags;

        /* A writable tracked mapping of the file was made, or a mapping was
         * given write: an msync has stores to look for. Its own word, set with
         * no lock held (mprotect), so that no other change of flags loses it.
         */
        _Atomic bool needssync;

        /* A growth whose existing mappings are not made yet (as/resize.c,
         * MM_MEM_GROW_PENDING): the lowest size it grew from (under the object
         * lock), the next object queued, the queue entries not drained, and the
         * thread that queued the last one.
         */
        off64_t grow_from;
        union path_object *grow_next;
        unsigned grow_busy; /* queue entries not yet drained, grow_mutex */
        int grow_tid;       /* grow_mutex */
    } mm;
};

struct mm_object_anon {
    struct mm_object mem;
    /* RUSH2: Stuff to track available offsets... */
};

struct mm_object_shared {
    struct mm_object mem;
    off64_t write_end; /* reserved destination EOF, under the object lock */
    unsigned special;
#ifdef CONFIG_DEBUG_INJECT
    pid_t private_copy_pid;
#endif
    uintptr_t vaddr;
};

struct mm_object_fd {
    struct mm_object mem;
    int fd;
    dev_t dev; /* beside fd: the two halves of a word */
    time_t ftime;
    ino_t ino;
    char *name;

    /* The ticket of the last stat a MAP applied whole (vm_open_fd), in the
     * order the stats were asked for: an older one, asked for with no lock
     * held, must not undo what it said of the file's time. The size is not
     * ordered by it: once the object has a size, one that differs from it is
     * asked for again under the object lock (mm_fd_take_stat).
     */
    uint64_t stat_seq;

    /* The file as private mappings share it (vm-fd.c): the server's channel and
     * the file's status when the object was made. Set once, under fdmem_mutex;
     * share.ino 0 means the object is not shared.
     */
    struct fdmem_key share;
    struct fdmem_index_node server_index;
};

_Static_assert(sizeof(struct mm_object_fd) <= PATH_MAX_OBJECT_LEN,
               "fd-backed path object must fit object_header.len");

struct mm_object_typed {
    struct mm_object_shared shmem;
    char *name;
};

typedef union path_object {
    struct object_header hdr;
    struct server_object server;
    struct symlink_object symlink;
    struct mm_object mem;
    struct mm_object_anon anmem;
    struct mm_object_shared shmem;
    struct mm_object_fd fdmem;
    struct mm_object_typed tymem;
} path_object_t;


/* Page mapping status bits returned by roottask mapinfo. */
#define MM_PG_MODIFIED 0x00100000U
#define MM_PG_REFERENCED 0x00200000U
#define MM_PG_HWMAPPED 0x00400000U
#define MM_PG_MASK 0x00f00000U

/* These bits do not correspond to any of the prot or flags bits that a user is
 * allowed to set in the mmap message (they're read only bits that come back
 * from mapinfo). The path service flips them on in the input message structure
 * to pass metadata back to VM.
 */
#define IMAP_MASK (MM_PG_MASK | MAP_SYSRAM)
#define IMAP_OCB_RDONLY \
    0x00100000 /* OCB is read-only, mprotect() can't turn on PROT_WRITE */
#define IMAP_TYMEM_ALLOCATE 0x00200000 /* POSIX_TYPED_MEM_ALLOCATE */
#define IMAP_TYMEM_ALLOCATE_CONTIG \
    0x00400000 /* POSIX_TYPED_MEM_ALLOCATE_CONTIG */
#define IMAP_TYMEM_MAP_ALLOCATABLE \
    0x00800000                 /* POSIX_TYPED_MEM_MAP_ALLOCATABLE */
#define IMAP_GLOBAL MAP_SYSRAM /* creating a global vaddr */

#endif
