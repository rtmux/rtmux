/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Covers for ksys_priv calls */

/* Kernel calls which are installed by the proc service */
int as_memcpy(pid_t target_pid,
              void *target_va,
              void *roottask_buf,
              size_t len,
              int direction);
#define AS_MEMCPY_FROM_TARGET 0
#define AS_MEMCPY_TO_TARGET 1

int cred_get_call(pid_t pid, struct _cred_info *cip);
int cred_set_call(pid_t pid, struct _cred_info *cip);
void debug_install(int code);
int debug_attach(pid_t pid, unsigned flags);
int debug_detach(pid_t pid);
int debug_process_call(enum rtmux_debug_request request,
                       pid_t pid,
                       int tid,
                       union rtmux_debug_data *data);
process_t *process_create(pid_t parent_pid,
                          void *lcp,
                          int exec,
                          pid_t *out_pid);
int process_destroy_call(pid_t pid);
int process_destroy_all(pid_t pid);
/* The steps of an exec; see kernel/ext/process.c. */
enum {
    EXEC_BEGIN = 1,
    EXEC_QUIESCE = 2,
    EXEC_COMMIT = 3,
};
int process_exec(unsigned op,
                 pid_t ppid,
                 int lrcvid,
                 int crcvid,
                 pid_t shell_pid,
                 uint64_t priv_caps);
int process_shutdown(process_t *prp, int exec);
int process_reparent(pid_t pid);
int signal_kill(pid_t pid, int signo, pid_t sender_pid);
int process_threads_destroy(process_t *prp);

/* One thread of a process whose exit has not destroyed it yet, for the report
 * of a slow exit (kext_exit_thread_info).
 */
struct kcall_args_exit_thread_info {
    process_t *prp;
    uint32_t index;          /* in: the slot to look from; out: the slot read */
    uint32_t tid;            /* out: the thread's pthread_t */
    uint32_t state;          /* out: STATE_* */
    int32_t syscall;         /* out: the kernel call it last made */
    uint32_t flags;          /* out: RTMUX_FLG_THR_* */
    uint32_t internal_flags; /* out: RTMUX_ITF_* */
    uint64_t blocked_on;     /* out: the object it waits on, or 0 */
    uint64_t sync_key;       /* out: the sync object of a sync wait, or 0 */
};
int process_exit_thread_info(struct kcall_args_exit_thread_info *info);
int process_timer_destroy(process_t *prp, int id);
int process_connect_detach(process_t *prp, int coid);
int process_bind(pid_t pid);
void *process_startup(pid_t pid, int start, uint64_t priv_caps);
void *query_object(unsigned type,
                   unsigned index1,
                   int subtype,
                   unsigned index2,
                   unsigned *next,
                   void *objbuf,
                   size_t objsize);
void query_object_done(pid_t pid);
int channel_has_receivers(pid_t pid, int chid);
int roottask_mmap_phys_user(paddr_t paddr,
                            size_t size,
                            int prot,
                            uintptr_t vaddr_hint,
                            uintptr_t *vaddr_out);
int roottask_mmap_anon_user(size_t size, int prot, uintptr_t *vaddr_out);
int kernel_page_zero(paddr_t paddr, size_t len);
int kernel_page_merge(paddr_t paddr,
                      const void *base,
                      const void *new,
                      size_t len,
                      size_t *merged);

/* The most tracked mappings of one page a refresh takes write access from: one
 * TLB shootdown each (kernel/mm/page-refresh.c). A page with more is left as it
 * is, and msync() fails with EAGAIN; so is a growth over it.
 */
#define PAGE_REFRESH_ALIAS_MAX 16

/* One tracked mapping of a page to refresh: the process and the user address of
 * the page in it.
 */
struct kpage_refresh_alias {
    pid_t pid;
    uintptr_t va;
};

/* The arguments of KPAGE_REFRESH (kernel/mm/page-refresh.c): paddr and len are
 * bytes within one page; base is what roottask read them as, and new what they
 * are to become (both in roottask's address space; new NULL means zeros). The
 * call merges as KPAGE_MERGE does (page-merge.h), after taking the write access
 * from the page's entries in the alias mappings, and gives it back before it
 * returns. merged is set to how many of the bytes have the new value.
 */
struct kcall_args_kpage_refresh {
    paddr_t paddr;
    const uint8_t *base;
    const uint8_t *new;
    size_t len;
    const struct kpage_refresh_alias *alias;
    unsigned nalias;
    size_t merged;
};

int kernel_page_refresh(paddr_t paddr,
                        const void *base,
                        const void *new,
                        size_t len,
                        const struct kpage_refresh_alias *alias,
                        unsigned nalias,
                        size_t *merged);
int kernel_icache_sync_all(address_t *adp);
struct _thread_local_storage *thread_tls(struct _thread_local_storage *tls,
                                         uintptr_t stackaddr,
                                         size_t stacksize,
                                         size_t guardsize,
                                         uintptr_t esp);
void kext_assert_kcall(void);
void kext_status(thread_t *thp, int status);
void system_reboot(int);
void system_shutdown(void);
int stack_cont(pid_t pid, int tid, int err, struct _thread_attr *attr);
int stack_wait_info(union sigval value,
                    pid_t *ppid,
                    int *ptid,
                    struct _thread_attr *attr);
int kext_thread_ctl_call(process_t *prp, int tid, int32_t cmd, void *data);
/* Defined by roottask (servers/roottask/proc/kext-wrappers.c). */
void memobj_destroyed(path_object_t *obp,
                      paddr_t start,
                      paddr_t end,
                      process_t *prp,
                      void *vaddr);
int kext_add_trace_event_iov(int ev_class,
                             int ev_code,
                             iov_t *iovs,
                             int iovlen);
