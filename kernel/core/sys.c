/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <core/call-table.h>

ksys_call_t *ksys_call_table[] = {MK_KSYSTABLE(ksys)};

const int ksys_call_entry_num = NUM_ELTS(ksys_call_table);

int kdecl ksys_bad(thread_t *act, struct kcall_args_null *kap)
{
    (void) act;
    (void) kap;
    return ENOSYS;
}

/* SysCpupageGet (slot 7): reads only boot-time globals and this CPU's page. */
int kdecl ksys_sys_cpupage_get(thread_t *act,
                               struct kcall_args_sys_cpupage_get *kap)
{
    intptr_t status;

    if (kap->index == CPUPAGE_ADDR) {
        status = (intptr_t) privateptr->user_cpupageptr;
    } else if (kap->index == CPUPAGE_SYSPAGE) {
        status = (intptr_t) privateptr->user_syspageptr;
    } else if (kap->index >= 0 && kap->index < CPUPAGE_MAX) {
        intptr_t *cpupage = (intptr_t *) cpupageptr[get_cpunum()];

        status = cpupage[kap->index];
    } else {
        return EINVAL;
    }
    SETKSTATUS(act, status);
    return ENOERROR;
}

/* SysCpupageSet (slot 8): set the PLS pointer (last writer wins among the
 * process's threads) and clear this CPU's pc_active_prp so kernel_exit reloads
 * it.
 */
int kdecl ksys_sys_cpupage_set(thread_t *act,
                               struct kcall_args_sys_cpupage_set *kap)
{
    process_t *prp;

    if (kap->index != CPUPAGE_PLS) {
        return EINVAL;
    }

    act->process->pls = (void *) kap->value;

    prp = pcpu_array[get_cpunum()].pc_active_prp;
    if (prp && debug_detach_brkpts) {
        /* One load: a detach on another hart can clear the pointer between two,
         * and frees the object only after this call leaves the kernel.
         */
        debug_t *dep = __atomic_load_n(&prp->debugger, __ATOMIC_ACQUIRE);

        if (dep)
            debug_detach_brkpts(dep);
    }

    pcpu_array[get_cpunum()].pc_active_prp = 0;

    return EOK;
}
