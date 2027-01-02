/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Thread-specific data: a key deleted and created again at the same index must
 * not hand a value stored under the old key to the new one, and a thread
 * storing into its own slot must take no lock however many threads use TSD
 * while others create and delete keys.
 */

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>

#include "test.h"

/* libc reports through this hook (lib/libc/internal/pthread-key.h): what is one
 * of these, n how many.
 */
#define TSD_KEY_MUTEX 1    /* _key_mutex taken */
#define TSD_KEYMUTEX 2     /* keymutex taken */
#define TSD_EVENTS 3

#define TSD_TIDS 4096
#define TSD_STACK (64 * 1024)

static atomic_uint tsd_count[TSD_EVENTS][TSD_TIDS];
static atomic_uint tsd_count_lost; /* reports from a tid past TSD_TIDS */

/* The held-lock check of the fast path: the thread whose tid is in tid keeps
 * its next _key_mutex, once req is set, until go is set or TSD_HOLD_MS pass,
 * with held set meanwhile.
 */
#define TSD_HOLD_MS 20000 /* far past a descheduled pair, inside FAST_CHILD_MS */
static struct {
    atomic_uint tid;
    atomic_int req, held, go;
} tsd_hold;

static void tsd_hold_lock(void)
{
    struct timespec t0, t;

    atomic_store(&tsd_hold.held, 1);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    do {
        (void) sched_yield();
        clock_gettime(CLOCK_MONOTONIC, &t);
    } while (!atomic_load(&tsd_hold.go) &&
             (t.tv_sec - t0.tv_sec) * 1000 +
                     (t.tv_nsec - t0.tv_nsec) / 1000000 <
                 TSD_HOLD_MS);
    atomic_store(&tsd_hold.held, 0);
}

void __rtmux_test_key_lock(int what, unsigned n)
{
    unsigned tid = (unsigned) pthread_self();

    if (what <= 0 || what >= TSD_EVENTS || tid >= TSD_TIDS) {
        atomic_fetch_add(&tsd_count_lost, 1);
        return;
    }
    atomic_fetch_add_explicit(&tsd_count[what][tid], n, memory_order_relaxed);
    if (what == TSD_KEY_MUTEX && tid == atomic_load(&tsd_hold.tid) &&
        atomic_exchange(&tsd_hold.req, 0))
        tsd_hold_lock();
}

static unsigned tsd_self_count(int what)
{
    unsigned tid = (unsigned) pthread_self();

    return tid < TSD_TIDS ? atomic_load(&tsd_count[what][tid]) : UINT_MAX;
}

static void tsd_self_reset(void)
{
    unsigned tid = (unsigned) pthread_self();

    if (tid < TSD_TIDS)
        for (int w = 0; w < TSD_EVENTS; w++)
            atomic_store(&tsd_count[w][tid], 0);
}

static int tsd_thread(pthread_t *t, void *(*fn)(void *), void *arg)
{
    pthread_attr_t attr;
    int rc;

    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, TSD_STACK);
    rc = pthread_create(t, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return rc;
}

/* Threads wait at a gate until every one of them exists, so that a failed
 * create leaves none stuck in a barrier: open (1) or closed (-1, they leave).
 */
static int tsd_gate_pass(atomic_int *gate)
{
    int g;

    while (!(g = atomic_load(gate)))
        (void) sched_yield();
    return g > 0;
}

/* Delete *key and create a key at the same index with destructor d. Other keys
 * created on the way are deleted again.
 *
 * Return value: 0, or a reason.
 */
static const char *tsd_recreate(pthread_key_t *key, void (*d)(void *))
{
    pthread_key_t extra[PTHREAD_KEYS_MAX], k;
    const char *why = "no key at the deleted index";
    int n = 0;

    if (pthread_key_delete(*key) != EOK)
        return "pthread_key_delete failed";
    while (n < PTHREAD_KEYS_MAX) {
        if (pthread_key_create(&k, d) != EOK) {
            why = "pthread_key_create failed";
            break;
        }
        if (k == *key) {
            why = NULL;
            break;
        }
        extra[n++] = k;
    }
    while (n > 0)
        (void) pthread_key_delete(extra[--n]);
    return why;
}

/* TSD key reuse */

#define REUSE_ROUNDS 10000
#define REUSE_THREADS 4

/* A value names the round (key generation) it was stored in. */
struct reuse_val {
    unsigned round;
    int thread;
};

static struct {
    pthread_barrier_t park, resume;
    pthread_key_t key;
    int old_value, new_value;
    atomic_int old_ran, new_got_old, new_got_new, new_other;
    atomic_int gate;
} reuse1;

static void reuse1_old_dtor(void *v)
{
    (void) v;
    atomic_fetch_add(&reuse1.old_ran, 1);
}

static void reuse1_new_dtor(void *v)
{
    if (v == &reuse1.old_value)
        atomic_fetch_add(&reuse1.new_got_old, 1);
    else if (v == &reuse1.new_value)
        atomic_fetch_add(&reuse1.new_got_new, 1);
    else
        atomic_fetch_add(&reuse1.new_other, 1);
}

/* arg non-NULL: also store a value through the new key before exiting. */
static void *reuse1_parked(void *arg)
{
    int ok;

    if (!tsd_gate_pass(&reuse1.gate))
        return (void *) 4;
    ok = pthread_setspecific(reuse1.key, &reuse1.old_value) == EOK &&
         pthread_getspecific(reuse1.key) == &reuse1.old_value;
    pthread_barrier_wait(&reuse1.park);
    /* Parked: the key is deleted and recreated now. */
    pthread_barrier_wait(&reuse1.resume);
    if (!ok)
        return (void *) 1;
    if (pthread_getspecific(reuse1.key) != NULL)
        return (void *) 2;
    if (arg && pthread_setspecific(reuse1.key, &reuse1.new_value) != EOK)
        return (void *) 3;
    return NULL;
}

static const char *reuse_parked_case(void)
{
    pthread_t keep, store;
    void *rk = (void *) -1, *rs = (void *) -1;
    const char *why = NULL;

    memset(&reuse1, 0, sizeof reuse1);
    if (pthread_key_create(&reuse1.key, reuse1_old_dtor) != EOK)
        return "pthread_key_create failed";
    pthread_barrier_init(&reuse1.park, NULL, 3);
    pthread_barrier_init(&reuse1.resume, NULL, 3);
    if (tsd_thread(&keep, reuse1_parked, NULL) != EOK) {
        why = "cannot create a thread";
        goto out_key;
    }
    if (tsd_thread(&store, reuse1_parked, &reuse1) != EOK) {
        why = "cannot create a thread";
        atomic_store(&reuse1.gate, -1);
        (void) pthread_join(keep, NULL);
        goto out_key;
    }
    atomic_store(&reuse1.gate, 1);
    pthread_barrier_wait(&reuse1.park);
    why = tsd_recreate(&reuse1.key, reuse1_new_dtor);
    pthread_barrier_wait(&reuse1.resume);
    pthread_join(keep, &rk);
    pthread_join(store, &rs);
    if (why)
        goto out_key;
    if (rk == (void *) 1 || rs == (void *) 1)
        why = "a value stored under the key did not read back";
    else if (rk == (void *) 2 || rs == (void *) 2)
        why = "a parked thread read its old value through the new key";
    else if (rk || rs)
        why = "a parked thread could not store through the new key";
    else if (atomic_load(&reuse1.old_ran))
        why = "the deleted key's destructor ran";
    else if (atomic_load(&reuse1.new_got_old))
        why = "the new destructor ran on a value of the deleted key";
    else if (atomic_load(&reuse1.new_other))
        why = "the new destructor ran on an unknown value";
    else if (atomic_load(&reuse1.new_got_new) != 1)
        why =
            "the new destructor did not receive the value stored after "
            "the recreate exactly once";
out_key:
    (void) pthread_key_delete(reuse1.key);
    pthread_barrier_destroy(&reuse1.park);
    pthread_barrier_destroy(&reuse1.resume);
    return why;
}

static struct {
    pthread_barrier_t set, made;
    pthread_key_t key;
    atomic_uint round; /* the generation the live key was created in */
    atomic_int stale, not_null, failed, gate;
    atomic_int ran[REUSE_THREADS]; /* destructor calls, by value's thread */
    const char *_Atomic why;       /* set by thread 0 */
    struct reuse_val vals[REUSE_THREADS];
} reuse2;

static void reuse2_dtor(void *v)
{
    const struct reuse_val *r = v;

    if (r->round != atomic_load(&reuse2.round))
        atomic_fetch_add(&reuse2.stale, 1);
    if (r->thread >= 0 && r->thread < REUSE_THREADS)
        atomic_fetch_add(&reuse2.ran[r->thread], 1);
}

static void *reuse2_worker(void *arg)
{
    int me = (int) (intptr_t) arg;
    struct reuse_val *v = &reuse2.vals[me];

    if (!tsd_gate_pass(&reuse2.gate))
        return NULL;
    for (unsigned r = 0; r < REUSE_ROUNDS; r++) {
        /* A value of this round, through this round's key; the value's memory
         * is reused, so the destructor check reads its round.
         */
        v->thread = me;
        v->round = r;
        if (pthread_setspecific(reuse2.key, v) != EOK)
            atomic_fetch_add(&reuse2.failed, 1);
        pthread_barrier_wait(&reuse2.set);
        if (me == 0) {
            const char *why = tsd_recreate(&reuse2.key, reuse2_dtor);

            if (why)
                atomic_store(&reuse2.why, why);
            atomic_store(&reuse2.round, r + 1);
        }
        pthread_barrier_wait(&reuse2.made);
        /* No key to use after a failed recreate: every thread leaves. */
        if (atomic_load(&reuse2.why))
            return NULL;
        if (pthread_getspecific(reuse2.key) != NULL)
            atomic_fetch_add(&reuse2.not_null, 1);
    }

    /* The odd threads exit holding the last deleted key's value, which no
     * destructor may receive; the even ones store one of the live key, which
     * its destructor receives.
     */
    if (me % 2 == 0) {
        v->round = REUSE_ROUNDS;
        if (pthread_setspecific(reuse2.key, v) != EOK)
            atomic_fetch_add(&reuse2.failed, 1);
    }
    return NULL;
}

static const char *reuse_rounds_case(void)
{
    pthread_t t[REUSE_THREADS];
    int made = 0;
    const char *why = NULL;

    memset(&reuse2, 0, sizeof reuse2);
    if (pthread_key_create(&reuse2.key, reuse2_dtor) != EOK)
        return "pthread_key_create failed";
    pthread_barrier_init(&reuse2.set, NULL, REUSE_THREADS);
    pthread_barrier_init(&reuse2.made, NULL, REUSE_THREADS);
    for (; made < REUSE_THREADS; made++)
        if (tsd_thread(&t[made], reuse2_worker, (void *) (intptr_t) made) !=
            EOK)
            break;
    if (made < REUSE_THREADS)
        why = "cannot create the round threads";
    atomic_store(&reuse2.gate, why ? -1 : 1);
    for (int i = 0; i < made; i++)
        pthread_join(t[i], NULL);
    if (why)
        ;
    else if (atomic_load(&reuse2.why))
        why = atomic_load(&reuse2.why);
    else if (atomic_load(&reuse2.failed))
        why = "pthread_setspecific failed on a live key";
    else if (atomic_load(&reuse2.not_null))
        why = "a get after the recreate returned a value of the deleted key";
    else if (atomic_load(&reuse2.stale))
        why = "a destructor ran on a value of another generation";
    else
        for (int i = 0; i < REUSE_THREADS && !why; i++)
            if (atomic_load(&reuse2.ran[i]) != (i % 2 == 0))
                why =
                    "the live key's destructor did not run exactly once on "
                    "each value of it, and never on the others";
    (void) pthread_key_delete(reuse2.key);
    pthread_barrier_destroy(&reuse2.set);
    pthread_barrier_destroy(&reuse2.made);
    return why;
}

/* A key deleted and created again at the same index: a thread parked holding a
 * value under the old key reads NULL through the new one, its exit runs no
 * destructor on the old value, and the new destructor receives a value stored
 * after the recreate. Then 10 000 rounds of the same with 4 threads: set, a
 * barrier, delete and create, a barrier, a get that must be NULL.
 */
static void tsd_key_reuse(void)
{
    const char *why = reuse_parked_case();

    if (!why)
        why = reuse_rounds_case();
    check(!why, "TSD key reuse", why);
}

/* TSD fast path */

#define FAST_PAIRS 10000
#define FAST_USERS_MAX 64
#define FAST_BATCH 64
#define FAST_WAIT_YIELDS 1000000
#define FAST_CHILD_MS 120000 /* a case's process, under TCG */

static struct {
    pthread_barrier_t used, hi_made, hi_set, done;
    pthread_key_t key, user_key;
    atomic_int stop, churn_failed, users_failed, mismatch, gate;
    atomic_uint churned; /* create and delete pairs done */
    atomic_int req, ack; /* a pair asked for after the first batch, done */
    atomic_int hi_key;   /* the highest of the 64 keys, or -1 */
    unsigned churn_during;
    unsigned warm_key_mutex, warm_keymutex, churn_key_mutex;
    int warm_failed;
    int hold; /* the held-lock pair: 1 done while held, 2 not, 3 never held */
} fast;

/* Each uses TSD, then stays until the case is over. */
static void *fast_user(void *arg)
{
    (void) arg;
    if (!tsd_gate_pass(&fast.gate))
        return NULL;
    if (pthread_setspecific(fast.user_key, &fast) != EOK)
        atomic_fetch_add(&fast.users_failed, 1);
    pthread_barrier_wait(&fast.used);
    /* With 64 users, each also stores a value under the highest key. */
    pthread_barrier_wait(&fast.hi_made);
    if (atomic_load(&fast.hi_key) >= 0 &&
        pthread_setspecific(atomic_load(&fast.hi_key), &fast) != EOK)
        atomic_fetch_add(&fast.users_failed, 1);
    /* Growing the block for it kept the value stored before. */
    if (pthread_getspecific(fast.user_key) != &fast)
        atomic_fetch_add(&fast.users_failed, 1);
    pthread_barrier_wait(&fast.hi_set);
    pthread_barrier_wait(&fast.done);
    return NULL;
}

static void *fast_churn(void *arg)
{
    (void) arg;
    tsd_self_reset();
    atomic_store(&tsd_hold.tid, (unsigned) pthread_self());
    do {
        pthread_key_t k;
        /* Read before the pair: the acknowledgement covers a whole pair. */
        int asked = atomic_load(&fast.req);

        if (pthread_key_create(&k, NULL) != EOK ||
            pthread_key_delete(k) != EOK) {
            atomic_fetch_add(&fast.churn_failed, 1);
            break;
        }
        atomic_fetch_add(&fast.churned, 1);
        if (asked)
            atomic_store(&fast.ack, 1);
        /* Let the warmed thread run on a single hart under SCHED_FIFO. */
        (void) sched_yield();
    } while (!atomic_load(&fast.stop));
    fast.churn_key_mutex = tsd_self_count(TSD_KEY_MUTEX);
    return NULL;
}

static void *fast_warm(void *arg)
{
    static int vals[FAST_PAIRS];

    (void) arg;
    /* Warm: this allocates the slot, under the locks. */
    if (pthread_setspecific(fast.key, &vals[0]) != EOK) {
        fast.warm_failed = 1;
        return NULL;
    }
    /* Run the pairs while the churn thread loops. */
    while (!atomic_load(&fast.churned) && !atomic_load(&fast.churn_failed))
        (void) sched_yield();
    tsd_self_reset();
    for (int i = 0; i < FAST_PAIRS; i++) {
        /* After the first batch, ask the churn thread for a create and delete
         * begun after the asking, and wait until it is done: it falls between
         * this thread's measured pairs.
         */
        if (i == FAST_BATCH) {
            atomic_store(&fast.req, 1);
            for (int y = 0; y < FAST_WAIT_YIELDS && !atomic_load(&fast.ack) &&
                            !atomic_load(&fast.churn_failed);
                 y++)
                (void) sched_yield();
            fast.churn_during = (unsigned) atomic_load(&fast.ack);
            /* The churn of another key left this thread's value alone. */
            if (pthread_getspecific(fast.key) != &vals[i - 1])
                atomic_fetch_add(&fast.mismatch, 1);
        }
        if (pthread_setspecific(fast.key, &vals[i]) != EOK ||
            pthread_getspecific(fast.key) != &vals[i])
            atomic_fetch_add(&fast.mismatch, 1);
        /* Let the churn thread in between pairs on a single hart. */
        if (i % FAST_BATCH == FAST_BATCH - 1)
            (void) sched_yield();
    }

    /* One more pair while the churn thread holds _key_mutex: it must end before
     * the hold does, which a pair that waits for the lock cannot.
     */
    atomic_store(&tsd_hold.req, 1);
    for (int y = 0; y < FAST_WAIT_YIELDS && !atomic_load(&tsd_hold.held) &&
                    !atomic_load(&fast.churn_failed);
         y++)
        (void) sched_yield();
    if (!atomic_load(&tsd_hold.held)) {
        fast.hold = 3;
    } else {
        int ok = pthread_setspecific(fast.key, &vals[0]) == EOK &&
                 pthread_getspecific(fast.key) == &vals[0];

        fast.hold = ok && atomic_load(&tsd_hold.held) ? 1 : 2;
    }
    atomic_store(&tsd_hold.go, 1);
    fast.warm_key_mutex = tsd_self_count(TSD_KEY_MUTEX);
    fast.warm_keymutex = tsd_self_count(TSD_KEYMUTEX);
    return NULL;
}

/* Create the 64 keys of the delete check; the highest goes in hi_key.
 * Return value: how many were created.
 */
static int fast_make_keys(pthread_key_t *k)
{
    int n = 0;
    pthread_key_t hi = -1;

    for (; n < FAST_USERS_MAX; n++) {
        if (pthread_key_create(&k[n], NULL) != EOK)
            break;
        if (k[n] > hi)
            hi = k[n];
    }
    atomic_store(&fast.hi_key, n == FAST_USERS_MAX ? hi : -1);
    return n;
}

/* With 64 TSD users, each holding a value under the highest of 64 keys: the
 * lower 63 deleted, then the highest, which must take no keymutex (the lock a
 * delete took to walk the threads' slots). The keys are deleted either way.
 */
static const char *fast_delete_case(pthread_key_t *k,
                                    int n,
                                    char *buf,
                                    size_t len)
{
    pthread_key_t hi = atomic_load(&fast.hi_key);
    const char *why = NULL;

    if (n < FAST_USERS_MAX) {
        while (n > 0)
            (void) pthread_key_delete(k[--n]);
        return "cannot create 64 keys";
    }
    for (int i = 0; i < n; i++)
        if (k[i] != hi && pthread_key_delete(k[i]) != EOK)
            why = "a delete of the lower keys failed";
    tsd_self_reset();
    if (why) {
        (void) pthread_key_delete(hi);
    } else if (pthread_key_delete(hi) != EOK) {
        why = "pthread_key_delete failed";
    } else if (tsd_self_count(TSD_KEYMUTEX)) {
        snprintf(buf, len, "the last delete took keymutex %u times",
                 tsd_self_count(TSD_KEYMUTEX));
        why = buf;
    }
    return why;
}

/* users threads that have used TSD: users - 1 that stay, and the warmed one. */
static const char *fast_path_case(int users, char *buf, size_t len)
{
    pthread_t u[FAST_USERS_MAX], warm, churn;
    pthread_key_t keys[FAST_USERS_MAX];
    int made = 0, nkeys = 0;
    const char *why = NULL;

    memset(&fast, 0, sizeof fast);
    atomic_store(&tsd_hold.tid, UINT_MAX);
    atomic_store(&tsd_hold.req, 0);
    atomic_store(&tsd_hold.go, 0);
    if (pthread_key_create(&fast.key, NULL) != EOK)
        return "pthread_key_create failed";
    if (pthread_key_create(&fast.user_key, NULL) != EOK) {
        (void) pthread_key_delete(fast.key);
        return "pthread_key_create failed";
    }
    pthread_barrier_init(&fast.used, NULL, (unsigned) users);
    pthread_barrier_init(&fast.hi_made, NULL, (unsigned) users);
    pthread_barrier_init(&fast.hi_set, NULL, (unsigned) users);
    pthread_barrier_init(&fast.done, NULL, (unsigned) users);
    for (; made < users - 1; made++)
        if (tsd_thread(&u[made], fast_user, NULL) != EOK)
            break;
    if (made < users - 1) {
        why = "cannot create the TSD users";
        atomic_store(&fast.gate, -1);
        goto out;
    }
    atomic_store(&fast.gate, 1);
    pthread_barrier_wait(&fast.used);

    if (tsd_thread(&churn, fast_churn, NULL) != EOK) {
        why = "cannot create the churn thread";
    } else {
        if (tsd_thread(&warm, fast_warm, NULL) != EOK) {
            why = "cannot create the warmed thread";
        } else {
            pthread_join(warm, NULL);
        }
        atomic_store(&fast.stop, 1);
        pthread_join(churn, NULL);
    }
    if (why)
        ;
    else if (atomic_load(&fast.users_failed) || fast.warm_failed)
        why = "pthread_setspecific failed on a live key";
    else if (atomic_load(&fast.churn_failed))
        why = "the churn thread's create or delete failed";
    else if (atomic_load(&fast.mismatch))
        why = "a get did not return the value just stored";
    else if (fast.warm_key_mutex || fast.warm_keymutex) {
        snprintf(buf, len,
                 "the warmed thread took _key_mutex %u and keymutex %u times",
                 fast.warm_key_mutex, fast.warm_keymutex);
        why = buf;
    } else if (!fast.churn_during) {
        why = "the churn thread completed no pair between the measured pairs";
    } else if (fast.hold == 3) {
        why = "the churn thread never held _key_mutex for the held-lock pair";
    } else if (fast.hold != 1) {
        why = "a set and get on the warmed slot waited for a held _key_mutex";
    } else if (!fast.churn_key_mutex) {
        why =
            "the churn thread's _key_mutex was never counted (hook not "
            "called)";
    }
    /* The users store under the highest key, if there is to be a check. */
    atomic_store(&fast.hi_key, -1);
    if (!why && users == FAST_USERS_MAX)
        nkeys = fast_make_keys(keys);
    pthread_barrier_wait(&fast.hi_made);
    pthread_barrier_wait(&fast.hi_set);
    if (!why && users == FAST_USERS_MAX) {
        if (atomic_load(&fast.users_failed))
            why = "pthread_setspecific failed on a live key";
        else
            why = fast_delete_case(keys, nkeys, buf, len);
        nkeys = 0;
    }
    while (nkeys > 0)
        (void) pthread_key_delete(keys[--nkeys]);
    pthread_barrier_wait(&fast.done);
out:
    for (int i = 0; i < made; i++)
        pthread_join(u[i], NULL);
    (void) pthread_key_delete(fast.key);
    (void) pthread_key_delete(fast.user_key);
    pthread_barrier_destroy(&fast.used);
    pthread_barrier_destroy(&fast.hi_made);
    pthread_barrier_destroy(&fast.hi_set);
    pthread_barrier_destroy(&fast.done);
    return why;
}

/* A warmed thread's 10 000 set and get pairs on its allocated slot take no TSD
 * lock while another thread creates and deletes keys, with 1 and with 64
 * threads that have used TSD; the churn thread's own count is the positive
 * control. With 64, the last of 64 keys to go costs nothing per thread.
 */
int tsd_fast_child(const char *users)
{
    char buf[160];
    int n = atoi(users);
    const char *why = n < 1 || n > FAST_USERS_MAX
                          ? "bad user count"
                          : fast_path_case(n, buf, sizeof buf);

    if (!why && atomic_load(&tsd_count_lost))
        why = "a TSD report came from a thread id past the counters";
    if (why)
        printf("tsd-fast-child %d: %s\n", n, why);
    return why ? 1 : 0;
}

/* Each count in a fresh process, whose only threads that have used TSD are the
 * case's own.
 */
static void tsd_fast_path(void)
{
    static const char *const users[] = {"1", "64"};
    const char *why = NULL;

    /* Both run even after a failure: each process reports its own. */
    for (unsigned i = 0; i < sizeof users / sizeof users[0]; i++) {
        char *argv[] = {"syscall_testing", "--tsd-fast-child",
                        (char *) users[i], NULL};
        pid_t pid;
        int st, rc;

        rc = posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL);
        const char *fail = NULL;

        if (rc != 0)
            fail = "cannot spawn the case's process";
        else if (!test_waitpid_ms(pid, &st, FAST_CHILD_MS))
            fail = test_kill_reap_ms(pid, &st, FAST_CHILD_MS)
                       ? "the case's process did not finish and was killed"
                       : "the case's process could not be reaped";
        else if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
            fail = "the case failed in its process (see tsd-fast-child)";
        if (!why)
            why = fail;
    }
    check(!why, "TSD fast path", why);
}

void test_tsd(void)
{
    printf("\n[tsd]\n");
    tsd_key_reuse();
    tsd_fast_path();
}
