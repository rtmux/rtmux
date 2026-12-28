/*
 * Kernel logging: kprintf prototypes and LOGF_E/W/I/D/T. Safe to include from
 * kernel, roottask, and libc. E/I always print, W is rate-limited per call
 * site, D needs -v and T -vv (kopt.loglevel, common-options.c).
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _KERNEL_LOG_H_INCLUDED
#define _KERNEL_LOG_H_INCLUDED

#include <stdbool.h>
#include <stddef.h>
#include <stdarg.h>
#include <options.h>

#ifndef STRINGIZE
#define STRINGIZE_(x) #x
#define STRINGIZE(x) STRINGIZE_(x)
#endif

int kprintf(const char *fmt, ...);
void kprintf_raw(const char *buf, size_t len);

/* Per-call-site rate limit for caller-triggerable reports: a console write
 * costs hundreds of microseconds (kcall-dbgprint, docs/rt-budgets.md). The
 * first KPRINTF_RL_BURST print; then one in KPRINTF_RL_INTERVAL, at most once a
 * second, with the suppressed count. Assumption class: tuning. Revisit trigger:
 * a debugging session that needs the full stream.
 */
#define KPRINTF_RL_BURST 16
#define KPRINTF_RL_INTERVAL 1000

struct kprintf_ratelimit {
    unsigned long events;     /* reports seen at this site; atomic */
    unsigned long printed_at; /* events when the last line printed */
    unsigned long next_tick;  /* rdtime before which no line prints */
};

bool kprintf_rl_admit(struct kprintf_ratelimit *rl,
                      unsigned long *seen,
                      unsigned long *last);
void kprintf_rl_print(unsigned long seen,
                      unsigned long last,
                      const char *fmt,
                      ...);

/* kprintf with a per-site limiter; arguments are evaluated only if it prints.
 */
#define KPRINTF_RATELIMITED(fmt, ...)                                 \
    do {                                                              \
        static struct kprintf_ratelimit kprintf_rl_site_;             \
        unsigned long kprintf_rl_seen_, kprintf_rl_last_;             \
        if (kprintf_rl_admit(&kprintf_rl_site_, &kprintf_rl_seen_,    \
                             &kprintf_rl_last_))                      \
            kprintf_rl_print(kprintf_rl_seen_, kprintf_rl_last_, fmt, \
                             ##__VA_ARGS__);                          \
    } while (0)

/* kprintf that parks the line (flushed by this CPU's next kprintf) instead of
 * spinning for ever on a busy console lock. Callers with interrupts off only.
 */
int kprintf_bounded(unsigned spins, const char *fmt, ...);
void kprintf_flush_parked(unsigned spins);
#ifdef CONFIG_STALL_DETECTOR

/* kprintf_bounded() whose fallback is a lock-free console write, not a parked
 * line: for a report that must come out while the console owner is wedged.
 */
int kprintf_emergency(unsigned spins, const char *fmt, ...);
#endif
#ifdef CONFIG_DEBUG_INJECT
void kprintf_inject_hold(unsigned ms); /* hold the console lock, irqs off */
#endif
int ksprintf(char *buffer, const char *fmt, ...);
int ksnprintf(char *buffer, size_t len, const char *fmt, ...);
size_t kvsnprintf(char *buf, size_t buflen, const char *fmt, va_list ap);
void con_write(const char *buffer, size_t len);
int con_getchar(void);

/* Print and halt; crash(...) prefixes file:line. */
void crash_halt(const char *fmt, ...);
#define crash(...)                                                          \
    crash_halt("CRASH: " __FILE__ ":" STRINGIZE(__LINE__) __VA_OPT__(" — ") \
                   __VA_ARGS__)

/* SMP crash-dump rendezvous. kprintf_crash_mode_on() (idempotent) sends this
 * CPU's kprintf output to a private 4 KiB buffer, lock-free. crash_rendezvous()
 * halts: one printer, chosen by cmpxchg, emits every CPU's buffer in CPU-id
 * order as "--- cpu N (M bytes) ---" chunks. crash_halt() does both; call them
 * directly only to build a multi-line dump first (trap-handler.c).
 */
void kprintf_crash_mode_on(void);
void crash_rendezvous(void) __attribute__((noreturn));

/* Returns unless this CPU is already in crash mode (a trap during the dump);
 * then marks its buffer and joins crash_rendezvous().
 */
void crash_recursive_check(unsigned long scause,
                           unsigned long sepc,
                           unsigned long stval);

/* IPI_CRASH handler: log sepc and current tid/pid, then join the rendezvous. */
void crash_quiesce_self(void) __attribute__((noreturn));

/* Throwaway debug print, gone with NDEBUG; use LOGF_D/T for permanent ones. */
#ifndef NDEBUG
#define DBGOUT(fmt, ...) LOGF_T(fmt, ##__VA_ARGS__)
#else
#define DBGOUT(fmt, ...) ((void) 0)
#endif

#define LOGF_E(fmt, ...) kprintf("ERROR: " fmt, ##__VA_ARGS__)
#define LOGF_W(fmt, ...) KPRINTF_RATELIMITED("WARNING: " fmt, ##__VA_ARGS__)
#define LOGF_I(fmt, ...) kprintf(fmt, ##__VA_ARGS__)
#define LOGF_D(fmt, ...)                 \
    do {                                 \
        if (kopt.loglevel >= 1)          \
            kprintf(fmt, ##__VA_ARGS__); \
    } while (0)
#define LOGF_T(fmt, ...)                 \
    do {                                 \
        if (kopt.loglevel >= 2)          \
            kprintf(fmt, ##__VA_ARGS__); \
    } while (0)

/* Count a pass of a kernel loop that could spin forever and record its site,
 * for the dump (scripts/gdb/dump-state.gdb); no console output, which would
 * tear other lines. A relaxed add and a store, safe in any spin; NDEBUG strips
 * it. Gate a tight spin with a counter: if ((++spins & 0xFFFFF) == 0) ...
 */
#ifdef KERNEL_INTERNAL
#ifndef NDEBUG
extern unsigned long potn_inf_loop_marks; /* kernel/core/globals.c */
extern const char *potn_inf_loop_site;
#define MARK_POTN_INF_LOOP()                                                  \
    do {                                                                      \
        __atomic_fetch_add(&potn_inf_loop_marks, 1UL, __ATOMIC_RELAXED);      \
        __atomic_store_n(&potn_inf_loop_site,                                 \
                         __FILE__ ":" STRINGIZE(__LINE__), __ATOMIC_RELAXED); \
    } while (0)
#else
#define MARK_POTN_INF_LOOP() ((void) 0)
#endif
#endif /* KERNEL_INTERNAL */

#endif /* _KERNEL_LOG_H_INCLUDED */
