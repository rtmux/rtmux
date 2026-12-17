/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Post-boot launch of roottask, the first U-mode server recorded in initramfs.
 * The boot CPU returns to idle() once its thread is queued.
 */

#include <core/globals.h>
#include <module/initramfs-elf.h>
#include <stdbool.h>
#include <stdatomic.h>
#include "as.h" /* full address_t + cpu_mm_as */
#include <sys/storage.h>
#include <sys/rtmux-core.h> /* ROOTTASK_PID */
#include <paging.h>
#include <cpu-inline.h>

static const char *initramfs_basename(const char *name)
{
    const char *base = name;

    for (const char *p = name; *p; p++)
        if (*p == '/')
            base = p + 1;
    return base;
}

/* Load roottask, build its process (taking the ROOTTASK_PID slot from
 * kernel_threads_prp, which keeps owning the idle threads) and first thread,
 * and ready() it; kernel_exit/sret then lands at its _start in U-mode. No
 * argv/auxv frame: its crt0 reads the boot command line from the syspage.
 */
static void ksys_start_roottask_umode(void)
{
    static atomic_bool roottask_launch_started;
    struct initramfs_module *server_m = NULL;

    if (atomic_exchange_explicit(&roottask_launch_started, true,
                                 memory_order_acq_rel))
        return;

    /* Roottask is a static ET_EXEC linked at RTMUX_ROOTTASK_UADDR_BASE. */
    for (int i = 0; i < initramfs_nmodules; i++) {
        const char *bn = initramfs_basename(initramfs_modules[i].name);
        if (initramfs_modules[i].type == RTMUX_TYPE_EXEC &&
            !strcmp(bn, "roottask")) {
            server_m = &initramfs_modules[i];
            break;
        }
    }
    if (!server_m)
        crash_halt("No roottask EXEC in initramfs\n");

    server_m->entry = initramfs_elf_load_roottask(
        (const void *) server_m->load_base, server_m->load_size, server_m->name,
        server_m);
    if (server_m->entry == 0)
        crash_halt("initramfs_elf_load_roottask failed\n");
    if (!server_m->pgdir)
        crash_halt(
            "first-server post-load state invalid "
            "(pgdir=%p entry=%lx)\n",
            server_m->pgdir, (unsigned long) server_m->entry);

    process_t *prp;
    if (!(prp = object_alloc(NULL, &process_souls)))
        crash_halt("roottask launch: process_souls alloc failed\n");

    /* Same init as kext_process_create; before any kcall sees this prp. */
    kspinlock_init(&prp->vec_slock, LOCK_CLASS_PROCVEC, "process_t.vec_slock");
    vector_set_lock(&prp->threads, &prp->vec_slock);
    vector_set_lock(&prp->chancons, &prp->vec_slock);
    vector_set_lock(&prp->fdcons, &prp->vec_slock);
    vector_set_lock(&prp->timers, &prp->vec_slock);
    prp->pin_count = 0;
    if (rtmux_cap_table_init(&prp->endpoint_caps, prp->endpoint_cap_slots,
                             RTMUX_PROCESS_ENDPOINT_CAP_SLOTS) != EOK)
        crash_halt("roottask launch: endpoint cap table init failed\n");
    address_t *adp = _scalloc(sizeof(address_t));
    if (!adp)
        crash_halt("roottask launch: address_t alloc failed\n");

    adp->cpu.pgdir = server_m->pgdir;
    adp->cpu.ptroot_paddr = PTR_TO_PHYS(server_m->pgdir);
    adp->cpu.asid = 0;
    prp->memory = adp;

    /* The "safe as" for set_safe_as(): kernel_threads_prp has no memory, so
     * IPI_TLB_SAFE needs a real pgdir to detach a hart from a dying as.
     */
    roottask_prp = prp;
    prp->cred = kernel_threads_prp->cred; /* share kernel cred */
    /* Unlocked bump: single-threaded early boot, no cred_set can race. */
    prp->cred->links++;
    prp->seq = 1;
    prp->boundary_addr = VM_KERN_SPACE_BOUNDARY;
    prp->flags = RTMUX_FLG_PROC_LOADING | RTMUX_FLG_PROC_NOZOMBIE;

    /* Roottask still hosts coresrv/namesrv, so it gets every capability. */
    prp->priv_caps = RTMUX_PRIV_CAP_ALL;
    prp->default_dpp = kernel_threads_prp->default_dpp;

    /* Without the rlimits RLIMIT_NTHR is 0 and every pthread_create fails. */
    for (int i = 0; i < RLIM_NLIMITS; i++) {
        prp->rlimit_vals_soft[i] = kernel_threads_prp->rlimit_vals_soft[i];
        prp->rlimit_vals_hard[i] = kernel_threads_prp->rlimit_vals_hard[i];
    }
    prp->max_cpu_time = kernel_threads_prp->max_cpu_time;
    snap_time(&prp->start_time, 1);

    /* Install roottask at process_vector[ROOTTASK_PID], evicting the kernel
     * pseudo-process (which stays alive: idle threads point at it directly).
     * The pid must match: SYNC_OWNER() in a kernel-locked mutex is compared
     * against TLS->__owner by libc's unlock, and connect_attach(0,
     * ROOTTASK_PID, ...) and getpid() must resolve to roottask.
     */
    prp->pid = ROOTTASK_PID;
    /* pgrp/session state lives in root_process_t; roottask owns that policy. */
    {
        void *evicted = vector_rem(&process_vector, ROOTTASK_PID);
        if (evicted != kernel_threads_prp)
            crash_halt(
                "ksys_start_roottask_umode: process_vector[%d] was %p, "
                "expected kernel_threads_prp (%p)\n",
                ROOTTASK_PID, evicted, (void *) kernel_threads_prp);
        if (vector_add(&process_vector, prp, ROOTTASK_PID) != ROOTTASK_PID)
            crash_halt(
                "ksys_start_roottask_umode: cannot install roottask "
                "at process_vector[%d]\n",
                ROOTTASK_PID);
    }

    thread_t *thp;
    if (!(thp = object_alloc(NULL, &thread_souls)))
        crash_halt("roottask launch: thread_souls alloc failed\n");
    memset(thp, 0, sizeof(*thp));

    int tid = vector_add_grow(&prp->threads, thp, 0, &prp->vec_slock);
    if (tid != 0)
        crash_halt("roottask launch: cannot install thread at tid 0\n");

    thp->process = prp;
    thp->as_prp = prp;
    thp->state = STATE_DEAD; /* ready() does the transition */
    thp->policy = SCHED_RR;
    thp->dpp = thp->orig_dpp = prp->default_dpp;
    thread_init_prio(thp, 10); /* roottask base prio */
    /* A cleared runmask bit means "may run on this CPU": 0 = any CPU. */
    thp->runmask = thp->default_runmask = 0;
    thp->type = TYPE_THREAD;

    /* No RTMUX_FLG_THR_WAAA: thread_specret would try to get a stack from
     * roottask itself (not yet running), unready() the thread, and sret back
     * into idle(), relaunching roottask forever. The register context is
     * already complete, so there is nothing for it to do.
     */
    thp->flags = RTMUX_FLG_THR_NOMULTISIG | RTMUX_FLG_THR_ALLOCED_STACK;
    thp->start_time = prp->start_time;
    thp->tid = 0;

    /* Kernel SP for the trap window before __kcall_dispatch switches stacks. */
    void *kstack = _scalloc(KSYS_STACK_NBYTES);
    if (!kstack)
        crash_halt("roottask launch: kernel-stack alloc failed\n");
    cpu_thread_init(NULL, thp, 0);
    SETKSP(thp, STACK_INIT((uintptr_t) kstack, KSYS_STACK_NBYTES));

    thp->reg.pc = (uintptr_t) server_m->entry;
    SETREGSP(&thp->reg, server_m->user_sp);

    /* The loader prefilled a TLS block at the stack top; crt0 reads __tls() at
     * once. cpu_thread_enter_umode() copies un.lcl.tls into tp.
     */
    thp->un.lcl.tls = (struct _thread_local_storage *) server_m->tls_uva;

    /* Flip SPP=0 + scrub callee-saved gprs the loader populated. */
    cpu_thread_enter_umode(thp);

    /* As process_startup does: a PROC_LOADING process gets S-mode threads,
     * which cannot fetch roottask's PTE_U text.
     */
    PROC_FLG_CLR(prp, RTMUX_FLG_PROC_LOADING);

    /* crt0 takes its stack from a0 ("mv sp, a0"), not sp; the zero-filled stack
     * gives argc=0 and empty argv/envp.
     */
    thp->reg.gpr[RISCV_REG_A0] = (uintptr_t) server_m->user_sp;

    /* The scheduler picks nothing until the SMP dispatch gate is open, and
     * roottask cannot open it before it runs; its own SMP bring-up later wakes
     * the APs.
     */
    {
        extern int smp_dispatch_enabled;
        smp_dispatch_enabled = 1;
    }

    /* kernel_exit calls vm_ops->as() on every switch. */
    {
        extern void as_switch(process_t *, process_t **);
        vm_ops->as = as_switch;
    }

    ready(thp);
}


/* Returns to idle() once the roottask thread is queued. */
void ksys_start_roottask(void)
{
    ksys_start_roottask_umode();
}
