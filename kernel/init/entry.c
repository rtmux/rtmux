/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <sys/storage.h>
#include <paging.h>

static char *local_envv[16];

/* Initialize kernel state derived from the syspage. */
static void syspage_init()
{
    unsigned i;
    struct cpupage_entry *cpupage;
    struct kdebug_callback *kdcall;

    _syspage_ptr->num_cpu =
        (uint16_t) min_uint((unsigned) PROCESSORS_MAX, _syspage_ptr->num_cpu);
    num_processors = _syspage_ptr->num_cpu;

    __cpu_flags = SYSPAGE_ENTRY(cpuinfo)->flags;

    privateptr = SYSPAGE_ENTRY(system_private);

    if ((kdcall = privateptr->debug_call)) {
        kdextra = kdcall->extra;
    }

    /* Startup recorded kern_cpupageptr as a PA. */
    _cpupage_ptr = cpupage =
        (struct cpupage_entry *) ((uintptr_t) privateptr->kern_cpupageptr +
                                  KERNEL_VIRT_BASE);
    cpupage->tls = &intr_tls;
    {
        extern unsigned hart_ids[];
        extern unsigned board_smp_num_cpu(void);

        /* board.c put the boot hart at hart_ids[0], so it is logical CPU 0.
         * With -P N the harts past N-1 are never started.
         */
        boot_cpunum = 0;
        for (unsigned k = num_processors; k < board_smp_num_cpu(); k++)
            kprintf("smp: hart %u parked: no logical CPU slot (-P %u)\n",
                    hart_ids[k], num_processors);

#ifdef CONFIG_MONITORING_KTHREAD

        /* Reserve the last hart for the monitoring kthread; the rest of the
         * kernel never sees it.
         */
        if (num_processors >= 2) {
            monitor_hart_id = hart_ids[num_processors - 1];
            num_processors--;
        }
#endif

        for (i = 0; i < num_processors; ++i) {
            cpupageptr[i] = cpupage;
            cpupage->syspage = privateptr->user_syspageptr;
            cpupage->cpu = i;
            cpupage =
                (void *) ((uint8_t *) cpupage + privateptr->cpupage_spacing);

            /* Stamp before the AP starts: get_cpunum() reads PC_CPU(tp). */
            pcpu_array[i].pc_cpu = i;
        }
    }

    /* User-accessible kcall trampoline: cpu_force_thread_destroyall points a
     * U-mode thread's PC here so that sret executes the ecall.
     */
    kcallptr = (void *) RTMUX_KCALL_UADDR;

    qtimeptr = SYSPAGE_ENTRY(qtime);

    intrinfoptr = SYSPAGE_ENTRY(intrinfo);
    intrinfo_num = _syspage_ptr->intrinfo.entry_size / sizeof(*intrinfoptr);

    cpu_syspage_init();
}

/* Called by startup_entry() once on the high VA; sysp is a PA. */
void kernel_entry(struct syspage_entry *sysp)
{
    _syspage_ptr =
        (struct syspage_entry *) ((uintptr_t) sysp + KERNEL_VIRT_BASE);

    syspage_init();

    set_inkernel_init(INKERNEL_NOW | INKERNEL_LOCK);

    if (qtimeptr->rr_interval_mul != 0) {
        rr_interval_mul = qtimeptr->rr_interval_mul;
    }

    kernel_init(_argc, _argv, local_envv);
}
