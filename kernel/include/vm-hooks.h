/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Virtual memory hooks */

#ifndef _VM_HOOKS_H
#define _VM_HOOKS_H

/* Forward declaration: VM hooks use path_object_t only as a pointer. */
union path_object;
typedef union path_object path_object_t;

struct _procfs_map_info;
struct _procfs_debug_info;
struct _mem_debug_info;
struct fault_info;

/* The roottask half of these tables cannot dereference process_t (PTE_U=0
 * heap), so its handle is pid (root_proc(pid)); the kernel half ignores pid
 * where it has prp. Both share the MMF table shape.
 */
#define MM_FUNCS(extra)                                                       \
    MMF(void, init_mem, (int phase), extra)                                   \
    MMF(void, as, (process_t * prp, process_t * *pactprp), extra)             \
    MMF(int, fault, (struct fault_info *), extra)                             \
    MMF(int, map_xfer,                                                        \
        (process_t * actprp, process_t * prp, iov_t * *piov, int *pparts,     \
         size_t *poff, iov_t *niov, iov_t *uva, int *pnparts, unsigned flags, \
         uint32_t *pmarked),                                                  \
        extra)                                                                \
    MMF(int, mcreate, (process_t * prp), extra)                               \
    MMF(void, mdestroy, (process_t * prp), extra)                             \
    MMF(int, dup,                                                             \
        (pid_t pprp_pid, process_t * pprp, pid_t prp_pid, process_t * prp),   \
        extra)                                                                \
    MMF(int, mmap,                                                            \
        (pid_t pid, process_t * prp, uintptr_t addr, size_t len, int prot,    \
         int flags, path_object_t *obp, uint64_t off, size_t align,           \
         size_t prealloc, int fd, void **vaddr, size_t *size),                \
        extra)                                                                \
    MMF(int, munmap,                                                          \
        (pid_t pid, process_t * prp, uintptr_t addr, size_t len, int flags),  \
        extra)                                                                \
    MMF(int, mprotect,                                                        \
        (pid_t pid, process_t * prp, uintptr_t addr, size_t len, int prot),   \
        extra)                                                                \
    MMF(int, msync,                                                           \
        (pid_t pid, process_t * prp, uintptr_t addr, size_t len, int flags),  \
        extra)                                                                \
    MMF(unsigned, vaddrinfo,                                                  \
        (pid_t pid, process_t * prp, uintptr_t vaddr, paddr_t *paddrp,        \
         size_t *lenp, unsigned flags),                                       \
        extra)                                                                \
    MMF(path_object_t *, vaddr_to_memobj,                                     \
        (process_t * prp, void *vaddr, paddr_t *offset, int create), extra)   \
    MMF(size_t, mapinfo,                                                      \
        (pid_t pid, process_t * prp, uintptr_t vaddr,                         \
         struct _procfs_map_info *info, struct _procfs_debug_info *debug,     \
         size_t, path_object_t **, int *fd, size_t *contigp),                 \
        extra)                                                                \
    MMF(int, debuginfo,                                                       \
        (pid_t pid, process_t * prp, struct _mem_debug_info * info), extra)   \
    MMF(int, resize, (path_object_t * obp, size_t size), extra)               \
    MMF(int, memobj_phys, (path_object_t * obp, paddr_t pa), extra)           \
    MMF(int, validate,                                                        \
        (pid_t pid, process_t * prp, uintptr_t start, size_t len, int flags), \
        extra)                                                                \
    MMF(int, madvise,                                                         \
        (pid_t pid, process_t * prp, uintptr_t start, size_t len, int flags), \
        extra)

#define AS_FUNCS(extra)                                                       \
    MMF(void, init_mem, (int phase), extra)                                   \
    MMF(int, dup,                                                             \
        (pid_t pprp_pid, process_t * pprp, pid_t prp_pid, process_t * prp),   \
        extra)                                                                \
    MMF(int, mmap,                                                            \
        (pid_t pid, process_t * prp, uintptr_t addr, size_t len, int prot,    \
         int flags, path_object_t *obp, uint64_t off, size_t align,           \
         size_t prealloc, int fd, void **vaddr, size_t *size),                \
        extra)                                                                \
    MMF(int, munmap,                                                          \
        (pid_t pid, process_t * prp, uintptr_t addr, size_t len, int flags),  \
        extra)                                                                \
    MMF(int, mprotect,                                                        \
        (pid_t pid, process_t * prp, uintptr_t addr, size_t len, int prot),   \
        extra)                                                                \
    MMF(int, msync,                                                           \
        (pid_t pid, process_t * prp, uintptr_t addr, size_t len, int flags),  \
        extra)                                                                \
    MMF(unsigned, vaddrinfo,                                                  \
        (pid_t pid, process_t * prp, uintptr_t vaddr, paddr_t *paddrp,        \
         size_t *lenp, unsigned flags),                                       \
        extra)                                                                \
    MMF(path_object_t *, vaddr_to_memobj,                                     \
        (process_t * prp, void *vaddr, paddr_t *offset, int create), extra)   \
    MMF(size_t, mapinfo,                                                      \
        (pid_t pid, process_t * prp, uintptr_t vaddr,                         \
         struct _procfs_map_info *info, struct _procfs_debug_info *debug,     \
         size_t, path_object_t **, int *fd, size_t *contigp),                 \
        extra)                                                                \
    MMF(int, debuginfo,                                                       \
        (pid_t pid, process_t * prp, struct _mem_debug_info * info), extra)   \
    MMF(int, resize, (path_object_t * obp, size_t size), extra)               \
    MMF(int, memobj_phys, (path_object_t * obp, paddr_t pa), extra)           \
    MMF(int, validate,                                                        \
        (pid_t pid, process_t * prp, uintptr_t start, size_t len, int flags), \
        extra)                                                                \
    MMF(int, madvise,                                                         \
        (pid_t pid, process_t * prp, uintptr_t start, size_t len, int flags), \
        extra)

typedef struct vm_ops_entry {
    unsigned pagesize;
    unsigned sizeof_address_entry;

#undef MMF
#define MMF(r, f, p, e) r(*f) p;
    MM_FUNCS(x)
    void *reserved[2];
} vm_ops_t;

#define MMF_PROTO(r, f, p, e) extern r e##_##f p;

/* Process lifecycle callbacks */
typedef struct proc_hooks_entry {
    void (*proc_threads_destroyed)(process_t *prp, struct sigevent *ev);
    int proc_stack_code;
} proc_hooks_t;

/* Definitions for parameters */

/* flags for map_addr */
#define MAPADDR_FLAGS_WRITE 0x1
#define MAPADDR_FLAGS_SYSPRP 0x2
#define MAPADDR_FLAGS_NOTFIRST 0x4
#define MAPADDR_FLAGS_STEP 0x10 /* cap the work; XFER_MAP_YIELD at the cap */
#define MAPADDR_FLAGS_IOVKERNEL 0x8000

#endif
