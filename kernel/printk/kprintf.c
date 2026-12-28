/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* kprintf.c - kernel printf, shared by startup and the kernel */

#include <stdarg.h>
#include <stdatomic.h>
#include <bitops.h>
#include <core/globals.h>
#include <cpu-inline.h>
#include <sbi.h>

atomic_uint kprintf_slock;
static int at_bol = 1; /* at beginning of line: print [cpu] prefix */
int cpunum_ready; /* set after cpu_set_cpunum; suppresses prefix before that */

#ifdef CONFIG_STALL_DETECTOR
/* Bumped under kprintf_slock on every output, so the stall detector in
 * clock_handler can see "no output for N ticks".
 */
volatile unsigned long kprintf_seq;
#endif

/* Interrupts go off BEFORE the spinlock is taken: a holder preempted by an
 * interrupt handler that also prints would otherwise deadlock.
 *
 * A trap inside a kprintf body re-enters kprintf from the trap diagnostics. The
 * per-CPU in_kprintf depth lets nested calls run under the outer call's hold
 * instead of self-deadlocking; only the outermost call releases the lock and
 * restores the sstatus it saved. Nested output interleaves with the outer.
 */
static unsigned long kprintf_saved_sstatus[CONFIG_PROCESSORS_MAX];
static unsigned in_kprintf[CONFIG_PROCESSORS_MAX];

/* Per-CPU crash buffer + rendezvous. In crash mode every kprintf on this CPU
 * appends to its own row instead of taking the lock, so CPUs crashing together
 * cannot interleave character by character. crash_rendezvous() then lets one
 * CPU print every row in CPU-id order through the lock-free con_write.
 * Page-aligned, so with a 4096-byte row each row is page-aligned too.
 */
#define CRASH_BUF_SIZE 4096
static char crash_buf[CONFIG_PROCESSORS_MAX][CRASH_BUF_SIZE]
    __attribute__((aligned(4096)));
static unsigned crash_buf_used[CONFIG_PROCESSORS_MAX];
static unsigned char crash_mode_active[CONFIG_PROCESSORS_MAX];
/* The CPUs that have joined the rendezvous. */
static _Atomic uint64_t crash_arrived_mask;

/* The CPUs online or committed to join when the first CPU began crashing, the
 * ones that get IPI_CRASH; 0 until then.
 */
static _Atomic uint64_t crash_peers_at_entry;

/* The CPUs that have entered crash handling; the rendezvous waits for these
 * too. A mask, so the wait loop reads one word instead of every CPU's flag.
 */
static _Atomic uint64_t crash_entered_mask;
static atomic_uint crash_printer_picked;

static inline void kprintf_lock(void)
{
    unsigned long s = r_sstatus();
    w_sstatus(s & ~SSTATUS_SIE);

    unsigned cpu = get_cpunum();
    if (in_kprintf[cpu]++ == 0) {
        while (
            atomic_exchange_explicit(&kprintf_slock, 1, memory_order_acquire))
            __asm__ volatile("" ::: "memory");
        kprintf_saved_sstatus[cpu] = s;
    }

    /* Nested: the outer call holds the lock and saved the sstatus to restore.
     */
}

static inline void kprintf_unlock(void)
{
    unsigned cpu = get_cpunum();
    if (--in_kprintf[cpu] == 0) {
        unsigned long s = kprintf_saved_sstatus[cpu];
        atomic_store_explicit(&kprintf_slock, 0, memory_order_release);
        if (s & SSTATUS_SIE)
            w_sstatus(r_sstatus() | SSTATUS_SIE);
    }
}

/* The console prefix character for a CPU: 0-9, a-z, A-Z, then '?'. */
static char cpu_tag(unsigned cpu)
{
    if (cpu <= 9)
        return (char) ('0' + cpu);
    if (cpu <= 35)
        return (char) ('a' + cpu - 10);
    if (cpu <= 61)
        return (char) ('A' + cpu - 36);
    return '?';
}

/* The "[cpu] " prefix, and the most text written in one piece with it: a whole
 * kprintf() line.
 */
#define KPRINTF_PREFIX 4
#define KPRINTF_LINE 256

/* Write text, after the prefix at the start of a line. The two go out in one
 * con_write: a user-mode serial driver takes no lock of the kernel's, and a
 * line of its own landing between them would take the prefix for itself. Caller
 * holds kprintf_slock (also for update_bol), which guards line.
 */
static void emit_line(const char *text, size_t len)
{
    static char line[KPRINTF_PREFIX + KPRINTF_LINE];

    if (at_bol && cpunum_ready && num_processors > 1) {
        size_t n = len;

        /* Of a longer text, a parked row, its first line: the rest follows in
         * one write.
         */
        if (len > KPRINTF_LINE)
            for (n = 0; n < KPRINTF_LINE && (n == 0 || text[n - 1] != '\n');)
                n++;

        line[0] = '[';
        line[1] = cpu_tag(get_cpunum());
        line[2] = ']';
        line[3] = ' ';
        memcpy(line + KPRINTF_PREFIX, text, n);
        con_write(line, KPRINTF_PREFIX + n);
        text += n;
        len -= n;
    }
    at_bol = 0;
    con_write(text, len);
}

static void update_bol(const char *buf, size_t len)
{
    if (len > 0)
        at_bol = (buf[len - 1] == '\n');
}

/* One SBI DBCN write per buffer, so harts cannot interleave within it. No \r
 * insertion: OpenSBI already turns \n into \r\n.
 */
void con_write(const char *text, size_t len)
{
    if (len != 0)
        sbi_dbcn_write(text, (unsigned long) len);
}

int con_getchar(void)
{
    return cpu_console_getc();
}


/* Kernel vsnprintf: %d %u %x %X %o %b (l for long), %p (16 zero-padded hex
 * digits), %P (paddr_t), %s (NULL prints "(NULL)"), %c, %%; flags '-', '0', '*'
 * and a numeric width.
 */
size_t kvsnprintf(char *buf, size_t buflen, const char *fmt, va_list ap)
{
    size_t len;

    for (buf--, fmt--, len = 0; len < buflen && (*++buf = *++fmt); len++) {
        if (*buf == '%') {
            register char *str = 0;
            char fill = ' ';
            char leadchr = 0;
            int width = 0;
            int left = 0;
            int ignore = 0;
            int longflag = 0;
            size_t strwidth = 0;
            unsigned radix = 0;
            paddr_t value;
            char temp[35];

            do {
                value = 0;
                switch (*++fmt) {
                case '\0':
                    fmt--;
                    /* fall through */
                case '%':
                    str = buf;
                    break;

                case 'd':
                    radix = 10;
                    if (longflag) {
                        long li = va_arg(ap, long);
                        if (li < 0) {
                            leadchr = '-';

                            /* Negate unsigned: -li is undefined for LONG_MIN.
                             */
                            value = -(unsigned long) li;
                        } else {
                            value = (unsigned long) li;
                        }
                    } else {
                        int i = va_arg(ap, int);
                        if (i < 0) {
                            leadchr = '-';
                            value = -(unsigned) i;
                        } else {
                            value = (unsigned) i;
                        }
                    }
                    break;

                case 'u':
                case 'o':
                case 'X':
                case 'x':
                    radix = *fmt == 'u' ? 10 : *fmt == 'o' ? 8 : 16;
                    value = longflag ? va_arg(ap, unsigned long)
                                     : va_arg(ap, unsigned);
                    break;

                case 'b':
                    radix = 2;
                    value = va_arg(ap, unsigned);
                    break;

                case 'P':
                    radix = 16;
                    value = va_arg(ap, paddr_t);
                    break;

                case 'p':
                    width = sizeof(void *) * 2;
                    fill = '0';
                    radix = 16;
                    value = (uintptr_t) va_arg(ap, void *);
                    break;

                case 'c':
                    str = temp;
                    str[0] = (char) va_arg(ap, int);
                    str[1] = '\0';
                    strwidth = 1;
                    break;

                case 's':
                    str = va_arg(ap, char *);
                    if (!str) {
                        str = "(NULL)";
                    }
                    break;

                case '-':
                    left = 1;
                    break;

                case '0':
                    fill = *fmt;
                    break;

                case 'l':
                    longflag++;
                    break;

                case '*':
                    width = va_arg(ap, int);
                    if (width < 0) {
                        width = -width;
                        left = 1;
                    }
                    ignore = 1;
                    break;

                default:
                    if (!ignore) {
                        if (*fmt >= '0' && *fmt <= '9') {
                            while (*fmt >= '0' && *fmt <= '9') {
                                width = (width * 10) + *fmt++ - '0';
                            }
                            fmt--;
                            ignore = 1;
                        }
                    }
                    break;
                }
                if (radix) {
                    unsigned shift = (((*fmt == 'X') ? 'A' : 'a') - '9') - 1;
                    paddr_t c;

                    str = &temp[sizeof temp - 1];
                    *str-- = '\0';

                    /* Restates the enclosing "if (radix)" for the prover. */
                    /*@ loop invariant radix != 0; */
                    do {
                        c = value % radix + '0';
                        if (c > '9')
                            c += shift;
                        *str-- = (char) c;
                        value /= radix;
                    } while (value);
                    if (leadchr) {
                        *str = leadchr;
                    } else {
                        str++;
                    }
                    strwidth = (size_t) (&temp[sizeof temp - 1] - str);
                }
            } while (!str);
            if (str != buf) {
                len--;
                buf--;
                if (width) {
                    if (!strwidth) {
                        strwidth = strlen(str);
                    }
                    if ((size_t) width < strwidth) {
                        width = (int) strwidth;
                    }
                    if (!left) {
                        while (++len < buflen && width > strwidth) {
                            *++buf = fill;
                            strwidth++;
                        }
                        len--;
                    }
                }
                for (str--; ++len < buflen && (*++buf = *++str);) {
                    /* nothing to do */
                }
                if (*buf == '\0') {
                    buf--;
                }
                len--;
                while (++len < buflen && width > strwidth) {
                    *++buf = fill;
                    strwidth++;
                }
                len--;
            }
        }
    }
    return len;
}


/* Append to this CPU's own row without a lock; overflow is dropped. */
static void crash_buf_append(unsigned cpu, const char *src, size_t n)
{
    unsigned u = crash_buf_used[cpu];
    if (u >= CRASH_BUF_SIZE)
        return;
    unsigned space = CRASH_BUF_SIZE - u;
    unsigned copy = (n < space) ? (unsigned) n : space;
    for (unsigned i = 0; i < copy; i++)
        crash_buf[cpu][u + i] = src[i];
    crash_buf_used[cpu] = u + copy;
}

/* Write out and empty what kprintf_bounded() parked in this CPU's crash row.
 * Caller holds the kprintf lock and is not in crash mode.
 */
static void kprintf_flush_deferred(unsigned cpu)
{
    unsigned used = crash_buf_used[cpu];

    if (!used)
        return;
    emit_line(crash_buf[cpu], used);
    update_bol(crash_buf[cpu], used);
    crash_buf_used[cpu] = 0;
}

/* Write one line, then release the kprintf lock the caller holds. A raw buffer
 * (ksys_dbgprint) gets the prefix even when it starts with a newline.
 */
static void kprintf_emit_locked(const char *buffer, size_t len, bool raw)
{
    kprintf_flush_deferred(get_cpunum());
    if (raw || buffer[0] != '\n')
        emit_line(buffer, len);
    else
        con_write(buffer, len);
    update_bol(buffer, len);
#ifdef CONFIG_STALL_DETECTOR
    kprintf_seq++;
#endif
    kprintf_unlock();
}

static void kprintf_emit(const char *buffer, size_t len, bool raw)
{
    unsigned cpu = get_cpunum();

    if (crash_mode_active[cpu]) {
        crash_buf_append(cpu, buffer, len);
        return;
    }
    kprintf_lock();
    kprintf_emit_locked(buffer, len, raw);
}

int kprintf(const char *fmt, ...)
{
    char buffer[KPRINTF_LINE];
    va_list ap;
    size_t len;

    va_start(ap, fmt);
    len = kvsnprintf(buffer, sizeof buffer, fmt, ap);
    va_end(ap);

    kprintf_emit(buffer, len, false);
    return (int) len;
}

/* Decide whether a rate-limited report prints; see KPRINTF_RATELIMITED in
 * log.h. The first KPRINTF_RL_BURST events print; after that only every
 * KPRINTF_RL_INTERVAL-th, and at most one a second per site.
 *
 * No lock: the count is a relaxed fetch-add and the once-a-second slot a
 * compare-exchange, so of two racing harts one prints. The second is between
 * admissions, not console writes, so a delayed writer can land next to the
 * following one with a suppressed count of 0. Before the timebase is known only
 * the count applies. *seen gets this event's number (from 1), *last the
 * previous printed one (0 if none); either may be NULL.
 */
bool kprintf_rl_admit(struct kprintf_ratelimit *rl,
                      unsigned long *seen,
                      unsigned long *last)
{
    unsigned long n = __atomic_add_fetch(&rl->events, 1, __ATOMIC_RELAXED);
    unsigned long now, next, prev;

    if (n > KPRINTF_RL_BURST) {
        if ((n - KPRINTF_RL_BURST) % KPRINTF_RL_INTERVAL != 0)
            return false;
        now = r_time();
        next = __atomic_load_n(&rl->next_tick, __ATOMIC_RELAXED);
        if ((long) (now - next) < 0 ||
            !__atomic_compare_exchange_n(&rl->next_tick, &next,
                                         now + kopt.timebase_freq, false,
                                         __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return false;
    }

    /* Advance printed_at monotonically: an admitted event delayed behind a
     * later one must not move it back.
     */
    prev = __atomic_load_n(&rl->printed_at, __ATOMIC_RELAXED);
    while (prev < n &&
           !__atomic_compare_exchange_n(&rl->printed_at, &prev, n, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
    if (seen)
        *seen = n;
    if (last)
        *last = prev;
    return true;
}

/* Print an admitted event. The last burst line says further reports are
 * rate-limited; each later line carries the count dropped since the previous
 * one and the running total.
 */
void kprintf_rl_print(unsigned long seen,
                      unsigned long last,
                      const char *fmt,
                      ...)
{
    /* Fits the note even with both counts at 20 digits. */
    enum { NOTE_ROOM = 64 };
    char buffer[KPRINTF_LINE]; /* kprintf's size: no deeper trap-stack use */
    va_list ap;
    size_t len;

    va_start(ap, fmt);
    len = kvsnprintf(buffer, sizeof buffer - NOTE_ROOM, fmt, ap);
    va_end(ap);

    if (seen >= KPRINTF_RL_BURST && len && buffer[len - 1] == '\n')
        len--;
    if (seen == KPRINTF_RL_BURST)
        len += (size_t) ksnprintf(buffer + len, NOTE_ROOM,
                                  " (further reports rate-limited)\n");
    else if (seen > KPRINTF_RL_BURST)
        len += (size_t) ksnprintf(buffer + len, NOTE_ROOM,
                                  " (%lu suppressed, %lu total)\n",
                                  seen > last ? seen - last - 1 : 0, seen);
    kprintf_emit(buffer, len, false);
}

/* kprintf_lock() that gives up after "spins" failed attempts. True: lock held,
 * release with kprintf_unlock. False: not held, interrupt state restored. It
 * never steals another hart's hold (contrast stall_dump()).
 */
static bool kprintf_trylock_bounded(unsigned spins)
{
    unsigned long s = r_sstatus();
    unsigned cpu;

    w_sstatus(s & ~SSTATUS_SIE);
    cpu = get_cpunum();
    if (in_kprintf[cpu]++ == 0) {
        while (
            atomic_load_explicit(&kprintf_slock, memory_order_relaxed) ||
            atomic_exchange_explicit(&kprintf_slock, 1, memory_order_acquire)) {
            if (spins-- == 0) {
                in_kprintf[cpu]--;
                if (s & SSTATUS_SIE)
                    w_sstatus(r_sstatus() | SSTATUS_SIE);
                return false;
            }
            __asm__ volatile("" ::: "memory");
        }
        kprintf_saved_sstatus[cpu] = s;
    }
    return true;
}

/* Emit under the kprintf lock if it is won in "spins" attempts; false if not
 * (or in crash mode) and nothing was written.
 */
static bool kprintf_try_emit(unsigned spins, const char *buffer, size_t len)
{
    if (crash_mode_active[get_cpunum()] || !kprintf_trylock_bounded(spins))
        return false;
    kprintf_emit_locked(buffer, len, false);
    return true;
}

/* Write out a line kprintf_bounded() parked, if the lock is free now. Same
 * context rules as kprintf_bounded(); a load when nothing is parked.
 */
void kprintf_flush_parked(unsigned spins)
{
    unsigned cpu = get_cpunum();

    if (!crash_buf_used[cpu] || crash_mode_active[cpu] ||
        !kprintf_trylock_bounded(spins))
        return;
    kprintf_flush_deferred(cpu);
    kprintf_unlock();
}

/* kprintf() that cannot block behind a wedged console owner: if the lock is not
 * won in "spins" attempts the line is parked in this CPU's crash row (overflow
 * dropped) and written by this CPU's next locked print. The caller runs with
 * interrupts off (timer-trap context, or a TLB shootdown wait), so nothing else
 * on this CPU touches the row meanwhile.
 */
int kprintf_bounded(unsigned spins, const char *fmt, ...)
{
    char buffer[KPRINTF_LINE];
    va_list ap;
    size_t len;
    unsigned cpu = get_cpunum();

    va_start(ap, fmt);
    len = kvsnprintf(buffer, sizeof buffer, fmt, ap);
    va_end(ap);

    if (!kprintf_try_emit(spins, buffer, len))
        crash_buf_append(cpu, buffer, len);
    return (int) len;
}

#ifdef CONFIG_STALL_DETECTOR
/* kprintf_bounded() for a line that must get out even if the lock owner is
 * wedged mid-print. Failing the lock, the line goes out in one lock-free SBI
 * write with a leading newline and "[cpu] " prefix, touching no shared console
 * state (at_bol is the owner's): it can interleave with, not corrupt, the
 * owner's output. Same context rules as kprintf_bounded().
 */
int kprintf_emergency(unsigned spins, const char *fmt, ...)
{
    char buffer[KPRINTF_LINE];
    char out[sizeof buffer + 8];
    va_list ap;
    size_t len, n = 0;
    unsigned cpu = get_cpunum();

    va_start(ap, fmt);
    len = kvsnprintf(buffer, sizeof buffer, fmt, ap);
    va_end(ap);

    if (kprintf_try_emit(spins, buffer, len))
        return (int) len;
    out[n++] = '\n';
    if (cpunum_ready && num_processors > 1) {
        out[n++] = '[';
        out[n++] = cpu_tag(cpu);
        out[n++] = ']';
        out[n++] = ' ';
    }
    for (size_t i = 0; i < len && n < sizeof out; i++)
        out[n++] = buffer[i];
    con_write(out, n);
    return (int) len;
}

#endif /* CONFIG_STALL_DETECTOR */

#ifdef CONFIG_DEBUG_INJECT
/* Stalled-lock-owner fixture for kprintf_emergency(): hold the console lock
 * "ms" milliseconds from the IPI_DEBUG_SPIN handler. The two "inject: console
 * lock" lines bracket the hold for the host check.
 */
void kprintf_inject_hold(unsigned ms)
{
    uint64_t end;

    kprintf("inject: console lock held for %u ms\n", ms);
    kprintf_lock();
    end = r_time() + ms_to_cycles_min(ms, qtimeptr->cycles_per_sec);
    while (r_time() < end)
        __asm__ volatile("" ::: "memory");
    kprintf_unlock();
    kprintf("inject: console lock released\n");
}
#endif /* CONFIG_DEBUG_INJECT */

/* Output a pre-formatted buffer (ksys_dbgprint). */
void kprintf_raw(const char *buf, size_t len)
{
    kprintf_emit(buf, len, true);
}

/* Capped at 1000 bytes. */
int ksprintf(char *buffer, const char *fmt, ...)
{
    va_list ap;
    int len;

    va_start(ap, fmt);
    len = (int) kvsnprintf(buffer, 1000, fmt, ap);
    va_end(ap);
    return len;
}

int ksnprintf(char *buffer, size_t len, const char *fmt, ...)
{
    va_list ap;
    int ret;

    va_start(ap, fmt);
    ret = (int) kvsnprintf(buffer, len, fmt, ap);
    va_end(ap);
    return ret;
}


/* Called before this CPU signals a sibling or joins the rendezvous. */
static void crash_mark_entered(unsigned cpu)
{
    __atomic_store_n(&crash_mode_active[cpu], 1, __ATOMIC_RELEASE);
    atomic_fetch_or_explicit(&crash_entered_mask, 1ULL << cpu,
                             memory_order_release);
}

/* Set this CPU's crash flag, then broadcast IPI_CRASH. Flag before broadcast,
 * so no sibling sees the flag still 0 after the IPI. Idempotent.
 */
static void crash_enter_self(void)
{
    unsigned me = get_cpunum();

    if (crash_mode_active[me])
        return;

    crash_mark_entered(me);

    /* The first CPU in fixes the set of CPUs the rendezvous is for; a later one
     * signals that same set.
     */
    uint64_t set = 0, mine = cpu_online_snapshot() | (1ULL << me);

    /* A committed AP will reach its interrupt handler even if its online bit
     * has not been published yet. Dropped and parked CPUs cannot.
     */
    for (unsigned cpu = 0; cpu < num_processors; ++cpu)
        if (__atomic_load_n(&smp_slot[cpu], __ATOMIC_ACQUIRE) ==
            SMP_SLOT_JOINED)
            mine |= 1ULL << cpu;
    mine &= __atomic_load_n(&legal_cpu_bitmask, __ATOMIC_ACQUIRE);
    mine |= 1ULL << me;
    if (atomic_compare_exchange_strong_explicit(&crash_peers_at_entry, &set,
                                                mine, memory_order_acq_rel,
                                                memory_order_acquire))
        set = mine;

    /* Each peer runs crash_quiesce_self() from its IPI handler. */
    for (unsigned cpu = 0; cpu < num_processors; cpu++) {
        if (cpu != me && cpu_in_mask(set, cpu))
            send_ipi(cpu, IPI_CRASH);
    }
}

/* Re-entry guard, called at the top of a crash diagnostic block. A recursive
 * trap appends a one-line marker and joins the rendezvous, so the outer dump
 * still prints (never returns). A first entry enters crash mode now and
 * returns; the later kprintf_crash_mode_on() is then a no-op.
 */
void crash_recursive_check(unsigned long scause,
                           unsigned long sepc,
                           unsigned long stval)
{
    if (crash_mode_active[get_cpunum()]) {
        kprintf(
            "\n!! recursive trap on cpu %u during crash dump: "
            "scause=%lu sepc=%lx stval=%lx !!\n",
            get_cpunum(), scause, sepc, stval);
        crash_rendezvous();
        /* NOTREACHED */
    }
    crash_enter_self();
}

/* The broadcast matters: siblings left running hit the same broken state and
 * can trip a thread_destroy -> intrevent_flush self-deadlock.
 */
void kprintf_crash_mode_on(void)
{
    crash_enter_self();
}

/* IPI_CRASH handler: enter crash mode without re-broadcasting, record where
 * this CPU was and what ran, then join the rendezvous. A CPU already crashing
 * itself joins directly; its row holds its own dump.
 */
void crash_quiesce_self(void)
{
    unsigned cpu = get_cpunum();

    if (crash_mode_active[cpu]) {
        crash_rendezvous();
        /* NOTREACHED */
    }
    crash_mark_entered(cpu);

    /* sepc still holds the PC at IPI entry. */
    unsigned long pc = (unsigned long) r_sepc();
    kprintf("\n*** cpu %u quiesced by sibling crash IPI ***\n", cpu);
    kprintf("  sepc at IPI = 0x%lx\n", pc);

    thread_t *act = get_active_thread(cpu);
    if (act)
        kprintf("  current thread: tid=%d pid=%d state=%d flags=0x%x\n",
                (int) act->tid, act->process ? (int) act->process->pid : -1,
                (int) act->state, (unsigned) act->flags);
    else
        kprintf("  current thread: <none>\n");

    crash_rendezvous();
    /* NOTREACHED */
}

/* The CPUs the rendezvous waits for: those online or committed to join when the
 * first CPU began crash handling and still eligible to run, plus every CPU that
 * has entered crash handling. The two sets differ: a CPU that crashes before it
 * joins was never online, and one that joins after the first crash is never
 * signalled and not waited for. Each CPU records itself in crash_entered_mask
 * before it signals a sibling or joins, so a waiter sees every CPU that can
 * arrive.
 */
static uint64_t crash_participants(void)
{
    return (atomic_load_explicit(&crash_peers_at_entry, memory_order_acquire) &
            __atomic_load_n(&legal_cpu_bitmask, __ATOMIC_ACQUIRE)) |
           atomic_load_explicit(&crash_entered_mask, memory_order_acquire);
}

/* String literals only. */
#define CON_PUTS(s) con_write((s), sizeof(s) - 1)
#define CRASH_BUF_PUTS(cpu, s) crash_buf_append((cpu), (s), sizeof(s) - 1)

/* Decimal without the full formatter. */
static void crash_put_uint(unsigned v)
{
    char dec[10]; /* UINT_MAX has 10 digits */
    size_t i = sizeof dec;

    for (; i > 0; v /= 10) {
        dec[--i] = (char) ('0' + v % 10);
        if (v < 10)
            break;
    }
    con_write(dec + i, sizeof dec - i);
}

/* How long a crashing CPU waits for the other participants, and the iteration
 * cap that ends the wait whatever the time counter says.
 */
#define CRASH_RENDEZVOUS_MS 1000
#define CRASH_RENDEZVOUS_MAX_SPINS 500000000UL

/* Join the crash rendezvous and halt. Announce arrival, wait (bounded by this
 * hart's own counter and an iteration cap, not the timer subsystem, which may
 * be broken) for the other participants, then the winner of
 * crash_printer_picked prints every non-empty row through con_write; the
 * rendezvous alone keeps the console single-writer. A CPU that never arrives
 * only costs the wait; its empty row is skipped.
 */
void crash_rendezvous(void)
{
    uint64_t set, arrived;

    /* Every caller has already marked this CPU entered, so the participant set
     * below includes it.
     */
    atomic_fetch_or_explicit(&crash_arrived_mask, 1ULL << get_cpunum(),
                             memory_order_acq_rel);

    /* A lone crasher does not wait. Otherwise at least 50M iterations and
     * CRASH_RENDEZVOUS_MS of this hart's counter: iterations alone are tens of
     * milliseconds, which a sibling on a descheduled host vCPU can miss. The
     * iteration cap ends the wait if the counter does not advance; with the
     * clock rate unknown the time bound is zero.
     */
    uint64_t cps = qtimeptr ? qtimeptr->cycles_per_sec : 0;
    uint64_t wait = cps / 1000 * CRASH_RENDEZVOUS_MS;
    uint64_t t0 = r_time();

    arrived = atomic_load_explicit(&crash_arrived_mask, memory_order_acquire);
    set = crash_participants();
    for (volatile unsigned long i = 0;
         (arrived & set) != set &&
         (i < 50000000UL ||
          (i < CRASH_RENDEZVOUS_MAX_SPINS && r_time() - t0 < wait));
         i++) {
        __asm__ volatile("" ::: "memory");
        arrived =
            atomic_load_explicit(&crash_arrived_mask, memory_order_acquire);
        set = crash_participants();
    }

    if (atomic_exchange_explicit(&crash_printer_picked, 1,
                                 memory_order_acquire) == 0) {
        /* Headers are composed from fixed pieces, not ksnprintf. */
        CON_PUTS("\r\n=== CRASH DUMP ===\r\n");

        /* Walk every row, not num_processors: that is still 0 while startup
         * runs, so a startup crash() would print an empty dump. Rows nobody
         * wrote are skipped below.
         */
        for (unsigned cpu = 0; cpu < CONFIG_PROCESSORS_MAX; cpu++) {
            unsigned u = crash_buf_used[cpu];
            if (u == 0)
                continue;

            CON_PUTS("\r\n--- cpu ");
            crash_put_uint(cpu);
            CON_PUTS(" (");
            crash_put_uint(u);
            CON_PUTS(" bytes) ---\r\n");

            con_write(crash_buf[cpu], u);
        }
        CON_PUTS("\r\ncrash rendezvous: ");
        crash_put_uint(popcount64(arrived & set));
        CON_PUTS(" arrived, ");
        crash_put_uint(popcount64(set));
        CON_PUTS(" expected");
        CON_PUTS("\r\n=== END CRASH DUMP ===\r\n");
    }
    cpu_halt();
}

/* Append the message (fmt may be NULL) and the trace ring to this CPU's crash
 * row, then join the rendezvous. Never returns.
 */
void crash_halt(const char *fmt, ...)
{
    kprintf_crash_mode_on();

    if (fmt) {
        char buffer[KPRINTF_LINE];
        size_t len;
        va_list ap;
        va_start(ap, fmt);
        len = kvsnprintf(buffer, sizeof buffer, fmt, ap);
        va_end(ap);
        crash_buf_append(get_cpunum(), buffer, len);
        CRASH_BUF_PUTS(get_cpunum(), "\r\n");
    } else {
        CRASH_BUF_PUTS(get_cpunum(), "CRASH (no message)\r\n");
    }

    /* As the trap-handler crash path does, so invariant-check crashes keep the
     * recent trace context.
     */
    tr_dump_to_console();

    crash_rendezvous();
    /* NOTREACHED */
}
