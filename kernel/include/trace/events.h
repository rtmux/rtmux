/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* trace/events.h Trace data structures and definitions */

#ifndef __KERTRACE_H_INCLUDED

#ifndef __TYPES_H_INCLUDED
#include <sys/types.h>
#endif
#ifndef _STDDEF_H_INCLUDED
#include <stddef.h>
#endif
#ifndef __TRACE_H_INCLUDED
#include <sys/trace.h>
#endif

typedef struct {
    uint32_t time_off;
    uint32_t data_emitted; /* Data has been emitted */
    uint32_t di;           /* Byte offset filled */
    union {
        uint32_t idata[2];
        char cdata[8];
    } data;
} trace_state_t;

int em_event(tracebuf_t *);


/* Getting/setting events/classes */
#define _TRACE_ROUND_UP(n) (((n) & 3) ? (((n) >> 2) + 1) : ((n) >> 2))
#define _TRACE_SET_STRUCT(c, st) \
    ((c) &= ~(uint32_t) (0x3u << 30), (c) |= (uint32_t) (st))
#define _TRACE_MAKE_CODE(c, f, cl, e) \
    (((uint32_t) (c) << 24) | (uint32_t) (f) | (uint32_t) (cl) | (uint32_t) (e))


/* platform dependent pointer argument access and clock_cycles() ret. */
#define _TRACE_CLOCK_MSB (1 ^ _TRACE_CLOCK_SWAP)
#define _TRACE_CLOCK_LSB (0 ^ _TRACE_CLOCK_SWAP)

#include <arch/ktrace.h>

#define _TRACEDATANUM (2)

/* Kernel-formatted name buffers, and the cap on a caller payload's copy. */
#define _TRACE_MAX_STR_SIZE (128)
#define TRACE_USRSTR_MAX 256
#define _TRACE_MAX_SMP_CPU_NUM (64)

#define _TRACE_ENTER_CALL (0x00000001U << 0)
#define _TRACE_EXIT_CALL (0x00000001U << 1)
#define _TRACE_CALL_ARG_WIDE (0x00000001U << 2)
#define _TRACE_CALL_RET_WIDE (0x00000001U << 3)

#define _TRACE_ENTER_SYSTEM (0x00000001U << 0)
#define _TRACE_SYSTEM_ARG_WIDE (0x00000001U << 1)

#define _TRACE_ENTER_COMM (0x00000001U << 0)
#define _TRACE_COMM_ARG_WIDE (0x00000001U << 1)

/* Trace-format argument slots are 32 bits, so consumers see a pointer's low 32
 * bits only (trace arguments are ids, not pointers to dereference). Use these
 * instead of bare casts at the trace boundary only, keeping the truncation
 * greppable and warning-free.
 */
#define TRACE_PACK_INT(p) ((uintptr_t) (p))

#define _TRACE_THREAD_ARG_WIDE (0x80000000U)

#define _TRACE_ENTER_INT (0x00000001U << 0)
#define _TRACE_EXIT_INT (0x00000001U << 1)

#define _TRACE_ENTER_USER (0x00000001U << 0)


#define _TRACE_INT_LEV(l)                                                \
    ((uint32_t) ((TRACE_PACK_INT(l) - TRACE_PACK_INT(interrupt_level)) / \
                 sizeof(struct interrupt_level)))
#define _TRACE_INT_NUM(l)                                                      \
    (((struct interrupt_level *) (l))->info->vector_base + _TRACE_INT_LEV(l) - \
     ((struct interrupt_level *) (l))->level_base)

#if defined(CONFIG_INSTRUMENTATION)

/* enter/exit states/arguments control macros */
#define _TRACE_GETSYSCALL(c) ((c) & 0xff)
#define _TRACE_NOARGS(thp) (thp)->syscall |= (0x1 << 10)
#define _TRACE_COMM_IPC_EXIT (0x4000)

/* Low 32 bits of p->m, or 0 for a NULL p. */
#define _TRACE_DER_PTR(p, m) ((p) ? (uint32_t) (uintptr_t) (p)->m : 0u)

#define _TRACE_PIDTID(a, p, t)                                           \
    (!(trace_masks.p) ||                                                 \
     ((trace_masks.p) == (uint32_t) _TRACE_DER_PTR((a)->process, pid) && \
      (!(trace_masks.t) || (trace_masks.t) == ((uint32_t) (a)->tid + 1))))

#define _TRACE_THPTID(a, n) _TRACE_PIDTID(a, thread_pid[n], thread_tid[n])
#define _TRACE_VTHPTID(a, n) _TRACE_PIDTID(a, vthread_pid[n], vthread_tid[n])
#define _TRACE_IPCPTID(a, e) _TRACE_PIDTID(a, comm_pid[e], comm_tid[e])

/* t may be a thread or a vthread. */
#define _TRACE_TH_EMIT_STATE(t, s)                     \
    if (TYPE_MASK(t->type) == TYPE_VTHREAD) {          \
        if (trace_masks.vth_mask & RTMUX_TRACE_VTH##s) \
            vth_em_st(t, STATE_##s);                   \
    } else {                                           \
        if (trace_masks.th_mask & RTMUX_TRACE_TH##s)   \
            th_em_st(t, STATE_##s, get_cpunum());      \
    }

#define _TRACE_TH_EMIT_CREATE(t)                                        \
    if (TYPE_MASK(t->type) == TYPE_VTHREAD) {                           \
        if (trace_masks.vth_mask & RTMUX_TRACE_VTHCREATE)               \
            vth_em_cd(t, _TRACE_THREAD_CREATE, _TRACE_PR_TH_CREATE_VT); \
    } else {                                                            \
        if (trace_masks.th_mask & RTMUX_TRACE_THCREATE)                 \
            th_em_cd(t, _TRACE_THREAD_CREATE, _TRACE_PR_TH_CREATE_T);   \
    }

#define _TRACE_TH_EMIT_DESTROY(t)                                         \
    if (TYPE_MASK(t->type) == TYPE_VTHREAD) {                             \
        if (trace_masks.vth_mask & RTMUX_TRACE_VTHDESTROY)                \
            vth_em_cd(t, _TRACE_THREAD_DESTROY, _TRACE_PR_TH_DESTROY_VT); \
    } else {                                                              \
        if (trace_masks.th_mask & RTMUX_TRACE_THDESTROY)                  \
            th_em_cd(t, _TRACE_THREAD_DESTROY, _TRACE_PR_TH_DESTROY_T);   \
    }

#define _TRACE_TH_EMIT_STATE_ONCPU(t, s, c)         \
    if (trace_masks.th_mask & (0x00000001U << (s))) \
        th_em_st(t, s, c);
#define _TRACE_TH_EMIT_ANY_STATE(t, s)              \
    if (trace_masks.th_mask & (0x00000001U << (s))) \
        th_em_st(t, s, get_cpunum());
#define _TRACE_TH_EMIT_NAME(t)                             \
    if (trace_masks.pr_mask & RTMUX_TRACE_PROCTHREAD_NAME) \
        th_em_name(t);
#define _TRACE_PR_EMIT_CREATE(p)                      \
    if (trace_masks.pr_mask & RTMUX_TRACE_PROCCREATE) \
        pr_em_create(p, (p)->pid);
#define _TRACE_PR_EMIT_DESTROY(p, id)                  \
    if (trace_masks.pr_mask & RTMUX_TRACE_PROCDESTROY) \
        pr_em_destroy(p, id);
#define _TRACE_PR_EMIT_CREATE_NAME(p)                      \
    if (trace_masks.pr_mask & RTMUX_TRACE_PROCCREATE_NAME) \
        pr_em_create_name(p);
#define _TRACE_EMIT_CONTROL_TIME(m, l)                      \
    if (trace_masks.control_mask & RTMUX_TRACE_CONTROLTIME) \
        time_em(m, l);
#define _TRACE_COMM_EMIT_SMSG(a, c, i)                                    \
    if (trace_masks.comm_mask[RTMUX_TRACE_COMM_SMSG] & _TRACE_ENTER_COMM) \
        comm_em(a, c, i, RTMUX_TRACE_COMM_SMSG);
#define _TRACE_COMM_EMIT_SNOTIFICATION(a, c, s, p)              \
    if (trace_masks.comm_mask[RTMUX_TRACE_COMM_SNOTIFICATION] & \
        _TRACE_ENTER_COMM)                                      \
        comm_em(a, c, s, RTMUX_TRACE_COMM_SNOTIFICATION);
#define _TRACE_COMM_EMIT_SNOTIFICATION_EV(c, p, s, e) \
    if (trace_masks.comm_mask[e] & _TRACE_ENTER_COMM) \
        comm_exe_em((c), (uint32_t) (s), (e));
#define _TRACE_COMM_EMIT_REPLY(a, c, i)                                    \
    if (trace_masks.comm_mask[RTMUX_TRACE_COMM_REPLY] & _TRACE_ENTER_COMM) \
        comm_em(a, c, i, RTMUX_TRACE_COMM_REPLY);
#define _TRACE_COMM_EMIT_ERROR(a, c, i)                                    \
    if (trace_masks.comm_mask[RTMUX_TRACE_COMM_ERROR] & _TRACE_ENTER_COMM) \
        comm_em(a, c, i, RTMUX_TRACE_COMM_ERROR);
#define _TRACE_COMM_EMIT_SNOTIFICATION_EXE(c, s, p) \
    _TRACE_COMM_EMIT_SNOTIFICATION_EV(c, p, s,      \
                                      RTMUX_TRACE_COMM_SNOTIFICATION_EXE)
#define _TRACE_COMM_EMIT_SNOTIFICATION_DIS(c, s, p) \
    _TRACE_COMM_EMIT_SNOTIFICATION_EV(c, p, s,      \
                                      RTMUX_TRACE_COMM_SNOTIFICATION_DIS)
#define _TRACE_COMM_EMIT_SNOTIFICATION_DEA(c, s, p) \
    _TRACE_COMM_EMIT_SNOTIFICATION_EV(c, p, s,      \
                                      RTMUX_TRACE_COMM_SNOTIFICATION_DEA)
#define _TRACE_COMM_EMIT_SNOTIFICATION_UN(c, s, p) \
    _TRACE_COMM_EMIT_SNOTIFICATION_EV(c, p, s,     \
                                      RTMUX_TRACE_COMM_SNOTIFICATION_UN)
#define _TRACE_COMM_EMIT_SNOTIFICATION_QUN(s, p)  \
    _TRACE_COMM_EMIT_SNOTIFICATION_EV(NULL, p, s, \
                                      RTMUX_TRACE_COMM_SNOTIFICATION_QUN)
#define _TRACE_COMM_IPC_RET(a) (a->syscall |= _TRACE_COMM_IPC_EXIT)

#define _TRACE_SYS_EMIT_ADDRESS(thp, vaddr)                \
    if (trace_masks.system_mask[RTMUX_TRACE_SYS_ADDRESS] & \
        _TRACE_ENTER_SYSTEM)                               \
        trace_emit_address((thp), (uint32_t) (uintptr_t) (vaddr));
#define _TRACE_SYS_EMIT_PI_BOOST(thp, oldp, newp)           \
    if (trace_masks.system_mask[RTMUX_TRACE_SYS_PI_BOOST] & \
        _TRACE_ENTER_SYSTEM)                                \
        trace_emit_pi_boost((thp), (oldp), (newp));

/* Interrupt-to-IST latency hooks: trap-side claim to interrupt_wait return. */
#define _TRACE_IRQ_CLAIM(lp, itp) trace_emit_irq_claim((lp), (itp))
#define _TRACE_IST_DISPATCH(itp, thp) trace_emit_ist_dispatch((itp), (thp))

/* Per-kcall cost: the dispatcher brackets the handler and emits the span in one
 * exit event, keeping the ring's lock outside the window. The span is in
 * cpu_clock_ticks() (time CSR), which qtimeptr->cycles_per_sec converts.
 *
 * num < __KSYS_BAD was checked before dispatch, so the mask index is in range.
 * pid and tid are taken before the clock starts, because a self-reap kcall
 * frees the thread_t and still returns. _TRACE_KCALL_TICKS comes last, so the
 * span is the handler alone.
 */
#define _TRACE_KCALL_ARMED(num) \
    (trace_masks.ksys_call_masks[num] & _TRACE_EXIT_CALL)

/* Full-width pid and tid+1: the SETCLASSPID / SETEVENTPID filters compare a
 * whole pid_t (live pids exceed 16 bits), so trace_emit_kcall packs them into
 * d1 only after filtering.
 */
#define _TRACE_KCALL_PID(thp) \
    (((thp) && (thp)->process) ? (uint32_t) (thp)->process->pid : 0U)
#define _TRACE_KCALL_TID(thp) (((thp)) ? (uint32_t) (thp)->tid + 1U : 0U)
#define _TRACE_KCALL_TICKS(armed) ((armed) ? cpu_clock_ticks() : 0ULL)

/* End the span before rechecking the mask. The check narrows the window for a
 * class change, but cannot distinguish two captures that both enable the same
 * call.
 */
#define _TRACE_KCALL_EMIT(pid, tid, num, t0)                       \
    do {                                                           \
        if (t0) {                                                  \
            uint64_t t1_ = cpu_clock_ticks();                      \
                                                                   \
            if (_TRACE_KCALL_ARMED(num))                           \
                trace_emit_kcall((pid), (tid), (num), t1_ - (t0)); \
        }                                                          \
    } while (0)

#else

#define _TRACE_TH_EMIT_CREATE(t)
#define _TRACE_TH_EMIT_DESTROY(t)
#define _TRACE_TH_EMIT_NAME(t)
#define _TRACE_TH_EMIT_STATE(t, s)
#define _TRACE_TH_EMIT_ANY_STATE(t, s)
#define _TRACE_PR_EMIT_CREATE(p)
#define _TRACE_PR_EMIT_CREATE_NAME(p)
#define _TRACE_PR_EMIT_DESTROY(p, id)
#define _TRACE_EMIT_CONTROL_TIME(m, l)
#define _TRACE_COMM_EMIT_SMSG(a, c, i)
#define _TRACE_COMM_EMIT_SNOTIFICATION(a, c, s, p)
#define _TRACE_COMM_EMIT_SNOTIFICATION_EXE(c, s, p)
#define _TRACE_COMM_EMIT_SNOTIFICATION_DIS(c, s, p)
#define _TRACE_COMM_EMIT_SNOTIFICATION_DEA(c, s, p)
#define _TRACE_COMM_EMIT_SNOTIFICATION_UN(c, s, p)
#define _TRACE_COMM_EMIT_SNOTIFICATION_QUN(s, p)
#define _TRACE_COMM_EMIT_REPLY(a, c, i)
#define _TRACE_COMM_EMIT_ERROR(a, c, i)
#define _TRACE_COMM_IPC_RET(a)
#define _TRACE_NOARGS(c)
#define _TRACE_GETSYSCALL(c) (c)
#define _TRACE_SYS_EMIT_ADDRESS(thp, vaddr)
#define _TRACE_SYS_EMIT_PI_BOOST(thp, oldp, newp) \
    do {                                          \
        (void) (thp);                             \
        (void) (oldp);                            \
        (void) (newp);                            \
    } while (0)
#define _TRACE_IRQ_CLAIM(lp, itp) \
    do {                          \
        (void) (lp);              \
        (void) (itp);             \
    } while (0)
#define _TRACE_IST_DISPATCH(itp, thp) \
    do {                              \
        (void) (itp);                 \
        (void) (thp);                 \
    } while (0)
#define _TRACE_KCALL_ARMED(num) ((void) (num), 0U)
#define _TRACE_KCALL_PID(thp) ((void) (thp), 0U)
#define _TRACE_KCALL_TID(thp) ((void) (thp), 0U)
#define _TRACE_KCALL_TICKS(armed) ((void) (armed), 0ULL)
#define _TRACE_KCALL_EMIT(pid, tid, num, t0) \
    do {                                     \
        (void) (pid);                        \
        (void) (tid);                        \
        (void) (num);                        \
        (void) (t0);                         \
    } while (0)

#endif

#define __KERTRACE_H_INCLUDED
#endif
