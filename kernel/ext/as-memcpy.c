/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Cross-as copy and page writes on roottask's behalf. kernel_exit forces as_prp
 * back to roottask on every U-mode return, so roottask cannot reach a foreign
 * user VA itself. roottask_buf must be a kernel-direct-map VA, present in every
 * pgdir through the shared kernel L2 entries; roottask's own U-VA would not
 * survive the satp swap.
 */

#include <core/globals.h>

/* page-merge.h's compare-and-swap: one LR/SC pair, never retried here (GCC's
 * weak __atomic_compare_exchange_n still loops on a failed SC). Interrupts are
 * off around the pair: neither a same-hart store nor an sret has to break an LR
 * reservation.
 */
static inline int page_merge_cas(uint64_t *word, uint64_t *cur, uint64_t want)
{
    unsigned long sie = interrupt_save();
    unsigned long failed = 1;
    uint64_t seen;

    __asm__ volatile(
        "   lr.d %0, (%2)\n"
        "   bne %0, %3, 1f\n"
        "   sc.d %1, %4, (%2)\n"
        "1:"
        : "=&r"(seen), "+&r"(failed)
        : "r"(word), "r"(*cur), "r"(want)
        : "memory");
    interrupt_restore(sie);
    *cur = seen;
    return !failed;
}
#define PAGE_MERGE_CAS page_merge_cas
#include "page-merge.h"

struct kcall_args_as_memcpy {
    pid_t target_pid;
    void *target_va;    /* user VA in target's as */
    void *roottask_buf; /* kernel-direct-map VA */
    size_t len;
    int direction; /* 0 = read from target, 1 = write to target */
};

#define AS_MEMCPY_FROM_TARGET 0
#define AS_MEMCPY_TO_TARGET 1

extern int xfer_memcpy(void *dst, const void *src, size_t len);
extern int pa_sysram_contains(paddr_t start, paddr_t len);

/* Copy between roottask's buffer and a target process's user address space,
 * with xfer fault recovery under the target's satp.
 */
void kext_as_memcpy(void *data)
{
    struct kcall_args_as_memcpy *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *target_prp;
    process_t *saved_as_prp;
    unsigned cpu = get_cpunum();
    int status;

    /* kap is in roottask's U-VA, gone after the satp swap: snapshot it. */
    pid_t target_pid_l = kap->target_pid;
    void *target_va_l = kap->target_va;
    void *roottask_buf_l = kap->roottask_buf;
    size_t len_l = kap->len;
    int direction_l = kap->direction;

    /* Defensive: the slot must not become a way to read kernel memory. */
    if (direction_l != AS_MEMCPY_FROM_TARGET &&
        direction_l != AS_MEMCPY_TO_TARGET) {
        SETKSTATUS(act, EINVAL);
        return;
    }
    if ((uintptr_t) target_va_l >= KERNEL_VIRT_BASE ||
        (uintptr_t) roottask_buf_l < KERNEL_VIRT_BASE) {
        SETKSTATUS(act, EINVAL);
        return;
    }
    if (len_l == 0) {
        SETKSTATUS(act, EOK);
        return;
    }

    /* Range ends: target_va + len stays in the user half (which also rules out
     * its wrap) and roottask_buf + len does not wrap.
     */
    if (len_l > KERNEL_VIRT_BASE - (uintptr_t) target_va_l ||
        (uintptr_t) roottask_buf_l + len_l < (uintptr_t) roottask_buf_l) {
        SETKSTATUS(act, EINVAL);
        return;
    }

    target_prp = lookup_pid_rcu(target_pid_l);
    if (!target_prp) {
        rcu_read_unlock(&process_rcu);
        SETKSTATUS(act, ESRCH);
        return;
    }
    status = process_pin(target_prp);
    rcu_read_unlock(&process_rcu);
    if (status != EOK) {
        SETKSTATUS(act, status);
        return;
    }

    saved_as_prp = pcpu_array[cpu].pc_as_prp;
    vm_ops->as(target_prp, &pcpu_array[cpu].pc_as_prp);

    if (direction_l == AS_MEMCPY_FROM_TARGET) {
        status = xfer_memcpy(roottask_buf_l, target_va_l, len_l);
    } else {
        status = xfer_memcpy(target_va_l, roottask_buf_l, len_l);
    }

    vm_ops->as(saved_as_prp, &pcpu_array[cpu].pc_as_prp);
    process_unpin(target_prp);

    SETKSTATUS(act, status ? EFAULT : EOK);
}

/* Zero len bytes of physical memory at paddr, for roottask, which cannot write
 * the PTE_U=0 direct map. The range must lie in one sysram block (no MMIO or
 * RAM kept from the allocator); ownership is not checked, so a holder of
 * RTMUX_PRIV_CAP_PA can zero any sysram page.
 *
 * A page at a time, for XFER_BUDGET_US per call at most: the call stops early
 * when the budget is spent or a preemption is pending, leaving paddr and len at
 * the rest for the caller to call again.
 */
struct kcall_args_kpage_zero {
    paddr_t paddr;
    size_t len;
};

#define KZERO_PIECE 4096u /* one page between looks at the clock */

void kext_kpage_zero(void *data)
{
    struct kcall_args_kpage_zero *kap = data;
    struct kcall_args_kpage_zero a = *kap; /* roottask memory: read once */
    thread_t *act = get_active_thread(get_cpunum());

    if (a.len == 0) {
        SETKSTATUS(act, EOK);
        return;
    }
    if (a.len > MEG(16) || a.paddr + a.len < a.paddr) { /* overflow */
        SETKSTATUS(act, EINVAL);
        return;
    }

    /* Refuse anything not entirely in one sysram block. */
    if (!pa_sysram_contains(a.paddr, a.len)) {
        SETKSTATUS(act, EINVAL);
        return;
    }

    if (inject_kpage_zero_fail(act)) {
        SETKSTATUS(act, EIO);
        return;
    }

    uint64_t deadline = r_time() + (uint64_t) XFER_BUDGET_US *
                                       (qtimeptr->cycles_per_sec / 1000000U);
    for (;;) {
        size_t n = a.len < KZERO_PIECE ? a.len : KZERO_PIECE;

        /* Per page, charged to the budget. */
        inject_kpage_zero_slow(act);
        memset((void *) ((uintptr_t) a.paddr + KERNEL_VIRT_BASE), 0, n);
        a.paddr += n;
        a.len -= n;
        if (!a.len || NEED_PREEMPT(act) ||
            (atomic_load_explicit(&act->async_flags, memory_order_relaxed) &
             (RTMUX_ATF_TIMESLICE | RTMUX_ATF_SMP_RESCHED)) ||
            (int64_t) (r_time() - deadline) >= 0)
            break;
    }
    *kap = a;
    SETKSTATUS(act, EOK);
}

/* Merge bytes into a page user mappings may be storing to (page-merge.h): each
 * byte at paddr still equal to its byte in base becomes the one in new; one
 * that differs is a store and stays. base or new NULL means zeros.
 *
 * The range lies in one 4 KiB page of one sysram block (ownership unchecked).
 * KMERGE_PIECE bytes at a time, each with at most KMERGE_TRIES compare-and-
 * swaps; after a piece that ran out, or with a preemption pending, the call
 * returns with the arguments at the rest for the caller to call again.
 */
struct kcall_args_kpage_merge {
    paddr_t paddr;
    const uint8_t *base;
    const uint8_t *new;
    size_t len;
};

#define KMERGE_PIECE 256u
#define KMERGE_TRIES (2 * KMERGE_PIECE / 8)

void kext_kpage_merge(void *data)
{
    struct kcall_args_kpage_merge *kap = data;
    struct kcall_args_kpage_merge a = *kap;
    thread_t *act = get_active_thread(get_cpunum());
    uint8_t base[KMERGE_PIECE], new[KMERGE_PIECE];

    if (a.len == 0) {
        SETKSTATUS(act, EOK);
        return;
    }
    if (a.len > __PAGESIZE - (a.paddr & (__PAGESIZE - 1)) ||
        !pa_sysram_contains(a.paddr, a.len) ||
        (uintptr_t) a.base >= KERNEL_VIRT_BASE - __PAGESIZE ||
        (uintptr_t) a.new >= KERNEL_VIRT_BASE - __PAGESIZE) {
        SETKSTATUS(act, EINVAL);
        return;
    }
    /* A merge with zeros is a zeroing, which a test can make fail. */
    if (!a.new && inject_kpage_zero_fail(act)) {
        SETKSTATUS(act, EIO);
        return;
    }

    for (;;) {
        size_t n = a.len < KMERGE_PIECE ? a.len : KMERGE_PIECE;
        size_t done;

        if ((a.base && xfer_memcpy(base, a.base, n)) ||
            (a.new && xfer_memcpy(new, a.new, n))) {
            *kap = a; /* the pieces before this one are merged */
            SETKSTATUS(act, EFAULT);
            return;
        }
        done = page_merge((void *) ((uintptr_t) a.paddr + KERNEL_VIRT_BASE),
                          a.base ? base : NULL, a.new ? new : NULL, n,
                          KMERGE_TRIES);
        a.paddr += done;
        a.base = a.base ? a.base + done : NULL;
        a.new = a.new ? a.new + done : NULL;
        a.len -= done;
        if (!a.len || done < n || NEED_PREEMPT(act) ||
            (atomic_load_explicit(&act->async_flags, memory_order_relaxed) &
             (RTMUX_ATF_TIMESLICE | RTMUX_ATF_SMP_RESCHED)))
            break;
    }
    *kap = a;
    SETKSTATUS(act, EOK);
}
