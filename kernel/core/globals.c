/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* force recompile */
#define KERNEL_DEFN

#include <core/globals.h>

/* Per-CPU kernel-call depth. in_kernel_context() reads it so the timer trap
 * takes the rearm-only path inside a kcall: running the full clock handlers
 * there leaks BSS-global addresses through caller-saved registers into the
 * active thread's save area.
 */
DEFINE_PER_CPU(unsigned, in_kcall);

/* Per-CPU control block (declared in <arch/pcpu.h>). BSS zero-init is the
 * correct initial state of every field; bootstrap stamps pc_cpu.
 */
struct pcpu pcpu_array[PROCESSORS_MAX];

#ifndef NDEBUG
/* MARK_POTN_INF_LOOP's pass count and last site (kernel/include/log.h). */
unsigned long potn_inf_loop_marks;
const char *potn_inf_loop_site;
#endif

/* in_kcall accessors; self-hart code MUST use them (the raw array is for
 * cross-hart observers such as RCU-sched and the monitor).
 *   - Only the owning hart writes its slot: no cpu argument.
 *   - RCU-sched ordering: inc publishes a non-zero depth before later kcall
 *     reads; the final dec publishes zero only after earlier kcall reads
 *     complete. rcu_sched_wait() acquire-loads zero as a quiescent state.
 *   - A dec on a zero slot crashes at once with the caller PC.
 */
void in_kcall_inc(void)
{
    unsigned cpu = get_cpunum();
    unsigned cur = __atomic_load_n(&in_kcall[cpu], __ATOMIC_RELAXED);

    if (cur == 0)
        __atomic_store_n(&pcpu_array[cpu].pc_syscall, IN_KCALL_PHASE_NONE,
                         __ATOMIC_RELAXED);
    __atomic_store_n(&in_kcall[cpu], cur + 1, __ATOMIC_RELEASE);
    cpu_smp_mb();
}

void in_kcall_phase(int phase)
{
    __atomic_store_n(&pcpu_array[get_cpunum()].pc_syscall, phase,
                     __ATOMIC_RELEASE);
}

void in_kcall_dec(void)
{
    unsigned cpu = get_cpunum();
    unsigned cur = __atomic_load_n(&in_kcall[cpu], __ATOMIC_RELAXED);
    unsigned next;

    if (__builtin_expect(cur == 0, 0)) {
        kprintf("in_kcall_dec UNDERFLOW: cpu=%u caller=%lx\n", cpu,
                (unsigned long) __builtin_return_address(0));
        crash();
    }
    next = cur - 1;
    if (next == 0)
        cpu_smp_mb();
    __atomic_store_n(&in_kcall[cpu], next, __ATOMIC_RELEASE);
}

unsigned in_kcall_get_self(void)
{
    return __atomic_load_n(&in_kcall[get_cpunum()], __ATOMIC_RELAXED);
}

#if defined(CONFIG_INSTRUMENTATION)

/* Interrupt-disabled window instrumentation (section 18). A kspinlock disables
 * SIE while held, so outermost lock to outermost unlock is one IRQ-off window;
 * a thread never blocks holding a spinlock, so a window cannot span a context
 * switch. Per-CPU lock-free counters record durations in cycles, tagged with
 * the outermost lock class. Only the held span is measured (the acquire spin is
 * excluded), and raw interrupt_disable()/INTR_LOCK spans are not covered.
 */
#define IRQOFF_BUCKETS 40
static uint64_t irqoff_start[CONFIG_PROCESSORS_MAX];
static int irqoff_class[CONFIG_PROCESSORS_MAX];
static uint64_t irqoff_max_cyc[CONFIG_PROCESSORS_MAX];
static int irqoff_max_class[CONFIG_PROCESSORS_MAX];
static uint64_t irqoff_count[CONFIG_PROCESSORS_MAX];
static uint32_t irqoff_hist[CONFIG_PROCESSORS_MAX][IRQOFF_BUCKETS];

/* Per class too, so the report can name the class that owns the p99. */
static uint64_t irqoff_cls_max[CONFIG_PROCESSORS_MAX][LOCK_CLASS_NR];
static uint32_t irqoff_cls_hist[CONFIG_PROCESSORS_MAX][LOCK_CLASS_NR]
                               [IRQOFF_BUCKETS];

/* Called from kspinlock_lock on the outermost acquire (SIE just went off). */
void irqoff_open(int class)
{
    unsigned cpu = get_cpunum();

    irqoff_class[cpu] = class;
    irqoff_start[cpu] = cpu_clock_ticks();
}

/* Called from kspinlock_unlock on the outermost release, before SIE is on. */
void irqoff_close(void)
{
    unsigned cpu = get_cpunum();
    uint64_t start = irqoff_start[cpu];
    uint64_t cyc;
    unsigned b;

    if (!start)
        return;
    cyc = cpu_clock_ticks() - start;

    /* floor(log2(cyc)) by shifting; the freestanding kernel does not link the
     * libgcc __clzdi2 that __builtin_clzll would pull in.
     */
    b = 0;
    {
        uint64_t v = cyc;
        while (v > 1) {
            v >>= 1;
            b++;
        }
    }
    if (b >= IRQOFF_BUCKETS)
        b = IRQOFF_BUCKETS - 1;
    irqoff_hist[cpu][b]++;
    irqoff_count[cpu]++;
    if ((unsigned) irqoff_class[cpu] < LOCK_CLASS_NR) {
        irqoff_cls_hist[cpu][irqoff_class[cpu]][b]++;
        if (cyc > irqoff_cls_max[cpu][irqoff_class[cpu]])
            irqoff_cls_max[cpu][irqoff_class[cpu]] = cyc;
    }
    if (cyc > irqoff_max_cyc[cpu]) {
        irqoff_max_cyc[cpu] = cyc;
        irqoff_max_class[cpu] = irqoff_class[cpu];
    }
}

/* Close the open window and leave none open; return its class (or -1) for
 * irqoff_open to restore. Keeps the report's own console output, printed inside
 * the timer trap window, out of the statistics.
 */
int irqoff_suspend(void)
{
    unsigned cpu = get_cpunum();
    int class = irqoff_start[cpu] ? irqoff_class[cpu] : -1;

    irqoff_close();
    irqoff_start[cpu] = 0;
    return class;
}

/* Index of the first bucket whose cumulative count reaches 99% of n. */
static unsigned irqoff_p99_bucket(const uint32_t *hist, uint64_t n)
{
    uint64_t target = n - n / 100, acc = 0;
    unsigned i;

    for (i = 0; i < IRQOFF_BUCKETS; i++) {
        acc += hist[i];
        if (acc >= target)
            return i;
    }
    return 0;
}

/* Print per-CPU IRQ-off stats. Called throttled from clock_handler on the boot
 * CPU; reads other harts' slots with plain loads, stats-racy by design.
 */
void nonpreempt_report(void)
{
    uint64_t cps = qtimeptr->cycles_per_sec;
    unsigned cpu;
    static int warmed;
    static unsigned report_seq;
    unsigned p99_class = 0;

    /* Discard the first second of boot so early-init windows do not skew the
     * steady-state budget.
     */
    if (!warmed) {
        warmed = 1;

        for (cpu = 0; cpu < CONFIG_PROCESSORS_MAX; cpu++) {
            unsigned i;

            /* Clear start too, or a window straddling the reset is counted. */
            irqoff_start[cpu] = 0;
            irqoff_max_cyc[cpu] = 0;
            irqoff_max_class[cpu] = 0;
            irqoff_count[cpu] = 0;
            for (i = 0; i < IRQOFF_BUCKETS; i++)
                irqoff_hist[cpu][i] = 0;
            for (unsigned c = 0; c < LOCK_CLASS_NR; c++) {
                irqoff_cls_max[cpu][c] = 0;
                for (i = 0; i < IRQOFF_BUCKETS; i++)
                    irqoff_cls_hist[cpu][c][i] = 0;
            }
        }
        return;
    }

    if (!cps)
        cps = 1;
    for (cpu = 0; cpu < num_processors; cpu++) {
        uint64_t count = irqoff_count[cpu];
        uint64_t max_ns, p99_cyc, p99_ns;
        unsigned i;

        if (!count)
            continue;
        max_ns = cycles_to_ns(irqoff_max_cyc[cpu], cps);

        /* p99 is the lower edge 2^i of its log2 bucket. */
        p99_cyc = (uint64_t) 1 << irqoff_p99_bucket(irqoff_hist[cpu], count);
        p99_ns = cycles_to_ns(p99_cyc, cps);

        /* The p99 owner is the class with the highest p99 bucket (ties: larger
         * max). Lines are printed with interrupts off, so keep them few: every
         * eighth report one hart in turn prints its top three classes.
         */
        {
            unsigned c, k, own = 0, own_b = 0;
            int have = 0;
            uint64_t own_max = 0, cn[LOCK_CLASS_NR];
            unsigned cb[LOCK_CLASS_NR];
            int dump =
                !(report_seq & 7) && cpu == (report_seq >> 3) % num_processors;

            for (c = 0; c < LOCK_CLASS_NR; c++) {
                uint64_t n = 0, cmax = irqoff_cls_max[cpu][c];

                for (i = 0; i < IRQOFF_BUCKETS; i++)
                    n += irqoff_cls_hist[cpu][c][i];
                cn[c] = n;
                cb[c] = n ? irqoff_p99_bucket(irqoff_cls_hist[cpu][c], n) : 0;
                if (n && (!have || cb[c] > own_b ||
                          (cb[c] == own_b && cmax > own_max))) {
                    have = 1;
                    own = c;
                    own_b = cb[c];
                    own_max = cmax;
                }
            }
            p99_class = own;
            for (k = 0; dump && k < 3; k++) {
                unsigned best = LOCK_CLASS_NR;

                for (c = 0; c < LOCK_CLASS_NR; c++) {
                    if (!cn[c])
                        continue;
                    if (best == LOCK_CLASS_NR || cb[c] > cb[best] ||
                        (cb[c] == cb[best] &&
                         irqoff_cls_max[cpu][c] > irqoff_cls_max[cpu][best]))
                        best = c;
                }
                if (best == LOCK_CLASS_NR)
                    break;
                kprintf(
                    "irqclass: cpu=%u class=%u n=%llu cmax_ns=%llu "
                    "cp99_ns=%llu\n",
                    cpu, best, (unsigned long long) cn[best],
                    (unsigned long long) cycles_to_ns(irqoff_cls_max[cpu][best],
                                                      cps),
                    (unsigned long long) cycles_to_ns((uint64_t) 1 << cb[best],
                                                      cps));
                cn[best] = 0;
            }
        }
        kprintf(
            "irqoff: cpu=%u count=%llu max_ns=%llu max_class=%d p99_ns=%llu "
            "p99_class=%u\n",
            cpu, (unsigned long long) count, (unsigned long long) max_ns,
            irqoff_max_class[cpu], (unsigned long long) p99_ns, p99_class);
    }
    report_seq++;
}
#endif

/* Timed teardown phases (gated-channel cap revoke, interrupt release at thread
 * exit), each with its own statistics. Both run in a non-preemptible kcall
 * body. Updated lock-free by any hart; read by RTMUX_TCTL_TEARDOWN_SPAN, which
 * answers ENOTSUP without CONFIG_INSTRUMENTATION.
 */
#if defined(CONFIG_INSTRUMENTATION)
static struct {
    uint64_t count, sum, max, last;
} teardown_span[_TEARDOWN_SPAN_PHASES];

uint64_t teardown_span_begin(void)
{
    return cpu_clock_ticks();
}

void teardown_span_end(unsigned phase, uint64_t t0)
{
    uint64_t ticks = cpu_clock_ticks() - t0;
    uint64_t cur;

    if (phase >= _TEARDOWN_SPAN_PHASES)
        return;
    cur = __atomic_load_n(&teardown_span[phase].max, __ATOMIC_RELAXED);
    while (ticks > cur &&
           !__atomic_compare_exchange_n(&teardown_span[phase].max, &cur, ticks,
                                        0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
    __atomic_store_n(&teardown_span[phase].last, ticks, __ATOMIC_RELAXED);
    __atomic_fetch_add(&teardown_span[phase].sum, ticks, __ATOMIC_RELAXED);
    __atomic_fetch_add(&teardown_span[phase].count, 1, __ATOMIC_RELEASE);
}

int teardown_span_snapshot(struct _teardown_span_stats *out, int reset)
{
    uint64_t cps = qtimeptr->cycles_per_sec ? qtimeptr->cycles_per_sec : 1;
    uint64_t count, sum, max, last;
    unsigned phase = out->phase;

    if (phase >= _TEARDOWN_SPAN_PHASES)
        return EINVAL;
    if (reset) {
        count = __atomic_exchange_n(&teardown_span[phase].count, 0,
                                    __ATOMIC_ACQUIRE);
        sum =
            __atomic_exchange_n(&teardown_span[phase].sum, 0, __ATOMIC_RELAXED);
        max =
            __atomic_exchange_n(&teardown_span[phase].max, 0, __ATOMIC_RELAXED);
        last = __atomic_exchange_n(&teardown_span[phase].last, 0,
                                   __ATOMIC_RELAXED);
    } else {
        count = __atomic_load_n(&teardown_span[phase].count, __ATOMIC_ACQUIRE);
        sum = __atomic_load_n(&teardown_span[phase].sum, __ATOMIC_RELAXED);
        max = __atomic_load_n(&teardown_span[phase].max, __ATOMIC_RELAXED);
        last = __atomic_load_n(&teardown_span[phase].last, __ATOMIC_RELAXED);
    }
    out->count = count;
    out->sum_ns = cycles_to_ns(sum, cps);
    out->max_ns = cycles_to_ns(max, cps);
    out->last_ns = cycles_to_ns(last, cps);
    return EOK;
}
#else
int teardown_span_snapshot(struct _teardown_span_stats *out, int reset)
{
    (void) out;
    (void) reset;
    return ENOTSUP;
}
#endif

thread_t *get_active_thread(unsigned cpu)
{
    return pcpu_array[cpu].pc_curthread;
}

thread_t *get_active_thread_chk(unsigned cpu)
{
    thread_t *thp = pcpu_array[cpu].pc_curthread;
    if (__builtin_expect(!thp, 0)) {
        kprintf("FATAL: pc_curthread[%u] is NULL\n", cpu);
        crash();
    }
    return thp;
}

/* Crashes on a non-NULL thp below the kernel VA base: catch a corrupted thread
 * pointer at the store site.
 */
void set_active_thread(unsigned cpu, thread_t *thp)
{
    if (thp && (uintptr_t) thp < KERNEL_VIRT_BASE) {
        kprintf("BAD set_active_thread: cpu=%u thp=%p\n", cpu, (void *) thp);
        crash();
    }

    /* Tripwire (CONFIG_DEBUG_DISPATCH_OWNER): claim thp before publishing. */
    thread_t *old = pcpu_array[cpu].pc_curthread;

    dispatch_owner_claim(cpu, old, thp, __builtin_return_address(0));
    __atomic_store_n(&pcpu_array[cpu].pc_curthread, thp, __ATOMIC_RELEASE);
    dispatch_owner_release(cpu, old, thp);
}

EXT const uint8_t byte_log2[] = {
    0, 0, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 4, 4,
    4, 4, 4, 4, 4, 4, 4, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
    5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 6, 6, 6, 6, 6, 6, 6, 6,
    6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6,
    6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6,
    6, 6, 6, 6, 6, 6, 6, 6, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7};
