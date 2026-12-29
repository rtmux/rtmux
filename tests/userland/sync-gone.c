/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * sync-gone - what a mutex is left as when the mapping a thread uses it through
 * goes, while others still have theirs.
 *
 * Each word lies on shared memory mapped twice. One thread uses the first
 * mapping, which goes; the checks use the second, as another process would: the
 * kernel tells mutexes apart by physical address, not by mapping or process.
 *
 * Once that thread has exited, a lock through the second mapping must end,
 * whatever the thread was told: with the mutex free, or with EOWNERDEAD
 * (robust) or ENOTRECOVERABLE (any other) if the thread owned it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/rtmux-core.h>
#include <sys/states.h>
#include <time.h>
#include <unistd.h>

/* The raw calls, as in user-ptr-negative.c: libc would touch the word itself. */
#include "../../internal/include/sys/calls.h"

#include "test-util.h"
#include "test.h"

#define PAGE 4096
#define GONE_SHM "/sync-gone"
#define GONE_LOCK_MS 3000 /* a lock that must end */
#define GONE_HELD_MS 50   /* one that must not */
#define GONE_WAIT_MS 5000

static long gone_call(long n, void *a, void *b)
{
    register long a7 __asm__("a7") = n;
    register long a0 __asm__("a0") = (long) a;
    register long a1 __asm__("a1") = (long) b;
    register long a2 __asm__("a2") = 0;
    register long a3 __asm__("a3") = 0;
    register long a4 __asm__("a4") = 0;
    register long a5 __asm__("a5") = 0;

    __asm__ volatile("ecall"
                     : "+r"(a0)
                     : "r"(a1), "r"(a2), "r"(a3), "r"(a4), "r"(a5), "r"(a7)
                     : "memory");
    return a0;
}

/* The two mappings of one new shared object of two pages. */
struct gone_map {
    char *user;  /* the thread under test's, a page of which goes */
    char *other; /* stays */
};

static bool gone_map_init(struct gone_map *m)
{
    flock_t space = {.l_whence = SEEK_SET, .l_len = 2 * PAGE};
    int fd;

    m->user = m->other = MAP_FAILED;
    (void) shm_unlink(GONE_SHM);
    fd = shm_open(GONE_SHM, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd == -1)
        return false;
    if (fcntl(fd, F_ALLOCSP, &space) != -1) {
        m->user = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        m->other = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    }
    (void) close(fd);
    (void) shm_unlink(GONE_SHM);
    return m->user != MAP_FAILED && m->other != MAP_FAILED;
}

static void gone_map_end(struct gone_map *m)
{
    if (m->user != MAP_FAILED)
        (void) munmap(m->user, 2 * PAGE);
    if (m->other != MAP_FAILED)
        (void) munmap(m->other, 2 * PAGE);
}

/* Lock word, waiting at most ms; the errno. */
static int gone_lock(sync_t *word, unsigned ms)
{
    uint64_t ns = ms * 1000000ULL;

    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_MUTEX, NULL, &ns, NULL);
    return (int) -gone_call(__KSYS_SYNC_MUTEX_LOCK, word, NULL);
}

/* As gone_lock, and unlocked again: a robust mutex left held would keep one of
 * this thread's 64 records after its mapping has gone.
 */
static int gone_lock_ends(sync_t *word)
{
    int rc = gone_lock(word, GONE_LOCK_MS);

    if (rc == EOK || rc == EOWNERDEAD)
        (void) gone_call(__KSYS_SYNC_MUTEX_UNLOCK, word, NULL);
    return rc;
}

static unsigned long gone_owner(const sync_t *word)
{
    return __atomic_load_n(&word->owner, __ATOMIC_ACQUIRE) & ~RTMUX_SYNC_WAITING;
}

static const struct {
    const char *name;
    long count;
    int dead; /* what a lock says once the owner is gone */
} gone_kinds[] = {
    {"robust", RTMUX_SYNC_ROBUST, EOWNERDEAD},
    {"plain", 0, ENOTRECOVERABLE},
    {"inheriting", RTMUX_SYNC_PRIOINHERIT, ENOTRECOVERABLE},
};
#define GONE_KINDS (sizeof gone_kinds / sizeof gone_kinds[0])

/* A condition waiter that the mutex is handed to after its mapping went. */
static struct {
    sync_t cond;
    sync_t *word, *other;
    _Atomic int tid, done, leave, queued_rc;
    unsigned long id;
    int rc;
} handed;

static void *handed_waiter(void *arg)
{
    (void) arg;
    handed.id = __tls()->__owner;
    atomic_store(&handed.tid, (int) pthread_self());
    if (gone_lock(handed.word, GONE_LOCK_MS) == EOK) {
        uint64_t ns = 2 * GONE_WAIT_MS * 1000000ULL;

        /* Bounded, so that a case that failed can still join this thread. */
        (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_CONDVAR, NULL, &ns, NULL);
        handed.rc = (int) -gone_call(__KSYS_SYNC_CONDVAR_WAIT, &handed.cond, handed.word);
    } else {
        handed.rc = -1;
    }
    atomic_store(&handed.done, 1);
    while (!atomic_load(&handed.leave))
        sleep_ms(1);
    return NULL;
}

static void *handed_contender(void *arg)
{
    (void) arg;
    atomic_store(&handed.queued_rc, gone_lock(handed.other, GONE_WAIT_MS));
    (void) gone_call(__KSYS_SYNC_MUTEX_UNLOCK, handed.other, NULL);
    return NULL;
}

static bool gone_wait_state(int fd, int tid, int state)
{
    for (int i = 0; i < GONE_WAIT_MS; i++, sleep_ms(1))
        if (test_tid_state(fd, tid) == state)
            return true;
    return false;
}

static bool gone_wait_flag(_Atomic int *flag)
{
    for (int i = 0; i < GONE_WAIT_MS && !atomic_load(flag); i++)
        sleep_ms(1);
    return atomic_load(flag) != 0;
}

/* The waiter is told EFAULT, but owns the mutex: it stays the owner while it
 * lives, and its exit must release the others, one queued then or one that comes
 * later.
 */
static void handed_case(unsigned kind, bool queued)
{
    struct gone_map m;
    char name[112], detail[128];
    int held = -1, after = -1;
    bool owned = false, ran = false;
    pthread_t t, c;
    int fd;

    snprintf(name, sizeof name, "%s mutex handed to a waiter whose mapping went, %s",
             gone_kinds[kind].name, queued ? "one more queued" : "none queued");
    memset(&handed, 0, sizeof handed);
    handed.cond.owner = RTMUX_SYNC_COND;
    if (!gone_map_init(&m) || (fd = test_proc_open(getpid())) < 0) {
        test_fail(name, "fixture: mapping or /proc failed");
        gone_map_end(&m);
        return;
    }
    handed.word = (sync_t *) m.user;
    handed.other = (sync_t *) m.other;
    handed.other->count = gone_kinds[kind].count;
    if (pthread_create(&t, NULL, handed_waiter, NULL) != 0) {
        test_fail(name, "fixture: no thread");
        goto out;
    }
    if (gone_wait_flag(&handed.tid) &&
        gone_wait_state(fd, atomic_load(&handed.tid), STATE_CONDVAR) &&
        gone_lock(handed.other, GONE_LOCK_MS) == EOK) {
        (void) gone_call(__KSYS_SYNC_CONDVAR_SIGNAL, &handed.cond, NULL);
        ran = gone_wait_state(fd, atomic_load(&handed.tid), STATE_MUTEX) &&
              munmap(m.user, 2 * PAGE) == 0;
        if (ran)
            m.user = MAP_FAILED;
        (void) gone_call(__KSYS_SYNC_MUTEX_UNLOCK, handed.other, NULL);
    }
    if (ran && (ran = gone_wait_flag(&handed.done))) {
        owned = gone_owner(handed.other) == handed.id;
        held = gone_lock(handed.other, GONE_HELD_MS);
        if (queued && pthread_create(&c, NULL, handed_contender, NULL) == 0) {
            for (int i = 0; i < GONE_WAIT_MS && !(handed.other->owner & RTMUX_SYNC_WAITING);
                 i++)
                sleep_ms(1);
            sleep_ms(5); /* from the bit to the queue */
        } else {
            queued = false;
        }
        atomic_store(&handed.leave, 1);
        (void) pthread_join(t, NULL);
        if (queued) {
            (void) pthread_join(c, NULL);
            after = atomic_load(&handed.queued_rc);
        } else {
            after = gone_lock_ends(handed.other);
        }
    } else {
        atomic_store(&handed.leave, 1);
        (void) pthread_join(t, NULL);
    }
    snprintf(detail, sizeof detail,
             "ran %d, waiter's errno %d, owner %d, while it lives %d, after %d (want %d)",
             ran, handed.rc, owned, held, after, gone_kinds[kind].dead);
    check(ran && handed.rc == EFAULT && owned && held == ETIMEDOUT &&
              after == gone_kinds[kind].dead,
          name, detail);
out:
    (void) close(fd);
    gone_map_end(&m);
}

void test_sync_gone(void)
{
    for (unsigned kind = 0; kind < GONE_KINDS; kind++) {
        handed_case(kind, false);
        handed_case(kind, true);
    }
}

/* A word across the two pages, count on the first and owner on the second, one
 * of which goes while a call is held between its locks (--sync-two-page). The
 * call may finish on the word that is left or fail with EFAULT, but must agree
 * with it: a lock that succeeds owns the mutex, one that fails does not.
 */
#define SPLIT_HOLD_MS "500"
#define SPLIT_TRIES 20
#define SPLIT_CV_MS 300

enum split_call { SPLIT_LOCK_FREE, SPLIT_LOCK_BUSY, SPLIT_UNLOCK, SPLIT_CONDVAR };

static struct {
    enum split_call call;
    bool release; /* a call that fails owning the mutex releases it by other */
    sync_t cond;
    sync_t *word, *other;
    _Atomic int ready, go, done, leave;
    unsigned long id;
    int rc, release_rc;
} split;

static void *split_caller(void *arg)
{
    (void) arg;
    split.id = __tls()->__owner;
    if (split.call == SPLIT_UNLOCK || split.call == SPLIT_CONDVAR)
        (void) gone_lock(split.word, GONE_LOCK_MS);
    atomic_store(&split.ready, 1);
    while (!atomic_load(&split.go))
        ;
    if (split.call == SPLIT_UNLOCK) {
        split.rc = (int) -gone_call(__KSYS_SYNC_MUTEX_UNLOCK, split.word, NULL);
    } else if (split.call == SPLIT_CONDVAR) {
        uint64_t ns = SPLIT_CV_MS * 1000000ULL;

        (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_CONDVAR, NULL, &ns, NULL);
        split.rc = (int) -gone_call(__KSYS_SYNC_CONDVAR_WAIT, &split.cond, split.word);
    } else {
        split.rc = gone_lock(split.word, GONE_LOCK_MS);
    }
    if (split.release && gone_owner(split.other) == split.id)
        split.release_rc = (int) -gone_call(__KSYS_SYNC_MUTEX_UNLOCK, split.other, NULL);
    atomic_store(&split.done, 1);
    while (!atomic_load(&split.leave))
        sleep_ms(1);
    return NULL;
}

/* One try; false if the page did not go within the hold, or the fixture failed.
 * bad: the outcome broke a rule.
 */
static bool split_try(enum split_call call,
                      unsigned kind,
                      unsigned page,
                      const char *site,
                      bool release,
                      bool *bad,
                      char *detail,
                      size_t cap)
{
    struct stall_watch watch = {.pid = -1, .last_pid = -1, .events = -1, .release = -1};
    bool held, unmapped = false, ended, owned, ok;
    char pid[16], op[32];
    struct gone_map m;
    sync_t *other;
    pthread_t t;
    int after, dead = gone_kinds[kind].dead;

    memset(&split, 0, sizeof split);
    if (!gone_map_init(&m)) {
        snprintf(detail, cap, "mapping failed");
        gone_map_end(&m);
        return false;
    }
    split.call = call;
    split.release = release;
    split.cond.owner = RTMUX_SYNC_COND;
    split.word = (sync_t *) (m.user + PAGE - offsetof(sync_t, owner));
    other = (sync_t *) (m.other + PAGE - offsetof(sync_t, owner));
    split.other = other;
    other->count = gone_kinds[kind].count;
    /* No live thread has owner 1: the lock takes its slow path. */
    other->owner = call == SPLIT_LOCK_BUSY ? 1 : 0;
    if (pthread_create(&t, NULL, split_caller, NULL) != 0) {
        snprintf(detail, cap, "no thread");
        gone_map_end(&m);
        return false;
    }
    while (!atomic_load(&split.ready))
        sleep_ms(1);
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    snprintf(op, sizeof op, "stall-%s", site);
    held = inject_run(op, pid, SPLIT_HOLD_MS) == 0 && stall_watch_start(&watch, site) == 0;
    atomic_store(&split.go, 1);
    if (held && (held = stall_watch_entered(&watch) != 0))
        unmapped = munmap(m.user + page * PAGE, PAGE) == 0;
    stall_watch_release(&watch);
    while (!atomic_load(&split.done))
        sleep_ms(1);
    ended = held && inject_run("site-ended", site, NULL) == 0;
    stall_watch_finish(&watch);
    if (!held)
        (void) inject_run(op, INJECT_PID_NONE, "1");

    owned = gone_owner(other) == split.id;
    atomic_store(&split.leave, 1);
    (void) pthread_join(t, NULL);
    after = gone_lock_ends(other);

    /* The mutex goes free or, left by a dead owner, says so. */
    ok = after == (owned || call == SPLIT_LOCK_BUSY ? dead : EOK);
    if (call == SPLIT_LOCK_FREE || call == SPLIT_LOCK_BUSY)
        ok = ok && (split.rc == EFAULT ? !owned
                    : split.rc == EOK || split.rc == EOWNERDEAD
                        ? owned
                        : split.rc == dead);
    else if (call == SPLIT_UNLOCK)
        ok = ok && (split.rc == EFAULT || (split.rc == EOK && !owned));
    else
        ok = ok && split.rc == EFAULT;
    if (release)
        ok = ok && split.release_rc == EOK && !owned;
    *bad = !ok;
    snprintf(detail, cap, "held=%d unmapped=%d in the hold=%d rc=%d release=%d owned=%d after=%d",
             held, unmapped, ended, split.rc, split.release_rc, owned, after);
    gone_map_end(&m);
    return unmapped && ended;
}

int sync_two_page(void)
{
    static const char *const calls[] = {
        [SPLIT_LOCK_FREE] = "lock of a free mutex",
        [SPLIT_LOCK_BUSY] = "lock of a held mutex",
        [SPLIT_UNLOCK] = "unlock",
        [SPLIT_CONDVAR] = "condition wait",
    };
    static const char *const sites[] = {"sync-probed", "sync-keyed"};

    if (sysconf(_SC_NPROCESSORS_ONLN) < 2 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    for (unsigned n = 0; n < 2 * 4 * GONE_KINDS * 4; n++) {
        unsigned call = n / (4 * GONE_KINDS) % 4, kind = n / 4 % GONE_KINDS;
        unsigned page = n / 2 % 2, site = n % 2;
        char name[128], detail[128];
        bool in_time = false, bad = true, release = n >= 4 * GONE_KINDS * 4;

        /* A free mutex is taken before the second point. */
        if (call == SPLIT_LOCK_FREE && site == 1)
            continue;
        /* A lock that fails owns nothing to release. */
        if (release && call != SPLIT_UNLOCK && call != SPLIT_CONDVAR)
            continue;
        for (int i = 0; i < SPLIT_TRIES && !in_time; i++)
            in_time = split_try((enum split_call) call, kind, page, sites[site], release, &bad,
                                detail, sizeof detail);
        snprintf(name, sizeof name, "%s%s (%s), the page of its %s gone at %s", calls[call],
                 release ? " then release" : "",
                 gone_kinds[kind].name, page ? "owner" : "count", sites[site]);
        printf("  INFO  %s: %s\n", name, detail);
        check(in_time && !bad, name, detail);
    }
    return 0;
}
