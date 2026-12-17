/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <sys/types.h>
#include <posix-types.h>
#include <arch/cpu-def.h>
#include <arch/cpu-paging.h> /* PA_TO_VA, KERNEL_VIRT_BASE */
#include <arch/pcpu.h> /* struct pcpu — uses struct tags only */

#define xfer_setjmp(_env) _setjmp(_env)
#define xfer_longjmp(_env, _ret, _regs) _longjmp(_env, _ret)

/* KARGSLOT: every syscall argument takes exactly one 8-byte register slot. */
#define _KSLOT2(line, arg)    \
    union {                   \
        arg;                  \
        uint64_t _slot##line; \
    }
#define _KSLOT1(line, arg) _KSLOT2(line, arg)
#define KARGSLOT(arg) _KSLOT1(__LINE__, arg)

#define REGIP(reg) ((reg)->pc)
#define REGSP(reg) ((reg)->gpr[RISCV_REG_SP])
#define SETREGIP(reg, v) (REGIP(reg) = (uintptr_t) (v))
#define SETREGSP(reg, v) (REGSP(reg) = (uintptr_t) (v))

#define REGSTATUS(reg) ((reg)->gpr[RISCV_REG_A0])
#define REGTYPE(reg) ((reg)->gpr[RISCV_REG_A7])
#define SETREGSTATUS(reg, v) (REGSTATUS(reg) = (uintptr_t) (v))
#define SETREGTYPE(reg, v) (REGTYPE(reg) = (uintptr_t) (v))

#define SETKIP_FUNC(thp, v) cpu_invoke_func(thp, (uintptr_t) v)

/* KCALL_RESTART: put back a0..a5 as saved at kcall entry, not the status. */
#define KSYS_RESTORE_KCALL_C_ARGS(thp)                         \
    do {                                                       \
        (thp)->reg.gpr[RISCV_REG_A0] = (thp)->kcall_c_args[0]; \
        (thp)->reg.gpr[RISCV_REG_A1] = (thp)->kcall_c_args[1]; \
        (thp)->reg.gpr[RISCV_REG_A2] = (thp)->kcall_c_args[2]; \
        (thp)->reg.gpr[RISCV_REG_A3] = (thp)->kcall_c_args[3]; \
        (thp)->reg.gpr[RISCV_REG_A4] = (thp)->kcall_c_args[4]; \
        (thp)->reg.gpr[RISCV_REG_A5] = (thp)->kcall_c_args[5]; \
    } while (0)

#define KSYS_ENTRY_SIZE 4 /* size of kernel entry opcode */

/* PC skip kcall_err() applies: the libc wrappers just return a0, so none. */
#define KCALL_ERR_SKIPAHEAD 0

#define PHYS_TO_PTR(phys) PA_TO_VA(phys)
#define PTR_TO_PHYS(ptr) ((uintptr_t) VA_TO_PA(ptr))

#define INKERNEL_BITS_SHIFT 8

/* The logical CPU number (see pcpu.h): one load through tp, which follows the
 * hart in S-mode.
 *
 * The contract is an AXIOM, the only one in the tree: WP cannot see into the
 * asm, so the bound rests on bootstrap (startup_entry stamps slot 0, _smpstart
 * refuses a CPU >= CONFIG_PROCESSORS_MAX). Every per-CPU index depends on it,
 * and a source relying on it names it in a "framac-assume:" marker.
 */
/*@ assigns \nothing;
    ensures \result < CONFIG_PROCESSORS_MAX;
 */
static inline unsigned get_cpunum(void)
{
#if CONFIG_PROCESSORS_MAX > 1
    unsigned cpu;
    __asm__ volatile("lw %0, %c1(tp)" : "=&r"(cpu) : "i"(PC_CPU));
    return cpu;
#else
    return 0;
#endif
}

static inline struct pcpu *get_pcpu(void)
{
    struct pcpu *p;
    __asm__ volatile("mv %0, tp" : "=&r"(p));
    return p;
}

/* The current thread, or NULL before set_active_thread() writes it. */
static inline struct thread_entry *get_curthread(void)
{
    struct thread_entry *t;
    __asm__ volatile("ld %0, %c1(tp)"
                     : "=&r"(t)
                     : "i"(offsetof(struct pcpu, pc_curthread)));
    return t;
}

extern unsigned in_kcall[CONFIG_PROCESSORS_MAX];

/* Self-CPU in_kcall accessors (dec catches underflow); other harts may only
 * read the raw array.
 */
void in_kcall_inc(void);
void in_kcall_phase(int phase);
void in_kcall_dec(void);
unsigned in_kcall_get_self(void);
int priv_call_phase(unsigned id);

#define IN_KCALL_PHASE_NONE (-1)
#define IN_KCALL_PHASE_DISPATCH (-2)
#define IN_KCALL_PHASE_TIMER (-3)
#define IN_KCALL_PHASE_FAULT (-4)
#define IN_KCALL_PHASE_PRIV (-5)
#define IN_KCALL_PHASE_HEARTBEAT (-6)
#define IN_KCALL_PHASE_PRIV_SYSTEM (-7)
#define IN_KCALL_PHASE_PRIV_VM (-8)
#define IN_KCALL_PHASE_PRIV_IPC (-9)
#define IN_KCALL_PHASE_PRIV_PROCESS (-10)
#define IN_KCALL_PHASE_PRIV_THREAD (-11)
#define IN_KCALL_PHASE_PRIV_PA (-12)
#define IN_KCALL_PHASE_PRIV_PA_ALLOC (-13)
#define IN_KCALL_PHASE_PRIV_PA_FREE (-14)
#define IN_KCALL_PHASE_PRIV_PA_ZERO (-15)
#define IN_KCALL_PHASE_PRIV_PA_INFO (-16)
#define IN_KCALL_PHASE_PRIV_PA_XLAT (-17)
#define IN_KCALL_PHASE_PRIV_PA_PQ (-18)

static inline bool in_kernel_context(void)
{
    return in_kcall_get_self() != 0;
}

#define CPU_REG_ARG(reg, n) ((reg)->gpr[RISCV_REG_A0 + (n)])
#define CPU_REG_RA(reg) ((reg)->gpr[RISCV_REG_RA])

int cpu_console_getc(void);
