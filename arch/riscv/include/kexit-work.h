/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RTMUX_RISCV_KEXIT_WORK_H
#define RTMUX_RISCV_KEXIT_WORK_H

#include <core/globals.h>
#include <stdatomic.h>

/* Whether a kernel call's return to thp on cpu has work left that kernel_exit
 * settles before U-mode resumes: a special return (a kill's KILLSELF), an async
 * mark outside ignore (a resched, a cancel, a settle), an inline wake's
 * preemption, a departure left to settle, and, if clock, a timer due on the
 * boot hart. An interrupt taken in the call leaves only these marks. Called
 * with interrupts off, which they stay until the sret, so a later one is taken
 * in U-mode. A look only: kernel_exit takes the marks with acquire ordering.
 */
static inline bool kexit_work_pending(thread_t *thp, unsigned cpu,
                                      unsigned ignore, bool clock)
{
    return (thp->flags & RTMUX_FLG_THR_SPECRET_MASK) ||
           (atomic_load_explicit(&thp->async_flags, memory_order_relaxed) &
            ~ignore) ||
           pcpu_array[cpu].pc_pending_preempt_prio > thp->priority ||
           atomic_load_explicit(&prio_defer_pending[cpu],
                                memory_order_relaxed) ||
           (clock && clock_catch_up_due(cpu));
}

#endif /* RTMUX_RISCV_KEXIT_WORK_H */
