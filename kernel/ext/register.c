/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Startup registration from roottask. The kernel cannot fetch from roottask
 * text (PTE_U=1), so proc_hooks stays the kernel table from init_vm_ops(); only
 * scalar state is imported.
 */

#include <core/globals.h>

extern void **roottask_stack_cache;
extern size_t roottask_stack_size;

/* Import proc_stack_code from roottask's proc_hooks_t (may be NULL). */
void kext_register_proc_hooks(void *data)
{
    thread_t *act = get_active_thread(get_cpunum());
    const proc_hooks_t *src = data;

    if (src) {
        proc_hooks->proc_stack_code = src->proc_stack_code;
    }
    SETKSTATUS(act, EOK);
}

struct kcall_args_register_pool_stack {
    void *vaddr;
    size_t size;
};

/* Push a roottask-owned stack page onto roottask_stack_cache. satp is
 * roottask's and SUM is on, so linking through the page's first word is legal
 * and touches only memory roottask owns.
 */
void kext_register_pool_stack(void *data)
{
    struct kcall_args_register_pool_stack *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    void **stk;

    if (!kap->vaddr || kap->size == 0 ||
        (uintptr_t) kap->vaddr >= KERNEL_VIRT_BASE) {
        SETKSTATUS(act, EINVAL);
        return;
    }

    kspinlock_lock(&roottask_stack_slock);

    /* roottask_stack_alloc keys cache hits on size equality. */
    if (roottask_stack_size == 0)
        roottask_stack_size = kap->size;
    else if (roottask_stack_size != kap->size) {
        kspinlock_unlock(&roottask_stack_slock);
        SETKSTATUS(act, EINVAL);
        return;
    }

    stk = (void **) kap->vaddr;
    *stk = roottask_stack_cache;
    roottask_stack_cache = stk;

    kspinlock_unlock(&roottask_stack_slock);
    SETKSTATUS(act, EOK);
}
