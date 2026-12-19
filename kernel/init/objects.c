/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <cpu-inline.h> /* chk_kernel_sp() */

/* Every slot points at a kernel-resident symbol: roottask text is PTE_U and an
 * S-mode fetch from it is illegal regardless of SUM. Roottask's own vm_ops_t is
 * a separate, private struct.
 */
static vm_ops_t vm_ops_storage;
static proc_hooks_t proc_hooks_storage;
vm_ops_t *vm_ops = &vm_ops_storage;
proc_hooks_t *proc_hooks = &proc_hooks_storage;

/* Build the boot object set: query vectors, soul pools, global locks, the
 * kernel-threads process, guarded kernel stacks, scheduler and idle threads.
 */
void init_objects()
{
    process_t *prp;
    thread_t *thp;
    unsigned i;
    unsigned ksys_stack_size;
    uintptr_t ksys_sp;
    kdispatch_t *dpp;

    {
        /* Each at the slot its query type names (nano_query). */
        static vector_t *const queried[] = {
            &soul_vector,    &process_vector,        &interrupt_vector,
            &vthread_vector, &global_channel_vector,
        };

        for (i = 0; i < sizeof(queried) / sizeof(queried[0]); i++) {
            if (vector_add_grow(&query_vector, queried[i], 0, NULL) != (int) i)
                crash();
        }
    }

    /* soul_slock guards every soul freelist; live before the first object_grow.
     * It nests SOUL -> MEMPART, after heap_init's alloc_slock.
     */
    kspinlock_init(&soul_slock, LOCK_CLASS_SOUL, "soul_slock");

    {
        /* Pre-grow each soul pool to its configured minimum. */
        static soul_t *const boot_souls[] = {
            &process_souls,        &thread_souls,     &channel_souls,
            &global_channel_souls, &connect_souls,    &notification_souls,
            &sync_souls,           &syncevent_souls,  &interrupt_souls,
            &timer_souls,          &credential_souls, &ssinfo_souls,
            &threadname_souls,
        };

        for (i = 0; i < NUM_ELTS(boot_souls); i++)
            (void) object_grow(boot_souls[i]);
    }

    extern void sync_init(void);
    sync_init();

    /* global_channel_slock is to global_channel_vector what prp->vec_slock is
     * to prp->chancons: same PROCVEC class, distinct instance.
     */
    kspinlock_init(&global_channel_slock, LOCK_CLASS_PROCVEC,
                   "global_channel_slock");
    kspinlock_init(&vthread_slock, LOCK_CLASS_PROCVEC, "vthread_slock");
    vector_set_lock(&vthread_vector, &vthread_slock);
    vector_set_lock(&global_channel_vector, &global_channel_slock);
    kspinlock_init(&channel_gate_slock, LOCK_CLASS_CHAN_GATE,
                   "channel_gate_slock");

    /* as_slock serializes ksys_manipulate on overlapping regions. */
    kspinlock_init(&as_slock, LOCK_CLASS_MEMPART, "as_slock");
    kspinlock_init(&process_vector_slock, LOCK_CLASS_PROCVEC,
                   "process_vector_slock");
    kspinlock_init(&cred_slock, LOCK_CLASS_PROCESS, "cred_slock");
    kspinlock_init(&limits_slock, LOCK_CLASS_PROCESS, "limits_slock");
    kspinlock_init(&trace_slock, LOCK_CLASS_INTREVENT, "trace_slock");
    kspinlock_init(&intr_attach_slock, LOCK_CLASS_INTREVENT,
                   "intr_attach_slock");

    kspinlock_init(&roottask_stack_slock, LOCK_CLASS_MEMPART,
                   "roottask_stack_slock");
    kspinlock_init(&pa_slock, LOCK_CLASS_PA, "pa_slock");
    kspinlock_init(&thread_stop_slock, LOCK_CLASS_STOP, "thread_stop_slock");
    kspinlock_init(&ss_repl_slock, LOCK_CLASS_SS_REPL, "ss_repl_slock");
    __atomic_store_n(&ss_replenish_time, SS_REPL_NONE, __ATOMIC_RELAXED);
    prio_defer_init();
    msg_copy_init();

    if (vector_grow(&process_vector, process_souls.min, NULL) != 0)
        crash(); /* the adds below of slots 0 and 1 cannot grow it */

    /* The kernel-threads process; vec_slock as in kext_process_create. */
    prp = object_alloc(NULL, &process_souls);

    kspinlock_init(&prp->vec_slock, LOCK_CLASS_PROCVEC, "process_t.vec_slock");
    vector_set_lock(&prp->threads, &prp->vec_slock);
    vector_set_lock(&prp->chancons, &prp->vec_slock);
    vector_set_lock(&prp->fdcons, &prp->vec_slock);
    vector_set_lock(&prp->timers, &prp->vec_slock);
    prp->pin_count = 0;
    if (rtmux_cap_table_init(&prp->endpoint_caps, prp->endpoint_cap_slots,
                             RTMUX_PROCESS_ENDPOINT_CAP_SLOTS) != EOK)
        crash();
    vector_add(&process_vector, prp,
               0); /* Stuff slot 0 so any attempt to use faults */
    kernel_threads_prp = prp;
    prp->pid = vector_add(&process_vector, prp, 1);

    prp->cred = credential_list = object_alloc(NULL, &credential_souls);
    prp->cred->next = NULL;
    prp->cred->links = 1;
    prp->seq = 1;

    for (i = 0; i < RLIM_NLIMITS; i++) {
        prp->rlimit_vals_soft[i] = prp->rlimit_vals_hard[i] = RLIM_INFINITY;
    }

    prp->rlimit_vals_soft[RLIMIT_NOFILE] =
        prp->rlimit_vals_hard[RLIMIT_NOFILE] = kopt.max_fds;

    prp->max_cpu_time = RLIM_INFINITY;

    prp->start_time = qtimeptr->nsec_tod_adjust;
    if (kopt.limits_max[0]) {
        prp->limits = object_alloc(0, &limits_souls);
        prp->limits->links = 1;
        memcpy(prp->limits->max, kopt.limits_max, sizeof(prp->limits->max));
    }
    prp->flags = RTMUX_FLG_PROC_SLEADER | RTMUX_FLG_PROC_NOCLDSTOP;
    prp->priv_caps = RTMUX_PRIV_CAP_ALL;
    prp->num_active_threads = num_processors;
    prp->boundary_addr = VM_KERN_SPACE_BOUNDARY;

    /* Per CPU: [unmapped guard page][KSYS_STACK_NBYTES stack], growing down. */
    ksys_stack_size = (KSYS_STACK_NBYTES + __PAGESIZE) * num_processors;
    run_ker_stack_bot = (uintptr_t) _scalloc_pgalign(ksys_stack_size);
    if (!run_ker_stack_bot)
        crash();
    run_ker_stack_top = run_ker_stack_bot + ksys_stack_size;
    ksys_sp = STACK_INIT(run_ker_stack_bot, ksys_stack_size);

    dpp = init_scheduler();
    prp->default_dpp = dpp;

    /* Every logical CPU starts legal; kext_smp_bringup() drops one whose hart
     * does not start.
     */
    legal_cpu_bitmask =
        num_processors >= 64 ? ~(uint64_t) 0 : (1ULL << num_processors) - 1;

    /* Only the boot CPU is running; an AP joins in cpu_idle(). */
    online_cpu_mask = 1ULL << boot_cpunum;

    /* One idle thread per logical CPU (per-CPU arrays are indexed by logical
     * CPU; hart_ids[cpu] maps to the SBI hart ID).
     */
    {
        i = 0;
        do {
            unsigned cpu = (unsigned) i;
            uintptr_t stack_top;
            void *dummy __attribute__((unused));

            thp = object_alloc(NULL, &thread_souls);
            memset(thp, 0, sizeof(*thp));
            {
                int tid =
                    vector_add_grow(&prp->threads, thp, 0, &prp->vec_slock);

                if (tid < 0)
                    crash(); /* no memory for the thread vector at boot */
                thp->tid = (uint32_t) tid;
            }
            thp->state = STATE_RUNNING;
            thp->process = prp;
            thp->runcpu = cpu;
            /* default_runmask stays zero so children inherit the parent. */
            thp->runmask = ~(1U << cpu);
            thp->policy = SCHED_RR;
            thp->sched_flags = 0;
            thp->dpp = thp->orig_dpp = dpp;
            thp->type = TYPE_THREAD;
            thp->flags = RTMUX_FLG_THR_NOMULTISIG | RTMUX_FLG_THR_WAAA;

            /* Priority 0 is reserved for idle: user threads need > 0. */
            thread_init_prio(thp, 0);
            thp->start_time = prp->start_time;
            thp->un.lcl.stackaddr = (void *) _smalloc(sizeof(startup_stack));
            thp->un.lcl.stacksize = sizeof(startup_stack);
            stack_top = STACK_INIT((uintptr_t) thp->un.lcl.stackaddr,
                                   thp->un.lcl.stacksize);
            STACK_ALLOC(thp->un.lcl.tls, stack_top, stack_top,
                        sizeof(struct _thread_local_storage));
            memset(thp->un.lcl.tls, 0, sizeof(struct _thread_local_storage));
            thp->un.lcl.tls->__errptr = &thp->un.lcl.tls->__errval;
            thp->un.lcl.tls->__flags = PTHREAD_CANCEL_DISABLE;
            thp->un.lcl.tls->__pid = 1; /* kernel process */
            thp->un.lcl.tls->__tid = (int) (thp->tid + 1);
            /* Idle never exits; a return from one ends in a diagnostic. */
            {
                extern void kernel_thread_exit_fallback(void *arg);
                thp->un.lcl.tls->__exitfunc = kernel_thread_exit_fallback;
            }
            thp->un.lcl.tls->__owner =
                (unsigned) ((thp->un.lcl.tls->__pid << 16) |
                            thp->un.lcl.tls->__tid) &
                ~RTMUX_SYNC_WAITING;
            thp->un.lcl.tls->__stackaddr = thp->un.lcl.stackaddr;
            STACK_ALLOC(dummy, stack_top, stack_top,
                        STACK_INITIAL_CALL_CONVENTION_USAGE);
            cpu_thread_init(NULL, thp, kopt.align_fault);
            SETKSP(thp, stack_top);
            SETKIP(thp, &idle);

            set_active_thread(cpu, thp);
            pcpu_array[cpu].pc_active_prp = prp;
            idle_tls[cpu] = thp->un.lcl.tls;
            pcpu_array[cpu].pc_idle_thp = thp;

            STACK_ALLOC(dummy, ksys_stack[cpu], ksys_sp,
                        STACK_INITIAL_CALL_CONVENTION_USAGE);
            chk_kernel_sp((uintptr_t) ksys_stack[cpu], "init:ksys_stack[cpu]");
            STACK_ALLOC(dummy, ksys_sp, ksys_sp, KSYS_STACK_NBYTES);
            ksys_sp -= __PAGESIZE;
            {
                extern void kernel_guard_page(uintptr_t va);
                kernel_guard_page((uintptr_t) ksys_sp);
            }
        } while (++i < num_processors);
    }
    prp->valid_thp = thp;
}

extern int mm_mmap(pid_t,
                   process_t *,
                   uintptr_t,
                   size_t,
                   int,
                   int,
                   path_object_t *,
                   uint64_t,
                   size_t,
                   size_t,
                   int,
                   void **,
                   size_t *);
extern int mm_munmap(pid_t, process_t *, uintptr_t, size_t, int);
extern path_object_t *mm_vaddr_to_memobj(process_t *, void *, paddr_t *, int);
extern unsigned mm_vaddrinfo(pid_t,
                             process_t *,
                             uintptr_t,
                             paddr_t *,
                             size_t *,
                             unsigned);
extern int mm_mcreate(process_t *);
extern void mm_mdestroy(process_t *);
extern void as_switch(process_t *, process_t **);
extern int mm_map_xfer(process_t *actprp,
                       process_t *prp,
                       iov_t **piov,
                       int *pparts,
                       size_t *poff,
                       iov_t *niov,
                       iov_t *uva,
                       int *pnparts,
                       unsigned flags,
                       uint32_t *pmarked);
extern void proc_threads_destroyed(process_t *prp, struct sigevent *evp);

void init_vm_ops(void)
{
    vm_ops->pagesize = privateptr->pagesize;
    vm_ops->mmap = mm_mmap;
    vm_ops->munmap = mm_munmap;
    vm_ops->vaddr_to_memobj = mm_vaddr_to_memobj;
    vm_ops->vaddrinfo = mm_vaddrinfo;
    vm_ops->mcreate = mm_mcreate;
    vm_ops->mdestroy = mm_mdestroy;
    vm_ops->as = as_switch;
    vm_ops->map_xfer = mm_map_xfer;

    /* The one proc hook the kernel termination path needs. */
    proc_hooks->proc_threads_destroyed = proc_threads_destroyed;
}
