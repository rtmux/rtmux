/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * kext_as_memcpy — kcall slot __KSYS_PRIV_AS_MEMCPY.
 *
 * Cross-as memcpy performed on roottask's behalf. Roottask runs U-mode, and
 * kernel_exit forces as_prp back to roottask's own process on every U-mode
 * return (see arch/riscv/exit.c — the ROOTTASK_PID carve-out), so satp is never
 * redirected for roottask threads and roottask cannot read/write a foreign user
 * VA directly.
 *
 * This kernel extension does it on roottask's behalf:
 *
 *   1. Validate target_pid and the foreign VA.
 *   2. Switch satp to the target process's as.
 *   3. xfer_memcpy() with fault recovery via xfer_handlers.
 *   4. Restore roottask's as.
 *   5. Return EOK or EFAULT (or ESRCH/EPERM).
 *
 * Direction:
 *   AS_MEMCPY_FROM_TARGET — reads target_va in target's as,
 *                                writes roottask_buf (kernel-direct-map
 *                                or roottask U-VA at 0xc0000000+).
 *   AS_MEMCPY_TO_TARGET   — writes target_va in target's as,
 *                                reads roottask_buf.
 *
 * The roottask_buf must remain accessible after the satp swap:
 * kernel-direct-map VAs (kernel-half, PTE_U=1) are present in every pgdir via
 * the shared kernel L2 entries (see commit 3e53ea52); these are always safe.
 * Roottask's own U-VA at 0xc0000000+ is only present in roottask's own pgdir
 * and would NOT survive a satp swap to a different process — callers must use
 * kernel-direct-map buffers.
 */

#include <core/globals.h>

/* The compare-and-swap of page-merge.h: one LR/SC pair that is not tried again
 * here. GCC's __atomic_compare_exchange_n loops on a failed SC even when asked
 * for the weak form, for as long as another hart stores beside the word.
 * Interrupts are off around the pair: a store made on the same hart does not
 * have to break an LR reservation, and neither does the sret that returns to
 * the thread that makes it.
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

/* Public ABI for the kcall_args and direction enum. */
struct kcall_args_as_memcpy {
    pid_t target_pid;
    void *target_va;    /* user VA in target's as */
    void *roottask_buf; /* kernel-direct-map VA (roottask's
                         * own U-VA would not survive satp swap)
                         */
    size_t len;
    int direction; /* 0 = read from target, 1 = write to target */
};

/* Direction values — exposed to roottask via the wrapper header. */
#define AS_MEMCPY_FROM_TARGET 0
#define AS_MEMCPY_TO_TARGET 1

extern int xfer_memcpy(void *dst, const void *src, size_t len);
extern int pa_sysram_contains(paddr_t start, paddr_t len);

/* kext_as_memcpy — copy between roottask's buffer and a target process's user
 * address space.
 *
 * Switches satp to the target process's as, performs the copy with xfer fault
 * recovery, then restores roottask's as. Parameters:
 *   data : struct kcall_args_as_memcpy * (target_pid, target_va,
 *          roottask_buf, len, direction)
 * Sets the kcall status to EOK, EINVAL, ESRCH, or EFAULT.
 */
void kext_as_memcpy(void *data)
{
    struct kcall_args_as_memcpy *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    process_t *target_prp;
    process_t *saved_as_prp;
    unsigned cpu = get_cpunum();
    int status;

    /* Snapshot every kcall_args field BEFORE the satp swap. kap itself lives in
     * roottask's U-VA (roottask_mmap_anon_user region at L2[3]) and vanishes
     * the moment we switch to the target process's pgdir on line
     * "vm_ops->as(target_prp, ...)" below. Touching kap after the swap would
     * page-fault in S-mode (scause=13).
     */
    pid_t target_pid_l = kap->target_pid;
    void *target_va_l = kap->target_va;
    void *roottask_buf_l = kap->roottask_buf;
    size_t len_l = kap->len;
    int direction_l = kap->direction;

    /* Reject obviously invalid VAs. The caller is trusted only after priv_caps
     * validation, but a defensive check guards against the kernel extension
     * being co-opted to read kernel memory if a bug ever leaks the slot id.
     * target_va must be a user VA (< KERNEL_VIRT_BASE). roottask_buf must be a
     * kernel-direct-map VA (>= KERNEL_VIRT_BASE); a U-mode roottask buffer
     * would not survive the satp swap.
     */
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

    /* The END of each range must be checked too, not just the start. target_va
     * + len must stay in the user half (< KERNEL_VIRT_BASE); roottask_buf + len
     * must not wrap. The first test (len bounded by the gap to
     * KERNEL_VIRT_BASE) also rules out target_va wrap.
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

    /* Save current as, switch to target's as. */
    saved_as_prp = pcpu_array[cpu].pc_as_prp;
    vm_ops->as(target_prp, &pcpu_array[cpu].pc_as_prp);

    /* Cross-as copy with xfer fault recovery. xfer_memcpy installs
     * xfer_src_handlers and a setjmp; a fault on the user pointer longjmps back
     * with a non-zero status.
     */
    if (direction_l == AS_MEMCPY_FROM_TARGET) {
        status = xfer_memcpy(roottask_buf_l, target_va_l, len_l);
    } else {
        status = xfer_memcpy(target_va_l, roottask_buf_l, len_l);
    }

    /* Restore roottask's as before returning. */
    vm_ops->as(saved_as_prp, &pcpu_array[cpu].pc_as_prp);
    process_unpin(target_prp);

    SETKSTATUS(act, status ? EFAULT : EOK);
}


/* kext_kpage_zero — zero "len" bytes at the kernel-direct-map VA corresponding
 * to physical address "paddr". Companion to kext_as_memcpy: U-mode roottask
 * cannot write the kernel- direct-map (PTE_U=0), but the kernel-side body runs
 * in S-mode where it's directly addressable.
 *
 * Used by pq_init_run (servers/roottask/mem/mm-reference.c): after pa_alloc
 * hands roottask a fresh pa_quantum, roottask needs to zero the page before
 * exposing it to a user mapping.
 *
 * The range must lie within one sysram block, so the slot cannot zero MMIO or
 * RAM that startup kept out of the allocator (see pa_sysram_contains). It does
 * not check who owns the pages: a holder of RTMUX_PRIV_CAP_PA can zero any
 * sysram page, free or allocated. len is capped at MEG(16) as a defensive
 * safety net.
 *
 * A run of pages is zeroed a page at a time, for XFER_BUDGET_US per call at
 * most, as a message transfer is: the call stops early when the budget is spent
 * or a preemption is pending, and leaves paddr and len at the part not yet
 * zeroed, so the caller calls again until len is 0. No call holds the kernel
 * for more than the budget and one page.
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

        /* Debug-inject counts its delay in pages, so it runs for each one; the
         * delay is spent from this call's budget like the zeroing is.
         */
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


/* kext_kpage_merge — change bytes of a page that user mappings may be storing
 * to at the same time (page-merge.h): each of the "len" bytes at physical
 * address "paddr" that still equals its byte in "base" becomes the one in
 * "new", and one that does not is a store and stays. "base" or "new" may be
 * NULL, for zeros; otherwise they are roottask's own buffers.
 *
 * Used by roottask (servers/roottask/mem/as/msync.c) to bring a file's bytes
 * into a cached page, or to zero what the file lost, where it cannot take the
 * mappings' write access away first.
 *
 * The range lies within one 4 KiB page of one sysram block; as for
 * kext_kpage_zero, who owns the page is not checked. It is merged KMERGE_PIECE
 * bytes at a time, each piece with at most KMERGE_TRIES compare-and-swaps, the
 * ones that another hart's store makes fail included. After a piece that ran
 * out of them, or with a preemption pending, the call returns with paddr, base,
 * new and len at the part not yet merged, and the caller calls again until len
 * is 0.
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
