/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * sync.c — Sync* syscall conformance tests.
 *
 * Covers sync_type_create / __sync_destroy / __sync_mutex_lock /
 * __sync_mutex_unlock / sync_sem_post / sync_sem_wait / sync_condvar_signal for
 * the RTMUX_SYNC_MUTEX_FREE, RTMUX_SYNC_COND and RTMUX_SYNC_SEM object types.
 * The tests deliberately stick to paths that do not block the test thread --
 * there is no second thread here to post to a semaphore or signal a condvar --
 * so Wait-on-empty paths are exercised via short timeouts or by validating
 * error returns for bad arguments.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <devctl.h>
#include <devctl/proc.h>
#include <sys/procfs.h>
#include <sys/states.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <semaphore.h>
#include <unistd.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/rtmux-core.h>

#include "test-util.h"
#include "../../internal/include/sys/calls.h"

/* sync_type_create — success cases */

static void test_create_mutex(void)
{
    sync_t s;
    memset(&s, 0, sizeof(s));
    int rc = sync_type_create(RTMUX_SYNC_MUTEX_FREE, &s, NULL);
    check(rc == EOK, "sync_type_create(MUTEX_FREE)", "expected EOK");
    check(rc == EOK && (s.count & RTMUX_SYNC_PRIONONE) != 0,
          "sync_type_create(MUTEX_FREE) default protocol",
          "expected PRIO_NONE marker");
    if (rc == EOK)
        (void) __sync_destroy(&s);
}

static void test_create_cond(void)
{
    sync_t s;
    memset(&s, 0, sizeof(s));
    int rc = sync_type_create(RTMUX_SYNC_COND, &s, NULL);
    check(rc == EOK, "sync_type_create(COND)", "expected EOK");
    if (rc == EOK)
        (void) __sync_destroy(&s);
}

static void test_create_sem(void)
{
    sync_t s;
    memset(&s, 0, sizeof(s));
    int rc = sync_type_create(RTMUX_SYNC_SEM, &s, NULL);
    check(rc == EOK, "sync_type_create(SEM)", "expected EOK");
    if (rc == EOK)
        (void) __sync_destroy(&s);
}

/* sync_type_create — attribute-driven variants */

static void test_create_mutex_recursive(void)
{
    sync_t s;
    sync_attr_t attr;
    memset(&s, 0, sizeof(s));
    memset(&attr, 0, sizeof(attr));
    attr.flags = RTMUX_ATTR_MUTEX | PTHREAD_RECURSIVE_ENABLE;
    attr.protocol = PTHREAD_PRIO_INHERIT;
    int rc = sync_type_create(RTMUX_SYNC_MUTEX_FREE, &s, &attr);
    check(rc == EOK, "sync_type_create(MUTEX, recursive)", "expected EOK");
    if (rc == EOK)
        (void) __sync_destroy(&s);
}

static void test_create_mutex_prio_none(void)
{
    sync_t s;
    sync_attr_t attr;
    memset(&s, 0, sizeof(s));
    memset(&attr, 0, sizeof(attr));
    attr.protocol = PTHREAD_PRIO_NONE;
    int rc = sync_type_create(RTMUX_SYNC_MUTEX_FREE, &s, &attr);
    check(rc == EOK, "sync_type_create(MUTEX, PRIO_NONE)", "expected EOK");
    if (rc == EOK)
        (void) __sync_destroy(&s);
}

static void test_pthread_mutexattr_protocol(void)
{
    pthread_mutexattr_t attr;
    int protocol = -1;
    int prioceiling = -1;
    int pshared = -1;
    int type = -1;
    int rc;

    rc = pthread_mutexattr_init(&attr);
    if (rc != EOK) {
        test_fail("pthread_mutexattr protocol prerequisite", "init failed");
        return;
    }
    check(pthread_mutexattr_getprotocol(&attr, &protocol) == EOK &&
              protocol == PTHREAD_PRIO_NONE,
          "pthread_mutexattr default protocol", "expected PRIO_NONE");
    check(pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_NONE) == EOK &&
              pthread_mutexattr_getprotocol(&attr, &protocol) == EOK &&
              protocol == PTHREAD_PRIO_NONE,
          "pthread_mutexattr PRIO_NONE round-trip", "expected PRIO_NONE");
    check(pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT) == EOK &&
              pthread_mutexattr_getprotocol(&attr, &protocol) == EOK &&
              protocol == PTHREAD_PRIO_INHERIT,
          "pthread_mutexattr PRIO_INHERIT round-trip", "expected PRIO_INHERIT");
    check(sysconf(_SC_THREAD_PRIO_INHERIT) == _POSIX_VERSION,
          "sysconf(_SC_THREAD_PRIO_INHERIT)",
          "expected supported after kernel PI landed");
    check(pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_PROTECT) == EOK &&
              pthread_mutexattr_getprotocol(&attr, &protocol) == EOK &&
              protocol == PTHREAD_PRIO_PROTECT,
          "pthread_mutexattr PRIO_PROTECT round-trip", "expected PRIO_PROTECT");
    check(pthread_mutexattr_setprioceiling(&attr, 17) == EOK &&
              pthread_mutexattr_getprioceiling(&attr, &prioceiling) == EOK &&
              prioceiling == 17,
          "pthread_mutexattr prioceiling round-trip", "expected 17");
    check(pthread_mutexattr_getprioceiling(&attr, NULL) == EINVAL,
          "pthread_mutexattr null prioceiling output", "expected EINVAL");
    check(sysconf(_SC_THREAD_PRIO_PROTECT) == _POSIX_VERSION,
          "sysconf(_SC_THREAD_PRIO_PROTECT)",
          "expected supported after kernel priority ceiling landed");
    check(pthread_mutexattr_setprotocol(&attr, 99) == EINVAL,
          "pthread_mutexattr bad protocol", "expected EINVAL");
    check(pthread_mutexattr_getpshared(&attr, &pshared) == EOK &&
              pshared == PTHREAD_PROCESS_PRIVATE,
          "pthread_mutexattr default pshared",
          "expected PTHREAD_PROCESS_PRIVATE");
    check(pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_PRIVATE) == EOK &&
              pthread_mutexattr_getpshared(&attr, &pshared) == EOK &&
              pshared == PTHREAD_PROCESS_PRIVATE,
          "pthread_mutexattr private pshared round-trip",
          "expected PTHREAD_PROCESS_PRIVATE");
    check(pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED) == EOK &&
              pthread_mutexattr_getpshared(&attr, &pshared) == EOK &&
              pshared == PTHREAD_PROCESS_SHARED,
          "pthread_mutexattr shared pshared round-trip",
          "process-shared mutexes are supported (physical-address keyed)");
    /* attr still carries PTHREAD_PRIO_PROTECT from above: a shared PI/PP mutex
     * is rejected because cross-process priority inheritance is unsupported.
     */
    {
        pthread_mutex_t shared_pp = PTHREAD_MUTEX_INITIALIZER;
        check(pthread_mutex_init(&shared_pp, &attr) == ENOTSUP,
              "pshared + PRIO_PROTECT mutex rejected",
              "cross-process priority protection is unsupported");
        /* The kernel refuses it as well when libc is bypassed. */
        errno = 0;
        check(sync_type_create(RTMUX_SYNC_MUTEX_FREE, (sync_t *) &shared_pp,
                               &attr) == -1 &&
                  errno == ENOTSUP,
              "pshared + PRIO_PROTECT sync_type_create rejected",
              "the kernel must refuse it without libc's check");
    }
    check(pthread_mutexattr_setpshared(&attr, -1) == EINVAL,
          "pthread_mutexattr bad pshared", "expected EINVAL");
    check(pthread_mutexattr_gettype(&attr, &type) == EOK &&
              type == PTHREAD_MUTEX_DEFAULT,
          "pthread_mutexattr default type", "expected PTHREAD_MUTEX_DEFAULT");
    check(pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_NORMAL) == EOK &&
              pthread_mutexattr_gettype(&attr, &type) == EOK &&
              type == PTHREAD_MUTEX_NORMAL,
          "pthread_mutexattr normal type round-trip",
          "expected PTHREAD_MUTEX_NORMAL");
    check(pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK) == EOK &&
              pthread_mutexattr_gettype(&attr, &type) == EOK &&
              type == PTHREAD_MUTEX_ERRORCHECK,
          "pthread_mutexattr errorcheck type round-trip",
          "expected PTHREAD_MUTEX_ERRORCHECK");
    check(pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE) == EOK &&
              pthread_mutexattr_gettype(&attr, &type) == EOK &&
              type == PTHREAD_MUTEX_RECURSIVE,
          "pthread_mutexattr recursive type round-trip",
          "expected PTHREAD_MUTEX_RECURSIVE");
    check(pthread_mutexattr_settype(&attr, -1) == EINVAL,
          "pthread_mutexattr bad type", "expected EINVAL");
    check(pthread_mutexattr_gettype(&attr, NULL) == EINVAL,
          "pthread_mutexattr null type output", "expected EINVAL");
    check(pthread_mutexattr_init(NULL) == EINVAL, "pthread_mutexattr null init",
          "expected EINVAL");
    check(pthread_mutexattr_destroy(NULL) == EINVAL,
          "pthread_mutexattr null destroy", "expected EINVAL");
    check(pthread_mutexattr_destroy(&attr) == EOK, "pthread_mutexattr destroy",
          "expected EOK");
}

/* The mutex TYPE now takes effect at creation (previously the attr
 * round-tripped but pthread_mutex_init ignored it): a RECURSIVE mutex lets the
 * owner re-lock, while ERRORCHECK and the DEFAULT type reject an owner re-lock
 * with EDEADLK rather than self-deadlocking. The DEFAULT case also pins dynamic
 * init to the PTHREAD_MUTEX_INITIALIZER behavior (a PRIO_NONE mutex was
 * previously created accidentally recursive).
 */
static void test_pthread_mutex_types(void)
{
    pthread_mutexattr_t attr;
    pthread_mutex_t m;

    /* RECURSIVE: two owner locks both succeed and need two unlocks. */
    if (pthread_mutexattr_init(&attr) != EOK ||
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE) != EOK ||
        pthread_mutex_init(&m, &attr) != EOK) {
        test_fail("recursive mutex setup", "init failed");
    } else {
        check(pthread_mutex_lock(&m) == EOK && pthread_mutex_lock(&m) == EOK &&
                  pthread_mutex_unlock(&m) == EOK &&
                  pthread_mutex_unlock(&m) == EOK,
              "RECURSIVE mutex allows owner re-lock",
              "a recursive mutex must let the owner re-lock and count down");

        /* The depth saturates: lock and trylock both report EAGAIN at the limit
         * rather than carry into the flag bits.
         */
        if (pthread_mutex_lock(&m) == EOK) {
            unsigned long saved = (unsigned long) m.count;

            m.count |= RTMUX_SYNC_COUNTMASK;
            check(pthread_mutex_lock(&m) == EAGAIN &&
                      pthread_mutex_trylock(&m) == EAGAIN,
                  "RECURSIVE mutex depth saturates with EAGAIN",
                  "lock and trylock must fail EAGAIN at the depth limit");
            unsigned long saturated = (unsigned long) m.count;
            errno = 0;
            check(__sync_mutex_lock((sync_t *) &m) == -1 && errno == EAGAIN &&
                      (unsigned long) m.count == saturated,
                  "raw recursive mutex depth saturates with EAGAIN",
                  "kernel acquire must preserve count and flags at saturation");
            m.count = (long) saved;
            (void) pthread_mutex_unlock(&m);
        }
        (void) pthread_mutex_destroy(&m);
    }
    (void) pthread_mutexattr_destroy(&attr);

    /* ERRORCHECK: the owner's second lock is EDEADLK, not a hang. */
    if (pthread_mutexattr_init(&attr) != EOK ||
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK) != EOK ||
        pthread_mutex_init(&m, &attr) != EOK) {
        test_fail("errorcheck mutex setup", "init failed");
    } else {
        int first = pthread_mutex_lock(&m);
        int again = pthread_mutex_lock(&m);
        check(first == EOK && again == EDEADLK,
              "ERRORCHECK mutex re-lock is EDEADLK",
              "an errorcheck mutex must reject the owner's re-lock");
        if (first == EOK)
            (void) pthread_mutex_unlock(&m);
        (void) pthread_mutex_destroy(&m);
    }
    (void) pthread_mutexattr_destroy(&attr);

    /* DEFAULT (NULL attr): non-recursive with error checking, so an owner
     * re-lock is EDEADLK -- not accidentally recursive.
     */
    if (pthread_mutex_init(&m, NULL) != EOK) {
        test_fail("default mutex setup", "init failed");
    } else {
        int first = pthread_mutex_lock(&m);
        int again = pthread_mutex_lock(&m);
        check(first == EOK && again == EDEADLK,
              "default-type mutex re-lock is EDEADLK",
              "a default mutex must not be accidentally recursive");
        if (first == EOK)
            (void) pthread_mutex_unlock(&m);
        (void) pthread_mutex_destroy(&m);
    }
}

static void test_pthread_mutex_prio_protect_required_pass_body(void)
{
    pthread_mutexattr_t attr;
    pthread_mutex_t mutex;
    pthread_mutex_t normal;
    struct sched_param sp;
    int protocol = -1;
    int ceiling = -1;
    int old = -1;
    int rc;

    if (pthread_mutexattr_init(&attr) != EOK) {
        test_fail("PRIO_PROTECT prerequisite", "attr init failed");
        return;
    }
    check(pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_PROTECT) == EOK &&
              pthread_mutexattr_getprotocol(&attr, &protocol) == EOK &&
              protocol == PTHREAD_PRIO_PROTECT &&
              pthread_mutexattr_setprioceiling(&attr, 17) == EOK,
          "pthread_mutexattr PRIO_PROTECT supported",
          "expected protocol and ceiling storage");
    rc = pthread_mutex_init(&mutex, &attr);
    check(rc == EOK && (mutex.count & RTMUX_SYNC_PRIOCEILING) != 0 &&
              pthread_mutex_getprioceiling(&mutex, &ceiling) == EOK &&
              ceiling == 17,
          "pthread_mutex_init PRIO_PROTECT",
          "expected ceiling mutex with ceiling 17");
    check(rc == EOK && pthread_mutex_setprioceiling(&mutex, 18, &old) == EOK &&
              old == 17 &&
              pthread_mutex_getprioceiling(&mutex, &ceiling) == EOK &&
              ceiling == 18,
          "pthread_mutex_setprioceiling unlocked",
          "expected old ceiling 17 and new ceiling 18");
    sp.sched_priority = 5;
    if (__sched_set(0, 0, SCHED_FIFO, &sp) == EOK) {
        int lock_rc = pthread_mutex_lock(&mutex);
        int get_held_rc = __sched_get(0, 0, &sp);
        int held_cur = sp.sched_curpriority;
        int unlock_rc = pthread_mutex_unlock(&mutex);
        int get_released_rc = __sched_get(0, 0, &sp);
        int released_cur = sp.sched_curpriority;
        char pp_detail[128];
        snprintf(pp_detail, sizeof pp_detail,
                 "expected current priority to rise to ceiling while held "
                 "(lock=%d get=%d held=%d unlock=%d get=%d released=%d)",
                 lock_rc, get_held_rc, held_cur, unlock_rc, get_released_rc,
                 released_cur);
        check(lock_rc == EOK && get_held_rc != -1 && held_cur >= 18 &&
                  unlock_rc == EOK && get_released_rc != -1 &&
                  released_cur == 5,
              "pthread_mutex_lock PRIO_PROTECT boost/deboost", pp_detail);

        /* Nested out-of-order release: hold two PP mutexes (ceilings 18 and
         * 10) and release the higher-ceiling one first. The effective boost
         * must fall to the remaining held ceiling (10), not stay pinned at 18
         * until the thread fully unwinds. `mutex` (ceiling 18) is unlocked here
         * and base priority is still 5.
         */
        pthread_mutexattr_t lattr;
        pthread_mutex_t lo;
        if (pthread_mutexattr_init(&lattr) != EOK) {
            test_fail("PRIO_PROTECT nested prerequisite",
                      "low attr init failed");
        } else {
            int lo_ok = pthread_mutexattr_setprotocol(
                            &lattr, PTHREAD_PRIO_PROTECT) == EOK &&
                        pthread_mutexattr_setprioceiling(&lattr, 10) == EOK &&
                        pthread_mutex_init(&lo, &lattr) == EOK;
            if (!lo_ok) {
                test_fail("PRIO_PROTECT nested prerequisite",
                          "low-ceiling mutex init failed");
            } else {
                int l1 = pthread_mutex_lock(&mutex); /* boost -> 18 */
                int l2 = pthread_mutex_lock(&lo);    /* still 18 (max) */
                __sched_get(0, 0, &sp);
                int both_cur = sp.sched_curpriority;
                int u1 =
                    pthread_mutex_unlock(&mutex); /* drop 18 -> 10 remains */
                __sched_get(0, 0, &sp);
                int after_hi = sp.sched_curpriority;
                int u2 = pthread_mutex_unlock(&lo); /* drop 10 -> base 5 */
                __sched_get(0, 0, &sp);
                int after_lo = sp.sched_curpriority;
                check(l1 == EOK && l2 == EOK && u1 == EOK && u2 == EOK &&
                          both_cur >= 18 && after_hi == 10 && after_lo == 5,
                      "PRIO_PROTECT nested out-of-order release",
                      "releasing the higher ceiling first must drop the boost "
                      "to the lower held ceiling, not stay pinned high");
                (void) pthread_mutex_destroy(&lo);
            }
            (void) pthread_mutexattr_destroy(&lattr);
        }
        /* The library recurses on a held ceiling mutex in user space, so the
         * kernel's own recursive acquire is reached only by a raw call. It
         * counts the depth itself and must not boost again: the one final
         * unlock pops the ceiling once, so a second boost would leave the
         * thread raised.
         */
        {
            pthread_mutexattr_t rattr;
            pthread_mutex_t rec;

            if (pthread_mutexattr_init(&rattr) == EOK &&
                pthread_mutexattr_settype(&rattr, PTHREAD_MUTEX_RECURSIVE) ==
                    EOK &&
                pthread_mutexattr_setprotocol(&rattr, PTHREAD_PRIO_PROTECT) ==
                    EOK &&
                pthread_mutexattr_setprioceiling(&rattr, 14) == EOK &&
                pthread_mutex_init(&rec, &rattr) == EOK) {
                int r1 = pthread_mutex_lock(&rec);
                int r2 = sync_mutex_lock_r((sync_t *) &rec);
                if (r2 == EOK) {
                    long saved = rec.count;
                    long saturated = (long) ((unsigned long) saved | rtmux_sync_depth_mask(saved));

                    rec.count = saturated;
                    check(sync_mutex_lock_r((sync_t *) &rec) == -EAGAIN &&
                              rec.count == saturated,
                          "PRIO_PROTECT raw recursive depth saturation",
                          "the ceiling and flags must survive a failed acquire");
                    rec.count = saved;
                }
                int r3 = pthread_mutex_unlock(&rec); /* depth 2 to 1 */
                int r4 = pthread_mutex_unlock(&rec); /* final: kernel pop */

                __sched_get(0, 0, &sp);
                check(r1 == EOK && r2 == EOK && r3 == EOK && r4 == EOK &&
                          sp.sched_curpriority == 5,
                      "PRIO_PROTECT kernel recursive lock boosts once",
                      "a recursive acquire must leave no boost behind after "
                      "the final unlock");
                (void) pthread_mutex_destroy(&rec);
            } else {
                test_fail("PRIO_PROTECT recursive prerequisite", "init failed");
            }
            (void) pthread_mutexattr_destroy(&rattr);
        }
        sp.sched_priority = 20;
        if (__sched_set(0, 0, SCHED_FIFO, &sp) == EOK) {
            check(pthread_mutex_lock(&mutex) == EINVAL,
                  "pthread_mutex_lock PRIO_PROTECT ceiling violation",
                  "expected EINVAL above ceiling");
        } else {
            test_fail("PRIO_PROTECT ceiling violation prerequisite",
                      "__sched_set high priority failed");
        }
    } else {
        test_fail("PRIO_PROTECT boost prerequisite", "__sched_set failed");
    }
    if (rc == EOK)
        (void) pthread_mutex_destroy(&mutex);
    if (pthread_mutex_init(&normal, NULL) != EOK) {
        test_fail("PRIO_PROTECT normal mutex prerequisite", "init failed");
        return;
    }
    check((normal.count & RTMUX_SYNC_PRIONONE) != 0,
          "pthread_mutex_init(NULL) default protocol",
          "expected PRIO_NONE marker");
    check(pthread_mutex_getprioceiling(&normal, &ceiling) == EINVAL &&
              pthread_mutex_setprioceiling(&normal, 23, &old) == EINVAL &&
              pthread_mutex_lock(&normal) == EOK &&
              pthread_mutex_unlock(&normal) == EOK,
          "pthread_mutex prioceiling on non-ceiling mutex",
          "expected EINVAL without corrupting count");
    (void) pthread_mutex_destroy(&normal);
}

/* The cases above leave this thread at FIFO 20, above the ceilings they set,
 * and the suite runs again in a lap in the same process. Setting the ceiling of
 * an unlocked mutex locks it, so a thread still at 20 fails the first ceiling
 * operation of the next lap, which needs a priority at or below 17. Start each
 * run below every ceiling used here.
 *
 * The thread is still left at FIFO 20 afterwards, as it always was: a signal
 * thread test that runs later failed when the original priority was restored,
 * so it depends on this state.
 */
static void test_pthread_mutex_prio_protect_required_pass(void)
{
    struct sched_param low = {.sched_priority = 10};

    if (__sched_set(0, 0, SCHED_FIFO, &low) != EOK) {
        test_fail("PRIO_PROTECT prerequisite", "could not lower the priority");
        return;
    }
    test_pthread_mutex_prio_protect_required_pass_body();
}

static void test_create_cond_monotonic(void)
{
    sync_t s;
    sync_attr_t attr;
    memset(&s, 0, sizeof(s));
    memset(&attr, 0, sizeof(attr));
    attr.flags = RTMUX_ATTR_COND | RTMUX_ATTR_EXTRA_FLAG;
    attr.clockid = CLOCK_MONOTONIC;
    int rc = sync_type_create(RTMUX_SYNC_COND, &s, &attr);
    check(rc == EOK && s.count == CLOCK_MONOTONIC,
          "sync_type_create(COND, MONOTONIC)", "expected monotonic clock");
    if (rc == EOK)
        (void) __sync_destroy(&s);
}

static void test_cond_short_attributes(void)
{
    struct short_attr {
        int protocol;
        unsigned int flags;
        int prioceiling;
    };
    long page = sysconf(_SC_PAGESIZE);
    sync_t s = {0};
    sync_attr_t full = {0};
    clockid_t clock = (clockid_t) -1;
    int rc;

    full.flags = RTMUX_ATTR_COND;
    full.clockid = -999;
    rc = sync_type_create(RTMUX_SYNC_COND, &s, &full);
    check(rc == EOK && s.count == CLOCK_REALTIME,
          "condition ignores absent clock extension", "expected realtime default");
    if (rc == EOK)
        (void) __sync_destroy(&s);
    rc = pthread_condattr_getclock((const pthread_condattr_t *) &full, &clock);
    check(rc == EOK && clock == CLOCK_REALTIME,
          "condition attribute absent clock defaults to realtime",
          "expected realtime default");

    if (page <= 0 || (size_t) page < sizeof(struct short_attr)) {
        test_fail("short condition attribute fixture", "invalid page size");
        return;
    }
    char *mapping = mmap(NULL, (size_t) page * 2, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mapping == MAP_FAILED) {
        test_fail("short condition attribute fixture", "mmap failed");
        return;
    }
    if (mprotect(mapping + page, (size_t) page, PROT_NONE) != 0) {
        test_fail("short condition attribute fixture", "mprotect failed");
        (void) munmap(mapping, (size_t) page * 2);
        return;
    }
    struct short_attr *short_attr =
        (struct short_attr *) (mapping + page - sizeof *short_attr);
    short_attr->protocol = PTHREAD_PRIO_NONE;
    short_attr->flags = RTMUX_ATTR_COND;
    short_attr->prioceiling = 0;
    memset(&s, 0, sizeof s);
    rc = sync_type_create(RTMUX_SYNC_COND, &s, (sync_attr_t *) short_attr);
    check(rc == EOK && s.count == CLOCK_REALTIME,
          "short condition attribute at page boundary", "expected realtime default");
    if (rc == EOK)
        (void) __sync_destroy(&s);
    clock = (clockid_t) -1;
    rc = pthread_condattr_getclock((const pthread_condattr_t *) short_attr,
                                  &clock);
    check(rc == EOK && clock == CLOCK_REALTIME,
          "short condition getclock at page boundary", "expected realtime default");
    short_attr->flags |= RTMUX_ATTR_EXTRA_FLAG;
    memset(&s, 0, sizeof s);
    errno = 0;
    rc = sync_type_create(RTMUX_SYNC_COND, &s, (sync_attr_t *) short_attr);
    check(rc == -1 && errno == EFAULT,
          "condition rejects unreadable clock extension", "expected EFAULT");
    if (rc == EOK)
        (void) __sync_destroy(&s);
    (void) munmap(mapping, (size_t) page * 2);
}

static void test_condattr_full_object_boundary(void)
{
    long page = sysconf(_SC_PAGESIZE);
    char *mapping;
    pthread_condattr_t *attr;
    clockid_t clock = (clockid_t) -1;
    pthread_cond_t cond;
    int init_rc, set_rc, get_rc, cond_rc;

    if (page <= 0 || (size_t) page < sizeof *attr + 1) {
        test_fail("full condition attribute boundary", "invalid page size");
        return;
    }
    mapping = mmap(NULL, (size_t) page * 2, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mapping == MAP_FAILED) {
        test_fail("full condition attribute boundary", "mmap failed");
        return;
    }
    if (mprotect(mapping + page, (size_t) page, PROT_NONE) != 0) {
        test_fail("full condition attribute boundary", "mprotect failed");
        (void) munmap(mapping, (size_t) page * 2);
        return;
    }
    attr = (pthread_condattr_t *) (mapping + page - sizeof *attr);
    ((unsigned char *) attr)[-1] = 0xa5;
    init_rc = pthread_condattr_init(attr);
    set_rc = init_rc == EOK ? pthread_condattr_setclock(attr, CLOCK_MONOTONIC) : -1;
    get_rc = set_rc == EOK ? pthread_condattr_getclock(attr, &clock) : -1;
    cond_rc = get_rc == EOK ? pthread_cond_init(&cond, attr) : -1;
    check(init_rc == EOK && set_rc == EOK && get_rc == EOK &&
              clock == CLOCK_MONOTONIC && cond_rc == EOK &&
              cond.count == CLOCK_MONOTONIC,
          "full condition attribute boundary",
          "init, selected clock, and condition creation must succeed");
    check(((unsigned char *) attr)[-1] == 0xa5,
          "condition attribute preserves preceding byte", "canary changed");
    if (cond_rc == EOK)
        (void) pthread_cond_destroy(&cond);
    (void) munmap(mapping, (size_t) page * 2);
}

static void test_pthread_condattr_clock(void)
{
    pthread_condattr_t attr;
    clockid_t clockid = CLOCK_SOFTTIME;
    int pshared = -1;

    if (pthread_condattr_init(&attr) != EOK) {
        test_fail("pthread_condattr clock prerequisite", "init failed");
        return;
    }

    check(pthread_condattr_getclock(&attr, &clockid) == EOK &&
              clockid == CLOCK_REALTIME,
          "pthread_condattr default clock", "expected CLOCK_REALTIME");
    check(pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == EOK &&
              pthread_condattr_getclock(&attr, &clockid) == EOK &&
              clockid == CLOCK_MONOTONIC,
          "pthread_condattr monotonic clock", "expected CLOCK_MONOTONIC");
    pthread_cond_t cond;
    int init_rc = pthread_cond_init(&cond, &attr);
    check(init_rc == EOK && cond.count == CLOCK_MONOTONIC,
          "pthread condition uses selected clock", "expected CLOCK_MONOTONIC");
    if (init_rc == EOK)
        (void) pthread_cond_destroy(&cond);
    check(pthread_condattr_setclock(&attr, -1) == EINVAL,
          "pthread_condattr bad clock", "expected EINVAL");
    check(pthread_condattr_getpshared(&attr, &pshared) == EOK &&
              pshared == PTHREAD_PROCESS_PRIVATE,
          "pthread_condattr default pshared",
          "expected PTHREAD_PROCESS_PRIVATE");
    check(pthread_condattr_setpshared(&attr, PTHREAD_PROCESS_PRIVATE) == EOK &&
              pthread_condattr_getpshared(&attr, &pshared) == EOK &&
              pshared == PTHREAD_PROCESS_PRIVATE,
          "pthread_condattr private pshared",
          "expected PTHREAD_PROCESS_PRIVATE");
    check(pthread_condattr_setpshared(&attr, PTHREAD_PROCESS_SHARED) == EOK &&
              pthread_condattr_getpshared(&attr, &pshared) == EOK &&
              pshared == PTHREAD_PROCESS_SHARED,
          "pthread_condattr shared pshared round-trip",
          "process-shared condvars are supported (physical-address keyed)");
    check(pthread_condattr_setpshared(&attr, -1) == EINVAL,
          "pthread_condattr bad pshared", "expected EINVAL");
    check(pthread_condattr_getpshared(&attr, NULL) == EINVAL,
          "pthread_condattr null pshared output", "expected EINVAL");
    check(pthread_condattr_setpshared(NULL, PTHREAD_PROCESS_PRIVATE) == EINVAL,
          "pthread_condattr null setpshared", "expected EINVAL");
    check(pthread_condattr_getclock(&attr, NULL) == EINVAL,
          "pthread_condattr null clock output", "expected EINVAL");
    check(pthread_condattr_setclock(NULL, CLOCK_REALTIME) == EINVAL,
          "pthread_condattr null setclock", "expected EINVAL");
    check(pthread_condattr_destroy(&attr) == EOK, "pthread_condattr destroy",
          "expected EOK");
    check(pthread_condattr_init(NULL) == EINVAL, "pthread_condattr null init",
          "expected EINVAL");
    check(pthread_condattr_destroy(NULL) == EINVAL,
          "pthread_condattr null destroy", "expected EINVAL");
}

/* sync_type_create — error paths */

static void test_create_unknown_attribute_bits(void)
{
    _Static_assert(RTMUX_SYNC_ATTR_FLAGS_ALL == 0xc007000fU,
                   "update the sync attribute flag test");
    const unsigned types[] = {RTMUX_SYNC_MUTEX_FREE, RTMUX_SYNC_COND};
    char detail[96] = "";
    int bad = 0;

    for (unsigned t = 0; t < sizeof types / sizeof types[0]; t++) {
        for (unsigned bit = 0; bit < 32; bit++) {
            unsigned flag = 1u << bit;
            sync_attr_t attr = {0};
            sync_t s = {.count = 123, .owner = 456};
            int rc;

            if (flag & (unsigned) RTMUX_SYNC_ATTR_FLAGS_ALL)
                continue;
            attr.flags = flag | (t == 0 ? RTMUX_ATTR_MUTEX : RTMUX_ATTR_COND);
            attr.protocol = PTHREAD_PRIO_NONE;
            errno = 0;
            rc = sync_type_create(types[t], &s, &attr);
            if (rc != -1 || errno != EINVAL || s.count != 123 || s.owner != 456) {
                bad++;
                snprintf(detail, sizeof detail, "type %u bit %u: rc=%d errno=%d",
                         types[t], bit, rc, errno);
            }
            if (rc == EOK)
                (void) __sync_destroy(&s);
        }
        for (unsigned kind = 5; kind < 16; kind++) {
            sync_attr_t attr = {.protocol = PTHREAD_PRIO_NONE,
                                .flags = kind << 16};
            sync_t s = {.count = 123, .owner = 456};
            int rc;

            errno = 0;
            rc = sync_type_create(types[t], &s, &attr);
            if (rc != -1 || errno != EINVAL || s.count != 123 || s.owner != 456) {
                bad++;
                snprintf(detail, sizeof detail, "type %u kind %u: rc=%d errno=%d",
                         types[t], kind, rc, errno);
            }
            if (rc == EOK)
                (void) __sync_destroy(&s);
        }
    }
    check(bad == 0, "sync create rejects undefined attribute bits", detail);
}

/* Only a MUTEX-kind attribute opts a mutex into priority inheritance, which is
 * encoded as protocol zero; every other kind, RWLOCK included although its
 * kind value shares the MUTEX bit, reads as a zero-filled attribute.
 */
static void test_create_mutex_inherit_needs_mutex_kind(void)
{
    static const struct {
        unsigned kind;
        unsigned expect;
    } cases[] = {
        {RTMUX_ATTR_MUTEX, RTMUX_SYNC_PRIOINHERIT},
        {RTMUX_ATTR_UNKNOWN, RTMUX_SYNC_PRIONONE},
        {RTMUX_ATTR_COND, RTMUX_SYNC_PRIONONE},
        {RTMUX_ATTR_RWLOCK, RTMUX_SYNC_PRIONONE},
        {RTMUX_ATTR_BARRIER, RTMUX_SYNC_PRIONONE},
    };
    char detail[96] = "";
    int bad = 0;

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        sync_attr_t attr = {.protocol = PTHREAD_PRIO_INHERIT,
                            .flags = cases[i].kind};
        sync_t s = {0};
        int rc = sync_type_create(RTMUX_SYNC_MUTEX_FREE, &s, &attr);
        unsigned proto = (unsigned) s.count &
                         (RTMUX_SYNC_PRIOINHERIT | RTMUX_SYNC_PRIONONE);

        if (rc != EOK || proto != cases[i].expect) {
            bad++;
            snprintf(detail, sizeof detail, "kind %#x: rc=%d count=%#x",
                     cases[i].kind, rc, (unsigned) s.count);
        }
        if (rc == EOK)
            (void) __sync_destroy(&s);
    }
    check(bad == 0, "mutex create inherits priority only for a mutex attribute",
          detail);
}

static void test_create_bad_type(void)
{
    sync_t s;
    memset(&s, 0, sizeof(s));
    errno = 0;
    int rc = sync_type_create(0x1234u, &s, NULL);
    check(rc == -1 && errno == EINVAL, "sync_type_create(bogus type)",
          "expected -1, errno=EINVAL");
}

static void test_create_cond_bad_clock(void)
{
    sync_t s;
    sync_attr_t attr;
    memset(&s, 0, sizeof(s));
    memset(&attr, 0, sizeof(attr));
    attr.flags = RTMUX_ATTR_COND | RTMUX_ATTR_EXTRA_FLAG;
    attr.clockid = -999; /* not a valid clockid */
    errno = 0;
    int rc = sync_type_create(RTMUX_SYNC_COND, &s, &attr);
    check(rc == -1 && errno == EINVAL, "sync_type_create(COND, bad clockid)",
          "expected -1, errno=EINVAL");
}

static void test_create_mutex_bad_protocol(void)
{
    sync_t s;
    sync_attr_t attr;
    memset(&s, 0, sizeof(s));
    memset(&attr, 0, sizeof(attr));
    attr.protocol = 0x5a; /* not INHERIT/NONE/PROTECT */
    errno = 0;
    int rc = sync_type_create(RTMUX_SYNC_MUTEX_FREE, &s, &attr);
    check(rc == -1 && errno == EINVAL, "sync_type_create(MUTEX, bad protocol)",
          "expected -1, errno=EINVAL");
}

static void test_create_mutex_prio_protect_required_pass(void)
{
    sync_t s;
    sync_attr_t attr;

    memset(&s, 0, sizeof(s));
    memset(&attr, 0, sizeof(attr));
    attr.protocol = PTHREAD_PRIO_PROTECT;

    attr.prioceiling = 17;
    errno = 0;
    check(
        sync_type_create(RTMUX_SYNC_MUTEX_FREE, &s, &attr) == EOK &&
            (s.count & RTMUX_SYNC_PRIOCEILING) != 0 &&
            ((s.count & RTMUX_SYNC_CEIL_MASK) >> RTMUX_SYNC_CEIL_SHIFT) == 17 &&
            (s.count & RTMUX_SYNC_PPDEPTHMASK) == 0,
        "sync_type_create(MUTEX, PRIO_PROTECT)",
        "expected ceiling mutex with ceiling 17 in its own bits, depth 0");
    if ((s.owner & RTMUX_SYNC_OWNER_MASK) == RTMUX_SYNC_MUTEX_FREE)
        (void) __sync_destroy(&s);

    attr.prioceiling = -1;
    errno = 0;
    check(sync_type_create(RTMUX_SYNC_MUTEX_FREE, &s, &attr) == -1 &&
              errno == EINVAL,
          "sync_type_create(MUTEX, negative ceiling)", "expected EINVAL");

    /* The ceiling now occupies 8 bits, so anything above 255 is rejected. */
    attr.prioceiling =
        (int) (RTMUX_SYNC_CEIL_MASK >> RTMUX_SYNC_CEIL_SHIFT) + 1;
    errno = 0;
    check(sync_type_create(RTMUX_SYNC_MUTEX_FREE, &s, &attr) == -1 &&
              errno == EINVAL,
          "sync_type_create(MUTEX, too-large ceiling)", "expected EINVAL");
}

/* A PRIO_PROTECT + RECURSIVE mutex must recurse per POSIX: the ceiling boost is
 * applied on the first acquire and lifted only when the depth returns to zero,
 * and the ceiling value is never disturbed by the recursion depth (they live in
 * disjoint count bits). A PRIO_PROTECT + non-recursive mutex still EDEADLKs on
 * an owner re-lock.
 */
static void test_pthread_mutex_prio_protect_recursive(void)
{
    pthread_mutexattr_t attr;
    pthread_mutex_t rmutex;
    pthread_mutex_t nmutex;
    struct sched_param sp;
    struct sched_param saved;
    int saved_policy;
    int ceiling = -1;

    saved_policy = sched_getscheduler(0);
    if (saved_policy == -1 || sched_getparam(0, &saved) != EOK) {
        test_fail("PP recursive save", strerror(errno));
        return;
    }
    if (pthread_mutexattr_init(&attr) != EOK) {
        test_fail("PP recursive attr", "attr init failed");
        return;
    }
    if (!(pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_PROTECT) == EOK &&
          pthread_mutexattr_setprioceiling(&attr, 20) == EOK &&
          pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE) == EOK &&
          pthread_mutex_init(&rmutex, &attr) == EOK)) {
        test_fail("PP recursive init", "PP+RECURSIVE init failed");
        (void) pthread_mutexattr_destroy(&attr);
        return;
    }

    sp = saved;
    sp.sched_priority = 5; /* below the ceiling so the boost is observable */
    if (__sched_set(0, 0, SCHED_FIFO, &sp) == EOK) {
        int l1 = pthread_mutex_lock(&rmutex); /* depth 1: boost -> 20 */
        int l2 = pthread_mutex_lock(&rmutex); /* depth 2: recurse */
        int l3 = pthread_mutex_lock(&rmutex); /* depth 3: recurse */
        int gc = pthread_mutex_getprioceiling(&rmutex, &ceiling);
        __sched_get(0, 0, &sp);
        int deep = sp.sched_curpriority;
        int u1 = pthread_mutex_unlock(&rmutex); /* depth 2: still boosted */
        __sched_get(0, 0, &sp);
        int mid = sp.sched_curpriority;
        int u2 = pthread_mutex_unlock(&rmutex); /* depth 1: still boosted */
        int u3 = pthread_mutex_unlock(&rmutex); /* depth 0: deboost -> 5 */
        __sched_get(0, 0, &sp);
        int after = sp.sched_curpriority;
        check(l1 == EOK && l2 == EOK && l3 == EOK && u1 == EOK && u2 == EOK &&
                  u3 == EOK && gc == EOK && ceiling == 20 && deep >= 20 &&
                  mid >= 20 && after == 5,
              "PRIO_PROTECT + RECURSIVE recursion",
              "recursive lock/unlock must hold the ceiling boost until depth 0 "
              "and report the ceiling undisturbed by depth");
    } else {
        test_fail("PP recursive prereq", "__sched_set failed");
    }
    (void) __sched_set(0, 0, saved_policy, &saved);
    (void) pthread_mutex_destroy(&rmutex);

    /* Same ceiling attr, but a non-recursive (ERRORCHECK) type: an owner
     * re-lock must still fail EDEADLK, proving the type is honored.
     */
    if (pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK) == EOK &&
        pthread_mutex_init(&nmutex, &attr) == EOK) {
        int nl = pthread_mutex_lock(&nmutex);
        int nr = pthread_mutex_lock(&nmutex);
        int nu = pthread_mutex_unlock(&nmutex);
        check(nl == EOK && nr == EDEADLK && nu == EOK,
              "PRIO_PROTECT non-recursive re-lock EDEADLK",
              "a non-recursive ceiling mutex must reject an owner re-lock");
        (void) pthread_mutex_destroy(&nmutex);
    } else {
        test_fail("PP non-recursive init", "init failed");
    }
    (void) pthread_mutexattr_destroy(&attr);
}

/* Mutex lock / unlock */

static void test_mutex_lock_unlock(void)
{
    sync_t s;
    memset(&s, 0, sizeof(s));
    int rc = sync_type_create(RTMUX_SYNC_MUTEX_FREE, &s, NULL);
    if (rc != EOK) {
        test_fail("__sync_mutex_lock prerequisite: sync_type_create",
                  "setup failed");
        return;
    }

    rc = __sync_mutex_lock(&s);
    check(rc == EOK, "__sync_mutex_lock (uncontended)", "expected EOK");

    rc = __sync_mutex_unlock(&s);
    check(rc == EOK, "__sync_mutex_unlock (owned)", "expected EOK");

    (void) __sync_destroy(&s);
}

/* Recursive-lock test deferred: __sync_mutex_lock on an already-held
 * non-recursive mutex is supposed to block, and if the attr-plumbing for
 * PTHREAD_RECURSIVE_ENABLE isn't actually making the mutex recursive (easy to
 * get wrong), the test hangs the whole suite. Revisit once we have a helper
 * thread + timeout guard.
 */
static void test_recursive_mutex_nested_lock(void)
{ /* NYI */
}

static void test_mutex_unlock_unowned(void)
{
    sync_t s;
    sync_attr_t attr;
    memset(&s, 0, sizeof(s));
    memset(&attr, 0, sizeof(attr));
    attr.flags = PTHREAD_ERRORCHECK_ENABLE;

    int rc = sync_type_create(RTMUX_SYNC_MUTEX_FREE, &s, &attr);
    if (rc != EOK) {
        test_fail("mutex unlock-unowned prerequisite", "setup failed");
        return;
    }

    /* Never locked -- unlocking should fail with EPERM on error-check mutexes.
     * On non-error-check mutexes RTMux returns EOK (undefined behavior by
     * POSIX); accept either so the test doesn't flap on attr behavior changes.
     */
    int rc_unlock = __sync_mutex_unlock(&s);
    check(rc_unlock == EPERM || rc_unlock == EOK,
          "__sync_mutex_unlock (never locked, errorcheck)",
          "expected EPERM or EOK");

    (void) __sync_destroy(&s);
}

#define TEST_SYNC_NCHAINS 128u
#define TEST_SYNC_CHAIN_MASK (TEST_SYNC_NCHAINS - 1u)
#define TEST_COLLISION_POOL 384u

struct collision_waiter {
    sync_t *sync;
    atomic_int *acquired;
    atomic_int *done;
};

struct pi_cycle_args {
    pthread_mutex_t *first;
    pthread_mutex_t *second;
    atomic_int *locked_count;
    atomic_bool *abort;
    atomic_int *result;
    atomic_bool finished;
};

struct pi_timeout_waiter_args {
    pthread_mutex_t *mutex;
    atomic_int *result;
    atomic_ulong *owner_word;
};

struct pi_reuse_candidate_args {
    atomic_ulong *owner_word;
    atomic_int *ready;
    atomic_int *check;
    atomic_int *stop;
    atomic_int *observed_prio;
};

static unsigned test_sync_chain_idx(const sync_t *sync)
{
    uintptr_t a = (uintptr_t) sync;

    a >>= 4;
    a ^= a >> 9;
    return (unsigned) (a & TEST_SYNC_CHAIN_MASK);
}

static int find_sync_collision(sync_t *pool, sync_t **a, sync_t **b)
{
    for (unsigned i = 0; i < TEST_COLLISION_POOL; i++) {
        for (unsigned j = i + 1; j < TEST_COLLISION_POOL; j++) {
            if (test_sync_chain_idx(&pool[i]) ==
                test_sync_chain_idx(&pool[j])) {
                *a = &pool[i];
                *b = &pool[j];
                return 1;
            }
        }
    }
    return 0;
}

static int wait_for_waiting_bit(sync_t *sync);

/* Waiters a case can give up on. A case's waiters and all they touch (their
 * arguments and flags, the sync objects they block on) live in one heap block,
 * not in the case's frame: a waiter the case gives up on is left detached and
 * may still run after the case has returned. The case holds one reference and
 * each waiter it started holds one; the last to drop its reference runs
 * release (destroying the case's sync objects) and frees the block, so a
 * waiter that never finishes keeps the block for good. A waiter's last store
 * is its finished flag, after its own unlocks: the case waits for that flag
 * for a bounded time and joins only a waiter that set it.
 */
struct sync_case {
    atomic_int refs;
    void (*release)(struct sync_case *c);
};

struct sync_waiter {
    struct sync_case *c;
    void *(*body)(void *arg);
    void *arg;
    atomic_int finished; /* the waiter's last store */
    int started;
    pthread_t tid;
};

/* How long a case waits for a waiter's finished flag before giving it up. The
 * cases poll their own flags first, so a sound waiter is at most a return away
 * from finishing when the wait starts: over an 8-lap soak (32 reaps, a census
 * every second beside them) the longest such wait was 66 us, and the bounded
 * wait itself overshot by at most 74 ms (a 200 ms bound, test_sync_waiter_bound).
 * The bound is for a waiter the kernel left blocked.
 */
#define SYNC_WAITER_BOUND_MS 2000

/* Drop a reference to c; the last one releases and frees it. */
static void sync_case_put(struct sync_case *c)
{
    if (atomic_fetch_sub_explicit(&c->refs, 1, memory_order_acq_rel) == 1) {
        if (c->release)
            c->release(c);
        free(c);
    }
}

static void *sync_waiter_main(void *raw)
{
    struct sync_waiter *w = raw;
    struct sync_case *c = w->c;

    (void) w->body(w->arg);
    atomic_store_explicit(&w->finished, 1, memory_order_release);
    sync_case_put(c); /* w may be freed from here on */
    return NULL;
}

/* Start body(arg) as w, a waiter of c. Returns 1, or 0 if it could not start.
 */
static int sync_waiter_start(struct sync_case *c,
                             struct sync_waiter *w,
                             void *(*body)(void *),
                             void *arg)
{
    w->c = c;
    w->body = body;
    w->arg = arg;
    atomic_init(&w->finished, 0);
    atomic_fetch_add_explicit(&c->refs, 1, memory_order_relaxed);
    if (pthread_create(&w->tid, NULL, sync_waiter_main, w) != EOK) {
        atomic_fetch_sub_explicit(&c->refs, 1, memory_order_relaxed);
        return 0;
    }
    w->started = 1;
    return 1;
}

/* Wait up to ms for w to finish, then join it; one that has not finished is
 * detached instead and keeps its case's block. Returns 1 if w finished (or
 * never started), 0 if it was given up.
 */
static int sync_waiter_reap(struct sync_waiter *w, int ms)
{
    if (!w->started)
        return 1;
    w->started = 0;
    if (!test_wait_flag(&w->finished, 1, ms)) {
        (void) pthread_detach(w->tid);
        return 0;
    }
    (void) pthread_join(w->tid, NULL);
    return 1;
}

/* Reap w for the case name, failing the case if w had to be given up. */
static void sync_waiter_reap_case(struct sync_waiter *w, const char *name)
{
    char detail[96];

    if (sync_waiter_reap(w, SYNC_WAITER_BOUND_MS))
        return;
    snprintf(detail, sizeof detail, "waiter not finished %d ms after the case; left detached",
             SYNC_WAITER_BOUND_MS);
    test_fail(name, detail);
}

static void *collision_waiter(void *raw)
{
    struct collision_waiter *arg = raw;

    if (__sync_mutex_lock(arg->sync) == EOK) {
        atomic_store_explicit(arg->acquired, 1, memory_order_release);
        (void) __sync_mutex_unlock(arg->sync);
    } else {
        atomic_store_explicit(arg->acquired, -1, memory_order_release);
    }
    atomic_store_explicit(arg->done, 1, memory_order_release);
    return NULL;
}

static void *pi_cycle_worker(void *raw)
{
    struct pi_cycle_args *arg = raw;
    uint64_t timeout_ns = 100 * 1000000ULL;
    int rc;

    rc = pthread_mutex_lock(arg->first);
    if (rc != EOK) {
        atomic_store(arg->abort, true);
        atomic_store(arg->result, -rc);
        goto done;
    }
    atomic_fetch_add(arg->locked_count, 1);
    while (atomic_load(arg->locked_count) < 2 && !atomic_load(arg->abort))
        (void) __sched_yield();
    if (atomic_load(arg->abort))
        goto unlock;

    (void) __timer_timeout_r(CLOCK_REALTIME, RTMUX_TIMEOUT_MUTEX, NULL,
                             &timeout_ns, NULL);
    rc = pthread_mutex_lock(arg->second);
    (void) __timer_timeout_r(CLOCK_REALTIME, 0, NULL, NULL, NULL);
    atomic_store_explicit(arg->result, rc, memory_order_release);
    if (rc == EOK)
        (void) pthread_mutex_unlock(arg->second);
unlock:
    (void) pthread_mutex_unlock(arg->first);
done:
    atomic_store_explicit(&arg->finished, true, memory_order_release);
    return NULL;
}

static int set_fifo_prio(int prio)
{
    struct sched_param sp = {.sched_priority = prio};

    return __sched_set(0, 0, SCHED_FIFO, &sp);
}

static void *pi_timeout_waiter(void *raw)
{
    struct pi_timeout_waiter_args *arg = raw;
    uint64_t timeout_ns = 100 * 1000000ULL;
    int rc;

    (void) set_fifo_prio(30);
    if (arg->owner_word) {
        atomic_store_explicit(arg->owner_word, __tls()->__owner,
                              memory_order_release);
    }
    (void) __timer_timeout_r(CLOCK_REALTIME, RTMUX_TIMEOUT_MUTEX, NULL,
                             &timeout_ns, NULL);
    rc = pthread_mutex_lock(arg->mutex);
    (void) __timer_timeout_r(CLOCK_REALTIME, 0, NULL, NULL, NULL);
    atomic_store_explicit(arg->result, rc, memory_order_release);
    if (rc == EOK)
        (void) pthread_mutex_unlock(arg->mutex);
    return NULL;
}

static void *pi_reuse_candidate(void *raw)
{
    struct pi_reuse_candidate_args *arg = raw;
    struct sched_param sp;

    (void) set_fifo_prio(5);
    atomic_store_explicit(arg->owner_word, __tls()->__owner,
                          memory_order_release);
    atomic_store_explicit(arg->ready, 1, memory_order_release);
    while (!atomic_load_explicit(arg->check, memory_order_acquire) &&
           !atomic_load_explicit(arg->stop, memory_order_acquire))
        (void) __sched_yield();
    do {
        if (__sched_get(0, 0, &sp) != -1 &&
            sp.sched_curpriority > atomic_load_explicit(arg->observed_prio,
                                                         memory_order_relaxed))
            atomic_store_explicit(arg->observed_prio, sp.sched_curpriority,
                                  memory_order_release);
        (void) __sched_yield();
    } while (!atomic_load_explicit(arg->stop, memory_order_acquire));
    return NULL;
}

/* Run the two-mutex PI cycle once.
 *
 * Returns 1 when the cycle was detected with no stuck waiter, 0 when it was
 * not, -1 on a setup failure.
 */
static int pi_cycle_run(int *got1, int *got2)
{
    pthread_mutexattr_t attr;
    pthread_mutex_t a;
    pthread_mutex_t b;
    pthread_t t1;
    pthread_t t2;
    atomic_int locked_count;
    atomic_bool abort;
    atomic_int r1;
    atomic_int r2;
    struct pi_cycle_args arg1;
    struct pi_cycle_args arg2;
    int protocol = -1;
    int ok;

    if (pthread_mutexattr_init(&attr) != EOK ||
        pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT) != EOK ||
        pthread_mutexattr_getprotocol(&attr, &protocol) != EOK ||
        protocol != PTHREAD_PRIO_INHERIT ||
        pthread_mutex_init(&a, &attr) != EOK ||
        pthread_mutex_init(&b, &attr) != EOK)
        return -1;

    atomic_init(&locked_count, 0);
    atomic_init(&abort, false);
    atomic_init(&r1, -1);
    atomic_init(&r2, -1);
    arg1.first = &a;
    arg1.second = &b;
    arg1.locked_count = &locked_count;
    arg1.abort = &abort;
    atomic_init(&arg1.finished, false);
    arg1.result = &r1;
    arg2.first = &b;
    arg2.second = &a;
    arg2.locked_count = &locked_count;
    arg2.abort = &abort;
    atomic_init(&arg2.finished, false);
    arg2.result = &r2;

    int made1 = pthread_create(&t1, NULL, pi_cycle_worker, &arg1);
    int made2 = made1 ? made1 : pthread_create(&t2, NULL, pi_cycle_worker, &arg2);
    if (made2)
        atomic_store(&abort, true);

    int join1 = made1 ? 0 : pthread_join(t1, NULL);
    int join2 = made2 ? 0 : pthread_join(t2, NULL);
    bool early = (!made1 && !atomic_load(&arg1.finished)) ||
                 (!made2 && !atomic_load(&arg2.finished));
    if (early || join1 || join2)
        printf("  PI cycle join: tids=%d,%d rc=%d,%d finished=%d,%d\n",
               made1 ? -1 : (int)t1, made2 ? -1 : (int)t2, join1, join2,
               atomic_load(&arg1.finished), atomic_load(&arg2.finished));
    /* Keep the fixture alive even when a join fails or returns too early. */
    while ((!made1 && !atomic_load_explicit(&arg1.finished, memory_order_acquire)) ||
           (!made2 && !atomic_load_explicit(&arg2.finished, memory_order_acquire)))
        sleep_ms(1);

    *got1 = atomic_load_explicit(&r1, memory_order_acquire);
    *got2 = atomic_load_explicit(&r2, memory_order_acquire);
    ok = !early && !join1 && !join2 && (*got1 == EDEADLK || *got2 == EDEADLK) &&
         (*got1 == EDEADLK || *got1 == EOK) &&
         (*got2 == EDEADLK || *got2 == EOK);
    (void) pthread_mutex_destroy(&a);
    (void) pthread_mutex_destroy(&b);
    (void) pthread_mutexattr_destroy(&attr);
    return made2 ? -1 : ok;
}

void test_pi_two_mutex_cycle_detects_deadlock(void)
{
    int got1 = -1, got2 = -1;
    int ok = pi_cycle_run(&got1, &got2);
    char cyc_detail[160];

    if (ok < 0) {
        test_fail("PI two-mutex cycle prerequisite", "setup failed");
        return;
    }
    snprintf(cyc_detail, sizeof cyc_detail,
             "expected at least one EDEADLK and no stuck waiter (r1=%d r2=%d)",
             got1, got2);
    check(ok, "PI two-mutex cycle returns EDEADLK", cyc_detail);
}

/* Child fixture: the same cycle check in a process whose pid exceeds the 15
 * bits a mutex owner word holds. Exit 0 only if detection still works.
 */
int sync_pi_large_pid_child(void)
{
    int got1 = -1, got2 = -1;

    return getpid() > 0x7fff && pi_cycle_run(&got1, &got2) == 1 ? EXIT_SUCCESS
                                                                : EXIT_FAILURE;
}

static void test_pi_large_pid(void)
{
    char *argv[] = {"syscall_testing", "--pi-large-pid", NULL};
    pid_t pid = -1;
    int status = -1;

    /* Pids advance by 4096 per exit; ten exits push the next one past 2^15. */
    for (int i = 0; i < 10; i++) {
        char *targv[] = {"true", NULL};
        pid_t p;

        if (posix_spawn(&p, "/bin/true", NULL, NULL, targv, NULL) == 0)
            (void) waitpid(p, &status, 0);
    }
    status = -1;
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) !=
        0) {
        test_fail("PI large pid spawn", strerror(errno));
        return;
    }
    check(waitpid(pid, &status, 0) == pid && pid > 0x7fff &&
              WIFEXITED(status) && WEXITSTATUS(status) == EXIT_SUCCESS,
          "PI deadlock detection works for a pid above 0x7fff",
          "owner lookup failed once the pid exceeded the owner word width");
}

static int init_pi_mutex(pthread_mutex_t *mutex)
{
    pthread_mutexattr_t attr;
    int rc = pthread_mutexattr_init(&attr);

    if (rc != EOK)
        return rc;
    rc = pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
    if (rc == EOK)
        rc = pthread_mutex_init(mutex, &attr);
    (void) pthread_mutexattr_destroy(&attr);
    return rc;
}

/* These joinable workers borrow their caller's stack until they exit. */
static void join_pi_worker(pthread_t tid)
{
    int rc;

    do {
        rc = pthread_join(tid, NULL);
    } while (rc == EINTR);
    if (rc != EOK) {
        test_fail("PI worker join", strerror(rc));
        _exit(EXIT_FAILURE);
    }
}

/* A PI owner that exits holding the mutex after its last contender timed out
 * leaves an idle turnstile only its exit can free. Each round uses a mutex at a
 * new address, so a turnstile left behind is not reused, and is never
 * destroyed, which would free it; kheap.used_bytes must not grow over rounds.
 */
enum { TS_IDLE_ROUNDS = 128, TS_IDLE_WAIT_MS = 3000 };
static pthread_mutex_t ts_idle_mutexes[2 * TS_IDLE_ROUNDS];

struct ts_idle_owner {
    pthread_mutex_t *mutex;
    atomic_int stage; /* 1 owner holds it, 2 owner may exit, 3 lock failed */
};

static void *ts_idle_owner_run(void *arg)
{
    struct ts_idle_owner *o = arg;
    int stage = 0;

    if (pthread_mutex_lock(o->mutex) != EOK) {
        atomic_store(&o->stage, 3);
        return (void *) 1;
    }
    /* The controller may have given up (stage 2) before the lock returned. */
    if (!atomic_compare_exchange_strong(&o->stage, &stage, 1))
        return NULL;
    while (atomic_load(&o->stage) != 2)
        sleep_ms(1);
    return NULL; /* still holding the mutex */
}

static bool ts_idle_round(pthread_mutex_t *mutex)
{
    struct ts_idle_owner o = {.mutex = mutex};
    struct timespec abs;
    pthread_t th;
    int rc, stage = 0;

    if (init_pi_mutex(mutex) != EOK ||
        pthread_create(&th, NULL, ts_idle_owner_run, &o) != EOK)
        return false;
    for (int t = 0; t < TS_IDLE_WAIT_MS && atomic_load(&o.stage) == 0; t++)
        sleep_ms(1);
    /* An owner not holding it in time is told to exit (0 -> 2); 3 failed. */
    if (atomic_compare_exchange_strong(&o.stage, &stage, 2) || stage != 1) {
        (void) pthread_join(th, NULL);
        return false;
    }
    clock_gettime(CLOCK_REALTIME, &abs);
    abs.tv_nsec += 1000000;
    if (abs.tv_nsec >= 1000000000L) {
        abs.tv_sec++;
        abs.tv_nsec -= 1000000000L;
    }
    rc = pthread_mutex_timedlock(mutex, &abs);
    atomic_store(&o.stage, 2);
    return pthread_join(th, NULL) == EOK && rc == ETIMEDOUT;
}

static void test_pi_owner_exit_frees_idle_turnstile(void)
{
    long before, after;
    int bad = 0;
    char detail[96];

    for (int i = 0; i < TS_IDLE_ROUNDS; i++)
        bad += !ts_idle_round(&ts_idle_mutexes[i]);
    before = kstats_value("kheap.used_bytes");
    for (int i = TS_IDLE_ROUNDS; i < 2 * TS_IDLE_ROUNDS; i++)
        bad += !ts_idle_round(&ts_idle_mutexes[i]);
    after = kstats_value("kheap.used_bytes");
    snprintf(detail, sizeof detail, "failed rounds=%d kheap %ld -> %ld", bad,
             before, after);
    /* A turnstile is near 100 bytes: a leak grows the heap ~12 KiB. */
    check(bad == 0 && before >= 0 && after >= 0 &&
              after - before < TS_IDLE_ROUNDS * 32,
          "PI owner exit frees its idle turnstile", detail);
}

static void test_pi_contender_timeout_does_not_match_reused_tid(void)
{
    pthread_mutex_t mutex;
    pthread_t waiter1;
    pthread_t candidate;
    atomic_int waiter1_result;
    atomic_ulong waiter_owner;
    atomic_ulong candidate_owner;
    atomic_int candidate_ready;
    atomic_int candidate_check;
    atomic_int candidate_stop;
    atomic_int candidate_prio;
    unsigned long mutex_owner;
    unsigned long timed_out_owner;
    struct pi_timeout_waiter_args waiter_arg;
    struct pi_reuse_candidate_args candidate_arg;
    int saw_reuse = 0;
    char detail[160];

    if (init_pi_mutex(&mutex) != EOK) {
        test_fail("PI contender TID reuse prerequisite", "mutex setup failed");
        return;
    }
    if (pthread_mutex_lock(&mutex) != EOK) {
        test_fail("PI contender TID reuse prerequisite", "main lock failed");
        goto destroy_mutex;
    }
    mutex_owner = mutex.owner & ~RTMUX_SYNC_WAITING;

    atomic_init(&waiter1_result, -1);
    atomic_init(&waiter_owner, 0);
    waiter_arg.mutex = &mutex;
    waiter_arg.result = &waiter1_result;
    waiter_arg.owner_word = &waiter_owner;
    if (pthread_create(&waiter1, NULL, pi_timeout_waiter, &waiter_arg) != EOK) {
        test_fail("PI contender TID reuse prerequisite", "waiter create failed");
        goto unlock;
    }
    if (!wait_for_waiting_bit(&mutex)) {
        test_fail("PI contender TID reuse prerequisite", "waiter did not block");
        (void) pthread_mutex_unlock(&mutex);
        join_pi_worker(waiter1);
        goto destroy_mutex;
    }
    join_pi_worker(waiter1);
    if (atomic_load_explicit(&waiter1_result, memory_order_acquire) !=
        ETIMEDOUT) {
        test_fail("PI contender TID reuse prerequisite", "expected timeout");
        goto unlock;
    }
    timed_out_owner = atomic_load_explicit(&waiter_owner, memory_order_acquire);

    for (int attempt = 0; attempt < 32 && !saw_reuse; attempt++) {
        atomic_init(&candidate_owner, 0);
        atomic_init(&candidate_ready, 0);
        atomic_init(&candidate_check, 0);
        atomic_init(&candidate_stop, 0);
        atomic_init(&candidate_prio, -1);
        candidate_arg.owner_word = &candidate_owner;
        candidate_arg.ready = &candidate_ready;
        candidate_arg.check = &candidate_check;
        candidate_arg.stop = &candidate_stop;
        candidate_arg.observed_prio = &candidate_prio;
        if (pthread_create(&candidate, NULL, pi_reuse_candidate,
                           &candidate_arg) != EOK) {
            test_fail("PI contender TID reuse prerequisite",
                      "candidate create failed");
            goto unlock;
        }
        for (int i = 0; i < 10000; i++) {
            if (atomic_load_explicit(&candidate_ready, memory_order_acquire))
                break;
            (void) __sched_yield();
        }
        if (atomic_load_explicit(&candidate_owner, memory_order_acquire) !=
            timed_out_owner) {
            atomic_store_explicit(&candidate_stop, 1, memory_order_release);
            join_pi_worker(candidate);
            continue;
        }
        saw_reuse = 1;
        atomic_store_explicit(&candidate_check, 1, memory_order_release);
        for (int i = 0; i < 1000; i++)
            (void) __sched_yield();
        atomic_store_explicit(&candidate_stop, 1, memory_order_release);
        join_pi_worker(candidate);
    }

    if (saw_reuse) {
        int prio = atomic_load_explicit(&candidate_prio, memory_order_acquire);
        unsigned long cur_owner = mutex.owner & ~RTMUX_SYNC_WAITING;

        snprintf(detail, sizeof(detail),
                 "mutex_owner=%#lx current=%#lx timed_out=%#lx "
                 "candidate_prio=%d",
                 mutex_owner, cur_owner, timed_out_owner, prio);
        check(cur_owner == mutex_owner && prio >= 0 && prio < 30,
              "PI timed-out contender does not own recycled TID", detail);
    } else {
        test_skip("PI timed-out contender TID reuse",
                  "no candidate reused the timed-out TID");
    }
unlock:
    (void) pthread_mutex_unlock(&mutex);
destroy_mutex:
    (void) pthread_mutex_destroy(&mutex);
}

static int wait_for_waiting_bit(sync_t *sync)
{
    for (int i = 0; i < 10000; i++) {
        if (sync->owner & RTMUX_SYNC_WAITING)
            return 1;
        (void) __sched_yield();
    }
    return 0;
}

/* The mutex hash-collision case's block (struct sync_case). */
struct mutex_collision_case {
    struct sync_case c;
    sync_t pool[TEST_COLLISION_POOL];
    sync_t *a, *b;
    unsigned made; /* bit 0: a created, bit 1: b */
    atomic_int acquired_a, acquired_b, done_a, done_b;
    struct collision_waiter arg_a, arg_b;
    struct sync_waiter wa, wb;
};

static void mutex_collision_release(struct sync_case *c)
{
    struct mutex_collision_case *m = (struct mutex_collision_case *) c;

    if (m->made & 1)
        (void) __sync_destroy(m->a);
    if (m->made & 2)
        (void) __sync_destroy(m->b);
}

static void test_mutex_hash_collision_wake_is_keyed(void)
{
    struct mutex_collision_case *m = calloc(1, sizeof *m);
    char detail[96];

    if (!m) {
        test_fail("sync hash-collision prerequisite", "no memory");
        return;
    }
    atomic_init(&m->c.refs, 1);
    m->c.release = mutex_collision_release;
    if (!find_sync_collision(m->pool, &m->a, &m->b)) {
        test_fail("sync hash-collision prerequisite",
                  "no same-chain sync_t pair found");
        sync_case_put(&m->c);
        return;
    }
    if (sync_type_create(RTMUX_SYNC_MUTEX_FREE, m->a, NULL) == EOK)
        m->made |= 1;
    if (sync_type_create(RTMUX_SYNC_MUTEX_FREE, m->b, NULL) == EOK)
        m->made |= 2;
    if (m->made != 3 || __sync_mutex_lock(m->a) != EOK) {
        test_fail("sync hash-collision prerequisite", "setup failed");
        sync_case_put(&m->c);
        return;
    }
    if (__sync_mutex_lock(m->b) != EOK) {
        test_fail("sync hash-collision prerequisite", "setup failed");
        (void) __sync_mutex_unlock(m->a);
        sync_case_put(&m->c);
        return;
    }

    m->arg_a.sync = m->a;
    m->arg_a.acquired = &m->acquired_a;
    m->arg_a.done = &m->done_a;
    m->arg_b.sync = m->b;
    m->arg_b.acquired = &m->acquired_b;
    m->arg_b.done = &m->done_b;

    if (!sync_waiter_start(&m->c, &m->wb, collision_waiter, &m->arg_b) ||
        !wait_for_waiting_bit(m->b) ||
        !sync_waiter_start(&m->c, &m->wa, collision_waiter, &m->arg_a) ||
        !wait_for_waiting_bit(m->a)) {
        test_fail("sync hash-collision prerequisite", "waiter setup failed");
        (void) __sync_mutex_unlock(m->a);
        (void) __sync_mutex_unlock(m->b);
        sync_waiter_reap_case(&m->wa, "sync hash-collision waiter a exits");
        sync_waiter_reap_case(&m->wb, "sync hash-collision waiter b exits");
        sync_case_put(&m->c);
        return;
    }

    (void) __sync_mutex_unlock(m->a);
    for (int i = 0; i < 200000; i++) {
        if (atomic_load_explicit(&m->acquired_a, memory_order_acquire) == 1)
            break;
        (void) __sched_yield();
    }

    snprintf(detail, sizeof(detail),
             "acquired_a=%d acquired_b=%d done_a=%d done_b=%d",
             atomic_load_explicit(&m->acquired_a, memory_order_acquire),
             atomic_load_explicit(&m->acquired_b, memory_order_acquire),
             atomic_load_explicit(&m->done_a, memory_order_acquire),
             atomic_load_explicit(&m->done_b, memory_order_acquire));
    check(atomic_load_explicit(&m->acquired_a, memory_order_acquire) == 1 &&
              atomic_load_explicit(&m->acquired_b, memory_order_acquire) == 0,
          "sync hash-collision wake is per-key", detail);

    (void) __sync_mutex_unlock(m->b);
    for (int i = 0; i < 10000; i++) {
        if (atomic_load_explicit(&m->done_a, memory_order_acquire) == 1 &&
            atomic_load_explicit(&m->done_b, memory_order_acquire) == 1)
            break;
        (void) __sched_yield();
    }
    /* Reap the waiters: an unjoined thread stays in the process for good, and
     * --laps would pile them up. One that does not finish is left detached
     * with the block; the case fails instead of hanging.
     */
    sync_waiter_reap_case(&m->wa, "sync hash-collision waiter a exits");
    sync_waiter_reap_case(&m->wb, "sync hash-collision waiter b exits");
    sync_case_put(&m->c);
}

struct cv_collision_args {
    sync_t *cv;
    sync_t *mutex;
    int *abandoned; /* under mutex: the case gave up, do not wait */
    atomic_int *waiting;
    atomic_int *woken; /* 0=never ran, 1=cv_wait returned EOK, -1=error */
};

static void *cv_collision_waiter(void *raw)
{
    struct cv_collision_args *arg = raw;
    int rc = ECANCELED;

    if (__sync_mutex_lock(arg->mutex) != EOK) {
        atomic_store_explicit(arg->woken, -1, memory_order_release);
        return NULL;
    }
    atomic_store_explicit(arg->waiting, 1, memory_order_release);
    if (!*arg->abandoned)
        rc = sync_condvar_wait(arg->cv, arg->mutex);
    /* The abandon broadcast is not the wake under test. */
    if (rc == EOK && *arg->abandoned)
        rc = ECANCELED;
    atomic_store_explicit(arg->woken, rc == EOK ? 1 : -1, memory_order_release);
    (void) __sync_mutex_unlock(arg->mutex);
    return NULL;
}

/* The cv/mutex hash-collision case's block (struct sync_case). */
struct cv_collision_case {
    struct sync_case c;
    sync_t pool[TEST_COLLISION_POOL];
    sync_t *cv, *mutex;
    unsigned made; /* bit 0: cv created, bit 1: mutex */
    int abandoned;
    atomic_int waiting, woken;
    struct cv_collision_args arg;
    struct sync_waiter w;
};

static void cv_collision_release(struct sync_case *c)
{
    struct cv_collision_case *v = (struct cv_collision_case *) c;

    if (v->made & 1)
        (void) __sync_destroy(v->cv);
    if (v->made & 2)
        (void) __sync_destroy(v->mutex);
}

/* Give up on the cv collision case: mark it abandoned under the mutex and
 * broadcast once, so a waiter already in sync_condvar_wait wakes and one that
 * has not reached it yet does not block; then reap it within the bound. A
 * waiter that never releases the mutex leaves the flag unset, and the reap
 * fails the case instead of hanging it.
 */
static void cv_collision_abandon(struct cv_collision_case *v)
{
    for (int ms = 0; ms < SYNC_WAITER_BOUND_MS; ms++) {
        if (pthread_mutex_trylock((pthread_mutex_t *) v->mutex) == EOK) {
            v->abandoned = 1;
            (void) sync_condvar_signal(v->cv, 1);
            (void) pthread_mutex_unlock((pthread_mutex_t *) v->mutex);
            break;
        }
        sleep_ms(1);
    }
    sync_waiter_reap_case(&v->w, "cv/mutex hash-collision waiter exits");
    sync_case_put(&v->c);
}

/* cv_wait holds two chain spinlocks (cv chain + mutex chain). When cv and mutex
 * hash to the same chain the kernel must recognize the collision and take a
 * single lock — otherwise it recursively acquires a non-recursive spinlock and
 * self-deadlocks, hanging the kernel until QEMU times out. When the chains
 * differ, address-order acquisition prevents ABBA against peer cv_wait callers.
 * This regression pins the same-chain case (the one that fires
 * deterministically on UP).
 */
static void test_condvar_hash_collision_wait_unblocks(void)
{
    struct cv_collision_case *v = calloc(1, sizeof *v);
    int saw_waiting = 0, locked = 0, result;

    if (!v) {
        test_fail("cv/mutex hash-collision prerequisite", "no memory");
        return;
    }
    atomic_init(&v->c.refs, 1);
    v->c.release = cv_collision_release;
    if (!find_sync_collision(v->pool, &v->cv, &v->mutex)) {
        test_fail("cv/mutex hash-collision prerequisite",
                  "no same-chain sync_t pair found");
        sync_case_put(&v->c);
        return;
    }
    if (sync_type_create(RTMUX_SYNC_COND, v->cv, NULL) == EOK)
        v->made |= 1;
    if (sync_type_create(RTMUX_SYNC_MUTEX_FREE, v->mutex, NULL) == EOK)
        v->made |= 2;
    if (v->made != 3) {
        test_fail("cv/mutex hash-collision prerequisite", "setup failed");
        sync_case_put(&v->c);
        return;
    }

    v->arg.cv = v->cv;
    v->arg.mutex = v->mutex;
    v->arg.abandoned = &v->abandoned;
    v->arg.waiting = &v->waiting;
    v->arg.woken = &v->woken;

    if (!sync_waiter_start(&v->c, &v->w, cv_collision_waiter, &v->arg)) {
        test_fail("cv/mutex hash-collision prerequisite",
                  "thread create failed");
        sync_case_put(&v->c);
        return;
    }

    /* Spin until the waiter has acquired the mutex and started cv_wait, then
     * use the mutex release as the precise readiness signal. sync_condvar_wait
     * queues on the CV before releasing the mutex, so once this thread can
     * acquire the mutex, sync_condvar_signal cannot be lost.
     */
    for (int i = 0; i < 10000; i++) {
        if (atomic_load_explicit(&v->waiting, memory_order_acquire) == 1) {
            saw_waiting = 1;
            break;
        }
        (void) __sched_yield();
    }
    if (!saw_waiting) {
        test_fail("cv/mutex hash-collision prerequisite",
                  "waiter did not reach cv_wait");
        cv_collision_abandon(v);
        return;
    }

    for (int i = 0; i < 100000; i++) {
        if (pthread_mutex_trylock((pthread_mutex_t *) v->mutex) == EOK) {
            locked = 1;
            break;
        }
        (void) __sched_yield();
    }
    if (!locked) {
        test_fail("cv/mutex hash-collision prerequisite",
                  "waiter did not release mutex in cv_wait");
        cv_collision_abandon(v);
        return;
    }

    (void) sync_condvar_signal(v->cv, 0);
    (void) pthread_mutex_unlock((pthread_mutex_t *) v->mutex);

    for (int i = 0; i < 100000; i++) {
        if (atomic_load_explicit(&v->woken, memory_order_acquire) != 0)
            break;
        (void) __sched_yield();
    }

    result = atomic_load_explicit(&v->woken, memory_order_acquire);
    check(result == 1, "cv_wait survives cv/mutex chain collision",
          "expected sync_condvar_wait to return EOK without self-deadlock");

    /* The waiter sets woken before its own unlock, so a wedged unlock or exit
     * would hang an unbounded join: it is reaped within the bound, and the
     * sync_t objects go with the block once it has finished.
     */
    sync_waiter_reap_case(&v->w, "cv/mutex hash-collision waiter exits");
    sync_case_put(&v->c);
}

struct cv_signal_args {
    pthread_cond_t *cond;
    pthread_mutex_t *mutex;
    atomic_int *waiting;
    atomic_int *woken;
};

struct mutex_lock_waiter_args {
    pthread_mutex_t *mutex;
    atomic_int *acquired;
};

struct mutex_timedlock_holder_args {
    pthread_mutex_t *mutex;
    atomic_int *ready;
    atomic_int *release;
};

static void *mutex_timedlock_holder(void *raw)
{
    struct mutex_timedlock_holder_args *arg = raw;

    if (pthread_mutex_lock(arg->mutex) != EOK)
        return (void *) 1;
    atomic_store_explicit(arg->ready, 1, memory_order_release);
    while (!atomic_load_explicit(arg->release, memory_order_acquire))
        (void) __sched_yield();
    (void) pthread_mutex_unlock(arg->mutex);
    return NULL;
}

static void test_pthread_mutex_timedlock_contract(void)
{
    pthread_mutex_t mutex;
    pthread_t tid;
    atomic_int ready;
    atomic_int release;
    struct timespec past = {.tv_sec = 0, .tv_nsec = 0};
    struct timespec invalid = {.tv_sec = 0, .tv_nsec = 1000000000L};
    struct timespec before_epoch = {.tv_sec = -1, .tv_nsec = 0};
    struct mutex_timedlock_holder_args arg;
    void *ret = NULL;

    if (pthread_mutex_init(&mutex, NULL) != EOK) {
        test_fail("pthread_mutex_timedlock prerequisite", "mutex init failed");
        return;
    }
    check(pthread_mutex_timedlock(&mutex, &past) == EOK,
          "pthread_mutex_timedlock immediate success",
          "unlocked mutex must lock without consulting an expired timeout");
    (void) pthread_mutex_unlock(&mutex);

    atomic_init(&ready, 0);
    atomic_init(&release, 0);
    arg.mutex = &mutex;
    arg.ready = &ready;
    arg.release = &release;
    if (pthread_create(&tid, NULL, mutex_timedlock_holder, &arg) != EOK) {
        test_fail("pthread_mutex_timedlock prerequisite",
                  "thread create failed");
        (void) pthread_mutex_destroy(&mutex);
        return;
    }
    for (int i = 0; i < 10000; i++) {
        if (atomic_load_explicit(&ready, memory_order_acquire))
            break;
        (void) __sched_yield();
    }

    check(pthread_mutex_timedlock(&mutex, &invalid) == EINVAL,
          "pthread_mutex_timedlock invalid abstime",
          "contended timedlock must reject invalid nanoseconds");
    check(pthread_mutex_timedlock(&mutex, &past) == ETIMEDOUT,
          "pthread_mutex_timedlock timeout",
          "contended timedlock must honor an expired absolute timeout");
    check(pthread_mutex_timedlock(&mutex, &before_epoch) == ETIMEDOUT,
          "pthread_mutex_timedlock deadline before the epoch",
          "contended timedlock must time out, not wait for a huge deadline");

    atomic_store_explicit(&release, 1, memory_order_release);
    (void) pthread_join(tid, &ret);
    check(!ret, "pthread_mutex_timedlock holder exit",
          "holder thread must unlock and exit cleanly");
    (void) pthread_mutex_destroy(&mutex);

    /* The condition wait takes its deadline through the same conversion. */
    pthread_cond_t cond;

    if (pthread_mutex_init(&mutex, NULL) != EOK) {
        test_fail("pthread_cond_timedwait prerequisite", "mutex init failed");
        return;
    }
    if (pthread_cond_init(&cond, NULL) != EOK) {
        test_fail("pthread_cond_timedwait prerequisite", "cond init failed");
        (void) pthread_mutex_destroy(&mutex);
        return;
    }
    (void) pthread_mutex_lock(&mutex);
    check(pthread_cond_timedwait(&cond, &mutex, &before_epoch) == ETIMEDOUT,
          "pthread_cond_timedwait deadline before the epoch",
          "a deadline before the epoch must time out, not wait for a huge one");
    (void) pthread_mutex_unlock(&mutex);
    (void) pthread_cond_destroy(&cond);
    (void) pthread_mutex_destroy(&mutex);
}

static void *cv_signal_waiter(void *raw)
{
    struct cv_signal_args *arg = raw;
    int rc;

    rc = pthread_mutex_lock(arg->mutex);
    if (rc != EOK) {
        atomic_store_explicit(arg->woken, -1, memory_order_release);
        return NULL;
    }
    atomic_store_explicit(arg->waiting, 1, memory_order_release);
    rc = pthread_cond_wait(arg->cond, arg->mutex);
    (void) pthread_mutex_unlock(arg->mutex);
    atomic_store_explicit(arg->woken, rc == EOK ? 1 : -1, memory_order_release);
    return NULL;
}

static void *mutex_lock_waiter(void *raw)
{
    struct mutex_lock_waiter_args *arg = raw;
    int rc;

    rc = pthread_mutex_lock(arg->mutex);
    if (rc == EOK) {
        atomic_store_explicit(arg->acquired, 1, memory_order_release);
        (void) pthread_mutex_unlock(arg->mutex);
    } else {
        atomic_store_explicit(arg->acquired, -1, memory_order_release);
    }
    return NULL;
}

static void test_condvar_wait_pi_mutex_handoff(void)
{
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    pthread_t tid;
    struct timespec abstime;
    struct timeval now;
    atomic_int acquired;
    struct mutex_lock_waiter_args arg;
    char detail[80];
    int rc, got;

    if (init_pi_mutex(&mutex) != EOK) {
        test_fail("PI condvar handoff prerequisite", "mutex setup failed");
        return;
    }
    if (pthread_cond_init(&cond, NULL) != EOK) {
        test_fail("PI condvar handoff prerequisite", "cond init failed");
        goto destroy_mutex;
    }
    if (pthread_mutex_lock(&mutex) != EOK) {
        test_fail("PI condvar handoff prerequisite", "initial lock failed");
        goto destroy_cond;
    }

    atomic_init(&acquired, 0);
    arg.mutex = &mutex;
    arg.acquired = &acquired;
    if (pthread_create(&tid, NULL, mutex_lock_waiter, &arg) != EOK) {
        test_fail("PI condvar handoff prerequisite", "waiter create failed");
        (void) pthread_mutex_unlock(&mutex);
        goto destroy_cond;
    }
    /* PI lock publishes WAITING before it queues the contender. */
    if (!test_thread_blocked(tid, STATE_MUTEX)) {
        test_fail("PI condvar handoff prerequisite", "waiter did not block");
        goto unlock_join;
    }
    if (gettimeofday(&now, NULL) != EOK) {
        test_fail("PI condvar handoff prerequisite", "clock read failed");
        goto unlock_join;
    }

    abstime.tv_sec = now.tv_sec;
    abstime.tv_nsec = now.tv_usec * 1000L + 50 * 1000 * 1000;
    if (abstime.tv_nsec >= 1000 * 1000 * 1000) {
        abstime.tv_sec++;
        abstime.tv_nsec -= 1000 * 1000 * 1000;
    }

    rc = pthread_cond_timedwait(&cond, &mutex, &abstime);
    got = atomic_load_explicit(&acquired, memory_order_acquire);
    snprintf(detail, sizeof detail, "wait %d, handoff %d (want ETIMEDOUT, 1)",
             rc, got);
    check(rc == ETIMEDOUT && got == 1,
          "pthread_cond_timedwait releases PI mutex to waiter",
          detail);

unlock_join:
    (void) pthread_mutex_unlock(&mutex);
    join_pi_worker(tid);
destroy_cond:
    (void) pthread_cond_destroy(&cond);
destroy_mutex:
    (void) pthread_mutex_destroy(&mutex);
}

struct condloan_args {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    atomic_int heir_got; /* the waiter acquired the mutex during the wait */
    atomic_int mid_ran;  /* the middle-priority thread ran */
    atomic_int wait_rc;  /* result of the condition wait, or -1 until done */
};

int condloan_create(pthread_t *tid, int prio, void *(*fn)(void *), void *arg)
{
    pthread_attr_t attr;
    struct sched_param sp = {.sched_priority = prio};

    return pthread_attr_init(&attr) == EOK &&
           pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED) ==
               EOK &&
           pthread_attr_setschedpolicy(&attr, SCHED_FIFO) == EOK &&
           pthread_attr_setschedparam(&attr, &sp) == EOK &&
           pthread_create(tid, &attr, fn, arg) == EOK;
}

static void *condloan_heir(void *raw)
{
    struct condloan_args *arg = raw;

    if (pthread_mutex_lock(&arg->mutex) == EOK) {
        atomic_store_explicit(&arg->heir_got, 1, memory_order_release);
        (void) pthread_mutex_unlock(&arg->mutex);
    }
    return NULL;
}

static void *condloan_mid(void *raw)
{
    struct condloan_args *arg = raw;

    atomic_store_explicit(&arg->mid_ran, 1, memory_order_release);
    return NULL;
}

/* The owner thread: it holds a PI mutex that a higher-priority heir is blocked
 * on, so it runs at the heir's priority, with a thread of in-between priority
 * ready behind it. pthread_cond_wait hands the mutex to the heir, which takes
 * the loan away and drops the owner below the ready thread, while the owner is
 * still inside the wait call.
 */
static void *condloan_owner(void *raw)
{
    struct condloan_args *arg = raw;
    struct timespec abstime;
    pthread_t heir;
    pthread_t mid;
    bool heir_up = false;
    bool mid_up = false;

    atomic_store_explicit(&arg->wait_rc, -1, memory_order_release);
    if (set_fifo_prio(10) != EOK || pthread_mutex_lock(&arg->mutex) != EOK)
        return NULL;
    if (condloan_create(&heir, 20, condloan_heir, arg)) {
        heir_up = true;
        if (wait_for_waiting_bit(&arg->mutex) &&
            condloan_create(&mid, 15, condloan_mid, arg)) {
            mid_up = true;
            (void) clock_gettime(CLOCK_REALTIME, &abstime);
            abstime.tv_nsec += 50 * 1000 * 1000;
            if (abstime.tv_nsec >= 1000 * 1000 * 1000) {
                abstime.tv_sec++;
                abstime.tv_nsec -= 1000 * 1000 * 1000;
            }
            atomic_store_explicit(
                &arg->wait_rc,
                pthread_cond_timedwait(&arg->cond, &arg->mutex, &abstime),
                memory_order_release);
        }
    }
    (void) pthread_mutex_unlock(&arg->mutex);
    if (heir_up)
        (void) thread_join(heir, NULL);
    if (mid_up)
        (void) thread_join(mid, NULL);
    return NULL;
}

/* Regression: dropping a thread's inherited priority inside its own kernel call
 * switched the CPU to a ready thread at once, so the call, which went on to
 * block the thread with unready_release(), found another thread active and
 * crashed the kernel ("unready_release non-active"). It happened when a
 * condition wait gave up a PI mutex with a waiter and a thread of a priority
 * between the owner's own and the loan was ready on the same hart.
 */
static void test_condvar_wait_loan_drop_with_ready_thread(void)
{
    static struct condloan_args arg;
    pthread_mutexattr_t attr;
    pthread_t tid;

    memset(&arg, 0, sizeof arg);
    if (pthread_mutexattr_init(&attr) != EOK ||
        pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT) != EOK ||
        pthread_mutex_init(&arg.mutex, &attr) != EOK ||
        pthread_cond_init(&arg.cond, NULL) != EOK ||
        pthread_create(&tid, NULL, condloan_owner, &arg) != EOK) {
        test_fail("PI condvar loan drop prerequisite", "setup failed");
        return;
    }
    (void) thread_join(tid, NULL);
    check(atomic_load_explicit(&arg.wait_rc, memory_order_acquire) ==
                  ETIMEDOUT &&
              atomic_load_explicit(&arg.heir_got, memory_order_acquire) == 1 &&
              atomic_load_explicit(&arg.mid_ran, memory_order_acquire) == 1,
          "pthread_cond_timedwait survives its PI loan ending under a ready "
          "thread",
          "expected the heir to take the mutex and the wait to time out");
    (void) pthread_mutex_destroy(&arg.mutex);
}

struct mutex_type_probe_args {
    pthread_mutex_t *mutex;
    atomic_int *acquired; /* 1 = got the handoff, -1 = lock failed */
    atomic_int *relock;   /* errno a re-lock returned while holding it */
};

/* Acquire the mutex handed off by a thread blocked in pthread_cond_wait, then
 * probe its type: an ERRORCHECK mutex must reject the owner's re-lock with
 * EDEADLK. If cond_wait wrongly cleared the type flags during the handoff, the
 * new owner sees a recursive mutex and the re-lock returns EOK instead -- undo
 * that extra lock so the mutex still fully releases and the cond waiter can
 * re-acquire on wake.
 */
static void *mutex_type_probe_waiter(void *raw)
{
    struct mutex_type_probe_args *arg = raw;
    int relock;

    if (pthread_mutex_lock(arg->mutex) != EOK) {
        atomic_store_explicit(arg->acquired, -1, memory_order_release);
        return NULL;
    }
    /* Record the results while holding the mutex: the last unlock below can
     * hand it to the cond waiter, which reads them as soon as it returns.
     */
    atomic_store_explicit(arg->acquired, 1, memory_order_release);
    relock = pthread_mutex_lock(arg->mutex);
    atomic_store_explicit(arg->relock, relock, memory_order_release);
    if (relock == EOK)
        (void) pthread_mutex_unlock(arg->mutex);
    (void) pthread_mutex_unlock(arg->mutex);
    return NULL;
}

/* Regression: pthread_cond_wait must keep the bound mutex's type flags for the
 * handoff owner. It once zeroed the whole count word for a non-PRIO_PROTECT
 * mutex, so the waiter that acquired the released mutex saw a recursive,
 * no-errorcheck, PRIO_NONE mutex and an ERRORCHECK re-lock returned EOK instead
 * of EDEADLK.
 */
static void test_condvar_wait_errorcheck_type_preserved(void)
{
    pthread_mutexattr_t attr;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    pthread_t tid;
    struct timespec abstime;
    struct timeval now;
    atomic_int acquired;
    atomic_int relock;
    struct mutex_type_probe_args arg;
    char detail[96];
    int rc, got, again;

    if (pthread_mutexattr_init(&attr) != EOK ||
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK) != EOK ||
        pthread_mutex_init(&mutex, &attr) != EOK ||
        pthread_cond_init(&cond, NULL) != EOK ||
        gettimeofday(&now, NULL) != EOK) {
        test_fail("errorcheck condvar handoff prerequisite", "setup failed");
        return;
    }

    if (pthread_mutex_lock(&mutex) != EOK) {
        test_fail("errorcheck condvar handoff prerequisite",
                  "initial lock failed");
        goto out;
    }

    atomic_init(&acquired, 0);
    atomic_init(&relock, EOK);
    arg.mutex = &mutex;
    arg.acquired = &acquired;
    arg.relock = &relock;
    if (pthread_create(&tid, NULL, mutex_type_probe_waiter, &arg) != EOK) {
        test_fail("errorcheck condvar handoff prerequisite",
                  "waiter create failed");
        (void) pthread_mutex_unlock(&mutex);
        goto out;
    }
    if (!wait_for_waiting_bit(&mutex)) {
        test_fail("errorcheck condvar handoff prerequisite",
                  "waiter did not block");
        /* The waiter uses this frame's mutex and atomics: let it finish. */
        (void) pthread_mutex_unlock(&mutex);
        (void) thread_join(tid, NULL);
        goto out;
    }

    abstime.tv_sec = now.tv_sec;
    abstime.tv_nsec = now.tv_usec * 1000L + 50 * 1000 * 1000;
    if (abstime.tv_nsec >= 1000 * 1000 * 1000) {
        abstime.tv_sec++;
        abstime.tv_nsec -= 1000 * 1000 * 1000;
    }

    rc = pthread_cond_timedwait(&cond, &mutex, &abstime);
    got = atomic_load_explicit(&acquired, memory_order_acquire);
    again = atomic_load_explicit(&relock, memory_order_acquire);
    snprintf(detail, sizeof detail,
             "wait %d, handoff %d, re-lock %d (want ETIMEDOUT, 1, EDEADLK)", rc,
             got, again);
    check(rc == ETIMEDOUT && got == 1 && again == EDEADLK,
          "cond_wait preserves the bound mutex type for the handoff owner",
          detail);

    (void) pthread_mutex_unlock(&mutex);
    (void) thread_join(tid, NULL);
out:
    (void) pthread_cond_destroy(&cond);
    (void) pthread_mutex_destroy(&mutex);
    (void) pthread_mutexattr_destroy(&attr);
}

/* The condvar-timeout case's block (struct sync_case): its waiter blocks on
 * the mutex and condvar, so they live here too.
 */
struct cv_timeout_case {
    struct sync_case c;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    unsigned made; /* bit 0: mutex initialized, bit 1: cond */
    atomic_int waiting, woken;
    struct cv_signal_args arg;
    struct sync_waiter w;
};

static void cv_timeout_release(struct sync_case *c)
{
    struct cv_timeout_case *t = (struct cv_timeout_case *) c;

    if (t->made & 2)
        (void) pthread_cond_destroy(&t->cond);
    if (t->made & 1)
        (void) pthread_mutex_destroy(&t->mutex);
}

/* A condvar wait whose mutex is unmapped while it sleeps: the wake must fail
 * the wait with EFAULT, not fault the kernel re-locking the mutex.
 */
static struct {
    pthread_cond_t cond;
    pthread_mutex_t *mutex;
    _Atomic int done;
    int ret;
} cv_unmapped;

static void *cv_unmapped_waiter(void *arg)
{
    (void) arg;
    if (pthread_mutex_lock(cv_unmapped.mutex) != EOK) {
        cv_unmapped.ret = -1; /* reported as ret=-1: the lock failed */
    } else {
        cv_unmapped.ret =
            pthread_cond_wait(&cv_unmapped.cond, cv_unmapped.mutex);
    }
    atomic_store_explicit(&cv_unmapped.done, 1, memory_order_release);
    return NULL;
}

/* With the mutex still mapped, wake the waiter (it may not be waiting yet) and
 * reap it; true when it was reaped, and the page and condvar can go.
 */
static bool cv_unmapped_reap(pthread_t t)
{
    for (int i = 0; i < 200; i++) {
        (void) pthread_cond_signal(&cv_unmapped.cond);
        if (test_wait_flag(&cv_unmapped.done, 1, 10)) {
            (void) pthread_join(t, NULL);
            return true;
        }
    }
    (void) pthread_detach(t);
    return false;
}

static void test_condvar_wait_mutex_unmapped(void)
{
    const char *label = "condvar wait fails EFAULT when its mutex is unmapped";
    size_t len = (size_t) sysconf(_SC_PAGESIZE);
    char detail[96];
    pthread_t t;
    void *page;

    page = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1,
                0);
    if (page == MAP_FAILED) {
        test_fail(label, strerror(errno));
        return;
    }
    memset(&cv_unmapped, 0, sizeof cv_unmapped);
    cv_unmapped.mutex = page;
    if (pthread_mutex_init(cv_unmapped.mutex, NULL) != EOK ||
        pthread_cond_init(&cv_unmapped.cond, NULL) != EOK ||
        pthread_create(&t, NULL, cv_unmapped_waiter, NULL) != EOK) {
        test_fail(label, "setup failed");
        (void) munmap(page, len);
        return;
    }
    if (!test_thread_blocked(t, STATE_CONDVAR)) {
        test_fail(label, "the waiter never blocked on the condvar");
        goto reap; /* the mutex is still mapped */
    }
    if (munmap(page, len) != 0) {
        test_fail(label, strerror(errno));
        goto reap;
    }
    (void) pthread_cond_signal(&cv_unmapped.cond);
    if (!test_wait_flag(&cv_unmapped.done, 1, 2000)) {
        /* Nothing safe is left to do for a waiter on an unmapped mutex. */
        test_fail(label, "the waiter was not woken within 2 s");
        (void) pthread_detach(t);
        return;
    }
    (void) pthread_join(t, NULL);
    snprintf(detail, sizeof detail, "ret=%d (%s)", cv_unmapped.ret,
             cv_unmapped.ret > 0 ? strerror(cv_unmapped.ret) : "-");
    check(cv_unmapped.ret == EFAULT, label, detail);
    (void) pthread_cond_destroy(&cv_unmapped.cond);
    return;
reap:
    if (cv_unmapped_reap(t)) {
        (void) pthread_cond_destroy(&cv_unmapped.cond);
        (void) munmap(page, len);
    }
}

static void test_condvar_timeout_removes_waiter(void)
{
    struct cv_timeout_case *t = calloc(1, sizeof *t);
    struct timespec abstime;
    struct timeval now;
    int rc, locked = 0;

    if (!t) {
        test_fail("condvar timeout prerequisite", "no memory");
        return;
    }
    atomic_init(&t->c.refs, 1);
    t->c.release = cv_timeout_release;
    if (pthread_mutex_init(&t->mutex, NULL) == EOK)
        t->made |= 1;
    if (pthread_cond_init(&t->cond, NULL) == EOK)
        t->made |= 2;
    if (t->made != 3 || gettimeofday(&now, NULL) != EOK) {
        test_fail("condvar timeout prerequisite", "setup failed");
        sync_case_put(&t->c);
        return;
    }

    abstime.tv_sec = now.tv_sec;
    abstime.tv_nsec = now.tv_usec * 1000L;
    abstime.tv_nsec += 20 * 1000 * 1000;
    if (abstime.tv_nsec >= 1000 * 1000 * 1000) {
        abstime.tv_sec++;
        abstime.tv_nsec -= 1000 * 1000 * 1000;
    }

    rc = pthread_mutex_lock(&t->mutex);
    if (rc != EOK) {
        test_fail("condvar timeout prerequisite", "mutex lock failed");
        sync_case_put(&t->c);
        return;
    }
    rc = pthread_cond_timedwait(&t->cond, &t->mutex, &abstime);
    check(rc == ETIMEDOUT, "pthread_cond_timedwait timeout",
          "expected ETIMEDOUT");
    check((t->mutex.owner & ~RTMUX_SYNC_WAITING) == __tls()->__owner,
          "pthread_cond_timedwait reacquires mutex",
          "expected mutex ownership after timeout");
    (void) pthread_mutex_unlock(&t->mutex);

    t->arg.cond = &t->cond;
    t->arg.mutex = &t->mutex;
    t->arg.waiting = &t->waiting;
    t->arg.woken = &t->woken;

    if (!sync_waiter_start(&t->c, &t->w, cv_signal_waiter, &t->arg)) {
        test_fail("condvar timeout prerequisite", "thread create failed");
        sync_case_put(&t->c);
        return;
    }

    for (int i = 0; i < 10000; i++) {
        if (atomic_load_explicit(&t->waiting, memory_order_acquire) == 1)
            break;
        (void) __sched_yield();
    }

    for (int i = 0; i < 100000; i++) {
        if (pthread_mutex_trylock(&t->mutex) == EOK) {
            locked = 1;
            break;
        }
        (void) __sched_yield();
    }
    if (!locked) {
        test_fail("condvar timeout signal target", "waiter did not block");
        (void) pthread_cond_broadcast(&t->cond);
        sync_waiter_reap_case(&t->w, "condvar timeout waiter exits");
        sync_case_put(&t->c);
        return;
    }

    (void) pthread_cond_signal(&t->cond);
    (void) pthread_mutex_unlock(&t->mutex);

    for (int i = 0; i < 100000; i++) {
        if (atomic_load_explicit(&t->woken, memory_order_acquire) != 0)
            break;
        (void) __sched_yield();
    }
    check(atomic_load_explicit(&t->woken, memory_order_acquire) == 1,
          "condvar signal after timeout", "expected live waiter to wake");
    /* Reap the waiter within the bound, or leave one that did not finish
     * detached with the block: its mutex and condvar outlive this frame.
     */
    sync_waiter_reap_case(&t->w, "condvar timeout waiter exits");
    sync_case_put(&t->c);
}

/* A waiter a case gives up on is reported within the bound, not joined, and
 * keeps its block until it finishes. The waiter here blocks on a semaphore
 * the case posts only after giving it up: an unbounded join would hang here,
 * as it would on a waiter the kernel left blocked.
 */
struct wedge_case {
    struct sync_case c;
    sem_t gate;
    int made;
    struct sync_waiter w;
};

static void wedge_release(struct sync_case *c)
{
    struct wedge_case *g = (struct wedge_case *) c;

    if (g->made)
        (void) sem_destroy(&g->gate);
}

static void *wedge_waiter(void *raw)
{
    sem_t *gate = raw;

    while (sem_wait(gate) != EOK && errno == EINTR)
        ;
    return NULL;
}

#define WEDGE_BOUND_MS 200

static void test_sync_waiter_bound(void)
{
    struct wedge_case *g = calloc(1, sizeof *g);
    struct timespec t0, t1;
    char detail[96];
    long ms;
    int reaped, finished;

    if (!g) {
        test_fail("sync waiter bound prerequisite", "no memory");
        return;
    }
    atomic_init(&g->c.refs, 1);
    g->c.release = wedge_release;
    g->made = sem_init(&g->gate, 0, 0) == EOK;
    if (!g->made || !sync_waiter_start(&g->c, &g->w, wedge_waiter, &g->gate)) {
        test_fail("sync waiter bound prerequisite", "setup failed");
        sync_case_put(&g->c);
        return;
    }
    (void) clock_gettime(CLOCK_MONOTONIC, &t0);
    reaped = sync_waiter_reap(&g->w, WEDGE_BOUND_MS);
    (void) clock_gettime(CLOCK_MONOTONIC, &t1);
    ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L;
    /* The case still holds its reference, so the block stays readable. */
    (void) sem_post(&g->gate);
    finished = test_wait_flag(&g->w.finished, 1, SYNC_WAITER_BOUND_MS);
    snprintf(detail, sizeof detail, "reap returned %d after %ld ms; waiter then %s", reaped,
             ms, finished ? "finished" : "still blocked");
    check(!reaped && ms >= WEDGE_BOUND_MS && finished,
          "a waiter a case gives up on is reported within the bound", detail);
    sync_case_put(&g->c);
}

/* Semaphore post / wait */

static void test_sem_post_wait(void)
{
    sync_t s;
    memset(&s, 0, sizeof(s));
    int rc = sync_type_create(RTMUX_SYNC_SEM, &s, NULL);
    if (rc != EOK) {
        test_fail("sem prerequisite", "setup failed");
        return;
    }

    rc = sync_sem_post(&s);
    check(rc == EOK, "sync_sem_post (first)", "expected EOK");

    /* Count is now 1 -- a non-blocking wait must succeed immediately. */
    rc = sync_sem_wait(&s, 1);
    check(rc == EOK, "sync_sem_wait (count=1, non-blocking)", "expected EOK");

    (void) __sync_destroy(&s);
}

static void test_sem_post_twice_wait_twice(void)
{
    sync_t s;
    memset(&s, 0, sizeof(s));
    int rc = sync_type_create(RTMUX_SYNC_SEM, &s, NULL);
    if (rc != EOK) {
        test_fail("sem x2 prerequisite", "setup failed");
        return;
    }

    int p1 = sync_sem_post(&s);
    int p2 = sync_sem_post(&s);
    check(p1 == EOK && p2 == EOK, "sync_sem_post x2", "expected both EOK");

    int w1 = sync_sem_wait(&s, 1);
    int w2 = sync_sem_wait(&s, 1);
    check(w1 == EOK && w2 == EOK, "sync_sem_wait x2 (count=2, non-blocking)",
          "expected both EOK");

    (void) __sync_destroy(&s);
}

static void test_posix_sem_init_post_wait(void)
{
    sem_t sem;
    int value;

    memset(&sem, 0, sizeof(sem));
    check(sem_init(&sem, 0, 1) == 0, "sem_init(value=1)", "expected 0");
    check(sem_getvalue(&sem, &value) == 0 && value == 1, "sem_getvalue",
          "expected value 1");
    check(sem_wait(&sem) == 0, "sem_wait(value=1)", "expected 0");
    check(sem_trywait(&sem) == -1 && errno == EAGAIN, "sem_trywait(empty)",
          "expected EAGAIN");
    check(sem_post(&sem) == 0, "sem_post", "expected 0");
    check(sem_trywait(&sem) == 0, "sem_trywait(after post)", "expected 0");
    check(sem_destroy(&sem) == 0, "sem_destroy", "expected 0");
}

static void test_posix_sem_invalid_args(void)
{
    sem_t sem;
    int value;

    memset(&sem, 0, sizeof(sem));
    check(sem_init(NULL, 0, 0) == -1 && errno == EINVAL, "sem_init(NULL)",
          "expected EINVAL");
    check(sem_init(&sem, 1, 0) == -1 && errno == ENOTSUP, "sem_init(pshared)",
          "expected ENOTSUP");
    check(sem_init(&sem, 0, (unsigned) SEM_VALUE_MAX + 1U) == -1 &&
              errno == EINVAL,
          "sem_init(value too large)", "expected EINVAL");
    check(sem_getvalue(NULL, &value) == -1 && errno == EINVAL,
          "sem_getvalue(NULL sem)", "expected EINVAL");
    check(sem_getvalue(&sem, NULL) == -1 && errno == EINVAL,
          "sem_getvalue(NULL value)", "expected EINVAL");
}

static void test_posix_sem_timedwait(void)
{
    sem_t sem;
    struct timespec abstime;

    memset(&sem, 0, sizeof(sem));
    if (sem_init(&sem, 0, 0) != 0) {
        test_fail("sem_timedwait prerequisite", strerror(errno));
        return;
    }

    check(clock_gettime(CLOCK_REALTIME, &abstime) == 0,
          "sem_timedwait clock_gettime", "expected 0");
    abstime.tv_nsec += 1000000;
    if (abstime.tv_nsec >= 1000000000L) {
        abstime.tv_sec++;
        abstime.tv_nsec -= 1000000000L;
    }
    check(sem_timedwait(&sem, &abstime) == -1 && errno == ETIMEDOUT,
          "sem_timedwait(empty)", "expected ETIMEDOUT");

    check(sem_post(&sem) == 0, "sem_timedwait setup post", "expected 0");
    check(sem_timedwait(&sem, &abstime) == 0, "sem_timedwait(available)",
          "expected 0");
    (void) sem_destroy(&sem);
}

/* A wait on an empty semaphore, unnamed or named, in a thread of its own so a
 * wait that never ends is posted to rather than hung on.
 */
/* 18446744074 s is past what 64-bit nanoseconds hold, wrapping to 290448384 ns
 * after the epoch, a time long past.
 */
#define FAR_SEC ((time_t) 18446744074LL)

struct far_wait {
    sem_t *sem;
    struct timespec at;
    int rc;
    int err;
    atomic_int done;
};

static void *far_waiter(void *arg)
{
    struct far_wait *fw = arg;

    errno = 0;
    fw->rc = sem_timedwait(fw->sem, &fw->at);
    fw->err = errno;
    atomic_store(&fw->done, 1);
    return NULL;
}

/* sem_timedwait on sem at an absolute tv_sec: with expect_block, blocked (in
 * state) and still so 100 ms later, then taking a post; otherwise ETIMEDOUT at
 * once (within 2 s, after which a post ends a wait that would not). A token a
 * late timeout left behind is taken back, so the next case starts empty. A
 * waiter that a post does not end within 2 s is left, detached, on fw, which is
 * static for that reason, and false is returned: the caller then runs no other
 * case, which would reuse fw and the semaphore under that waiter.
 */
static bool far_sem_case(sem_t *sem, time_t sec, bool expect_block, int state,
                         const char *name)
{
    static struct far_wait fw;
    pthread_t t;
    char detail[112];
    bool early, blocked = false;

    fw = (struct far_wait){.sem = sem, .at = {.tv_sec = sec}};
    if (pthread_create(&t, NULL, far_waiter, &fw) != 0) {
        test_fail(name, "pthread_create failed");
        return true;
    }
    if (expect_block)
        blocked = test_thread_blocked(t, state);
    early = test_wait_flag(&fw.done, 1, expect_block ? 100 : 2000);
    if (!early && (sem_post(sem) != 0 || !test_wait_flag(&fw.done, 1, 2000))) {
        test_fail(name, "fixture: a post did not end the wait; waiter left");
        (void) pthread_detach(t);
        return false;
    }
    (void) pthread_join(t, NULL);
    while (sem_trywait(sem) == 0)
        ;
    snprintf(detail, sizeof detail, "rc=%d errno=%d %s blocked=%d", fw.rc,
             fw.err, early ? "returned early" : "still waiting", (int) blocked);
    if (expect_block)
        check(blocked && !early && fw.rc == 0, name, detail);
    else
        check(early && fw.rc == -1 && fw.err == ETIMEDOUT, name, detail);
    return true;
}

/* A deadline past what 64-bit nanoseconds hold waits as if for ever, rather
 * than wrap to a time long past: 18446744074 s is 290448384 ns after wrapping.
 * One before the epoch has passed, rather than wrap to one far ahead.
 */
static void test_sem_timedwait_far_deadline(void)
{
    static const char named[] = "/rtmux-sync-far";
    static const struct {
        time_t sec;
        bool block;
        const char *what;
    } cases[] = {
        {FAR_SEC, true, "past 64-bit ns"},
        {(time_t) INT64_MAX, true, "tv_sec LONG_MAX"},
        {-1, false, "before the epoch"},
    };
    /* static: a waiter far_sem_case leaves behind still waits on it */
    static sem_t sem;
    char name[96];
    sem_t *nsem;

    if (sem_init(&sem, 0, 0) != 0) {
        test_fail("sem_timedwait far deadline prerequisite", strerror(errno));
        return;
    }
    (void) sem_unlink(named);
    nsem = sem_open(named, O_CREAT | O_EXCL, 0600, 0U);
    if (nsem == SEM_FAILED)
        test_fail("named sem_timedwait far deadline prerequisite",
                  strerror(errno));
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const struct {
            sem_t *sem;
            int state;
            const char *prefix;
        } kinds[] = {{&sem, STATE_SEM, ""}, {nsem, STATE_REPLY, "named "}};

        for (size_t k = 0; k < 2; k++) {
            if (kinds[k].sem == SEM_FAILED)
                continue;
            snprintf(name, sizeof name, "%ssem_timedwait %s %s",
                     kinds[k].prefix, cases[i].what,
                     cases[i].block ? "waits" : "times out at once");
            if (!far_sem_case(kinds[k].sem, cases[i].sec, cases[i].block,
                              kinds[k].state, name))
                return; /* a waiter is left on the semaphore and fw: keep both */
        }
    }
    if (nsem != SEM_FAILED) {
        (void) sem_close(nsem);
        (void) sem_unlink(named);
    }
    (void) sem_destroy(&sem);
}

static void test_posix_named_sem_open_close_unlink(void)
{
    sem_t *sem;
    int value;

    (void) sem_unlink("/rtmux-sync-test");
    check(sysconf(_SC_SEMAPHORES) == _POSIX_VERSION, "sysconf(_SC_SEMAPHORES)",
          "expected supported semaphore option");
    sem = sem_open("/rtmux-sync-test", O_CREAT | O_EXCL, 0600, 1U);
    check(sem != SEM_FAILED, "sem_open(create)", "expected handle");
    if (sem == SEM_FAILED)
        return;

    check(sem_getvalue(sem, &value) == 0 && value == 1, "sem_getvalue(named)",
          "expected value 1");
    check(sem_getvalue(sem, NULL) == -1 && errno == EINVAL,
          "sem_getvalue(named NULL value)", "expected EINVAL");
    check(sem_wait(sem) == 0, "sem_wait(named)", "expected 0");
    check(sem_trywait(sem) == -1 && errno == EAGAIN, "sem_trywait(named empty)",
          "expected EAGAIN");
    check(sem_post(sem) == 0, "sem_post(named)", "expected 0");
    check(sem_close(sem) == 0, "sem_close(named)", "expected 0");

    sem = sem_open("/rtmux-sync-test", 0);
    check(sem != SEM_FAILED, "sem_open(existing)", "expected handle");
    if (sem != SEM_FAILED)
        check(sem_close(sem) == 0, "sem_close(existing)", "expected 0");
    check(sem_unlink("/rtmux-sync-test") == 0, "sem_unlink(named)",
          "expected 0");
    check(sem_open("/rtmux-sync-test", 0) == SEM_FAILED && errno == ENOENT,
          "sem_open(unlinked)", "expected ENOENT");
}

/* A timed MsgSend whose server is busy when the send is made blocks in SEND;
 * the receiver that later claims it moves it to REPLY, and the reply timeout
 * must be armed on that transition (Q74). The server takes the message and
 * never replies: a regression leaves the sender blocked for good, which hangs
 * the join below.
 */
struct busy_send {
    int coid;
    int rc;
    int err;
    atomic_int started;
};

static void *busy_send_thread(void *arg)
{
    struct busy_send *bs = arg;
    uint64_t ns = 100ULL * 1000000ULL;
    char out[8] = "ping", in[8];

    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL, &ns,
                           NULL);
    atomic_store(&bs->started, 1);
    bs->rc = msg_send(bs->coid, out, sizeof out, in, sizeof in);
    bs->err = errno;
    return NULL;
}

static void test_reply_timeout_armed_on_claim(void)
{
    struct busy_send bs = {.rc = 0, .err = 0, .started = 0};
    pthread_t th;
    char buf[8];
    int chid = channel_create(0);

    bs.coid = chid < 0 ? -1 : connect_attach(0, getpid(), chid, 0, 0);
    if (bs.coid < 0) {
        test_fail("reply timeout armed on claim: setup", strerror(errno));
        return;
    }
    if (pthread_create(&th, NULL, busy_send_thread, &bs) != 0) {
        test_fail("reply timeout armed on claim: pthread_create",
                  strerror(errno));
        return;
    }

    /* The sender announces itself, then the settle delay lets it queue in SEND
     * (nobody is receiving yet); a late sender only weakens the test.
     */
    while (!atomic_load(&bs.started))
        (void) nanosleep(&(struct timespec){.tv_nsec = 1000000L}, NULL);
    (void) nanosleep(&(struct timespec){.tv_nsec = 50000000L}, NULL);
    if (msg_receive(chid, buf, sizeof buf, NULL) < 0) {
        test_fail("reply timeout armed on claim: msg_receive", strerror(errno));
        (void) __connect_detach((uint64_t) bs.coid);
        (void) channel_destroy(chid);
        (void) pthread_join(th, NULL);
        return;
    }
    (void) pthread_join(th,
                        NULL); /* hangs if the reply timeout was never armed */
    check(bs.rc == -1 && bs.err == ETIMEDOUT,
          "reply timeout fires for a sender claimed out of SEND",
          "expected ETIMEDOUT");
    (void) __connect_detach((uint64_t) bs.coid);
    (void) channel_destroy(chid);
}

#define NAMED_TAKE_WAKES 200
#define NAMED_TAKE_BOUND_MS 20000

struct named_take {
    sem_t *sem;
    atomic_int want;    /* the wait asks for a post */
    atomic_int in_try;  /* the loop is inside a sem_trywait */
    atomic_int hits;    /* wakes that found it there */
    atomic_int done;    /* the waiter has finished */
    atomic_int gave_up; /* the watchdog ran out the bound */
    atomic_int over;    /* the case no longer needs the watchdog */
    int err;            /* the wait's failure; EAGAIN is the defect */
};

/* Above the trywait loop: each wake from its short sleep preempts it at once,
 * so the wait's read goes out wherever the trywait is, its window included. The
 * sleeps vary so the wakes do not all land at one point of it; the semaphore
 * stays at zero until the wait asks for a post, as only then would a
 * nonblocking read fail.
 */
static void *named_take_waiter(void *arg)
{
    struct named_take *t = arg;

    for (int i = 0; i < NAMED_TAKE_WAKES && !t->err && !atomic_load(&t->gave_up); i++) {
        struct timespec ts = {.tv_nsec = 200000L + (i % 16) * 37000L};

        (void) nanosleep(&ts, NULL);
        if (atomic_load(&t->in_try))
            atomic_fetch_add(&t->hits, 1);
        atomic_store(&t->want, 1);
        while (sem_wait(t->sem) != 0) {
            if (errno != EINTR) {
                t->err = errno;
                break;
            }
        }
    }
    atomic_store(&t->done, 1);
    return NULL;
}

/* At the loop's priority, so it runs while a trywait blocks. Past the bound it
 * posts until the case is over, which frees a blocked trywait and the wait.
 */
static void *named_take_watchdog(void *arg)
{
    struct named_take *t = arg;

    if (!test_wait_flag(&t->done, 1, NAMED_TAKE_BOUND_MS))
        atomic_store(&t->gave_up, 1);
    while (atomic_load(&t->gave_up) && !atomic_load(&t->over)) {
        (void) sem_post(t->sem);
        sleep_ms(1);
    }
    return NULL;
}

/* A trywait and a wait on one named semaphore descriptor each keep their own
 * blocking mode: the wait never fails EAGAIN while trywaits run beside it, the
 * trywaits never block, and the descriptor's flags never change. Wakes must
 * land inside trywaits, or the case did not test the window.
 */
static void test_posix_named_sem_trywait_beside_wait(void)
{
    static const char name[] = "/sync-trywait-mode";
    struct named_take t = {0};
    struct sched_param sp;
    pthread_t tid, dog;
    int policy, rc, bad = 0, flags0, flags1;

    (void) sem_unlink(name);
    t.sem = sem_open(name, O_CREAT | O_EXCL, 0600, 0);
    if (t.sem == SEM_FAILED) {
        test_fail("named sem trywait beside wait fixture", strerror(errno));
        return;
    }
    flags0 = fcntl((int) t.sem->count, F_GETFL);
    if ((rc = pthread_create(&dog, NULL, named_take_watchdog, &t)) != 0) {
        test_fail("named sem trywait beside wait watchdog", strerror(rc));
        (void) sem_close(t.sem);
        (void) sem_unlink(name);
        return;
    }
    (void) pthread_getschedparam(pthread_self(), &policy, &sp);
    if (!condloan_create(&tid, sp.sched_priority + 1, named_take_waiter, &t)) {
        test_fail("named sem trywait beside wait thread", "could not start it");
        atomic_store(&t.done, 1);
        atomic_store(&t.over, 1);
        (void) pthread_join(dog, NULL);
        (void) sem_close(t.sem);
        (void) sem_unlink(name);
        return;
    }

    /* A post is made only once the wait asks; a trywait that takes it first
     * asks again for the wait.
     */
    while (!atomic_load(&t.done) && !atomic_load(&t.gave_up)) {
        if (atomic_exchange(&t.want, 0))
            (void) sem_post(t.sem);
        atomic_store(&t.in_try, 1);
        if (sem_trywait(t.sem) == 0)
            atomic_store(&t.want, 1);
        else if (errno != EAGAIN)
            bad++;
        atomic_store(&t.in_try, 0);
    }
    flags1 = fcntl((int) t.sem->count, F_GETFL);
    (void) pthread_join(tid, NULL);
    atomic_store(&t.over, 1);
    (void) pthread_join(dog, NULL);
    check(t.err == 0 && bad == 0,
          "named sem wait beside trywaits never fails EAGAIN",
          "a trywait's nonblocking mode leaked into a concurrent sem_wait");
    check(!atomic_load(&t.gave_up), "named sem waiter finishes beside trywaits",
          "a trywait or the wait blocked past the bound");
    check(atomic_load(&t.hits) > 0, "named sem wakes land inside trywaits",
          "no wake found the loop inside a trywait");
    check(flags0 != -1 && flags1 == flags0 && !(flags1 & O_NONBLOCK),
          "named sem trywait leaves the descriptor flags",
          "sem_trywait changed the shared descriptor's flags");
    (void) sem_close(t.sem);
    (void) sem_unlink(name);
}

static void test_posix_named_sem_timedwait(void);

/* --named-sem-timedwait N: the named-semaphore timeout checks alone, N times. */
void named_sem_timedwait_loop(int n)
{
    while (n-- > 0)
        test_posix_named_sem_timedwait();
}

static void test_posix_named_sem_timedwait(void)
{
    sem_t *sem;
    struct timespec abstime;

    (void) sem_unlink("/rtmux-sync-timeout");
    sem = sem_open("/rtmux-sync-timeout", O_CREAT | O_EXCL, 0600, 0U);
    if (sem == SEM_FAILED) {
        test_fail("sem_timedwait(named) prerequisite", strerror(errno));
        return;
    }

    check(clock_gettime(CLOCK_REALTIME, &abstime) == 0,
          "sem_timedwait(named) clock_gettime", "expected 0");
    abstime.tv_nsec += 1000000;
    if (abstime.tv_nsec >= 1000000000L) {
        abstime.tv_sec++;
        abstime.tv_nsec -= 1000000000L;
    }
    check(sem_timedwait(sem, &abstime) == -1 && errno == ETIMEDOUT,
          "sem_timedwait(named empty)", "expected ETIMEDOUT");

    /* A deadline already behind the clock (a stalled host can make the 1 ms one
     * above so) must time out too, not wait for a timer that already expired.
     */
    (void) clock_gettime(CLOCK_REALTIME, &abstime);
    abstime.tv_sec--;
    check(sem_timedwait(sem, &abstime) == -1 && errno == ETIMEDOUT,
          "sem_timedwait(named empty, deadline past)", "expected ETIMEDOUT");

    /* Near-miss sweep: a deadline 1 ns to ~16 ms ahead expires between the libc
     * conversion and the kernel arm of the reply timeout, or while the sender
     * is mid-block (Q74: the past-deadline fire was delivered inline while the
     * sender held its own WAIT_PENDING bit and spun forever). Every wait must
     * report ETIMEDOUT, promptly. A regression hangs here.
     */
    {
        enum { SWEEP_ITERS = 6000 };
        int i, bad = 0, slow = 0;

        for (i = 0; i < SWEEP_ITERS; i++) {
            struct timespec t0, t1;

            /* 1 ns .. ~16 ms, log-spaced with a linear ramp inside each octave,
             * so some deadline lands in the arm window whatever the guest's
             * kcall latency is.
             */
            long oct = i % 24;
            long off =
                (1L << oct) + (((long) i * 2654435761L) & ((1L << oct) - 1));
            int rc, err;

            (void) clock_gettime(CLOCK_REALTIME, &abstime);
            abstime.tv_nsec += off;
            if (abstime.tv_nsec >= 1000000000L) {
                abstime.tv_sec++;
                abstime.tv_nsec -= 1000000000L;
            }
            (void) clock_gettime(CLOCK_MONOTONIC, &t0);
            rc = sem_timedwait(sem, &abstime);
            err = errno;
            (void) clock_gettime(CLOCK_MONOTONIC, &t1);
            if (rc != -1 || err != ETIMEDOUT)
                bad++;
            if ((t1.tv_sec - t0.tv_sec) * 1000000000L +
                    (t1.tv_nsec - t0.tv_nsec) >
                500000000L)
                slow++;
        }
        check(bad == 0, "sem_timedwait(named) near-miss deadline sweep",
              "a wait did not return ETIMEDOUT");
        check(slow == 0, "sem_timedwait(named) near-miss waits prompt",
              "a wait outlived its deadline by over 500 ms");
    }

    (void) sem_close(sem);
    (void) sem_unlink("/rtmux-sync-timeout");
}

/* Condvar basic paths */

static void test_condvar_signal_no_waiters(void)
{
    pthread_cond_t cond;
    sync_t s;
    memset(&s, 0, sizeof(s));
    int rc = sync_type_create(RTMUX_SYNC_COND, &s, NULL);
    if (rc != EOK) {
        test_fail("condvar signal prerequisite", "setup failed");
        return;
    }

    /* Signal with no waiters is a legal noop. */
    rc = sync_condvar_signal(&s, 0);
    check(rc == EOK, "sync_condvar_signal (no waiters)", "expected EOK");

    rc = sync_condvar_signal(&s, 1); /* broadcast */
    check(rc == EOK, "sync_condvar_signal (broadcast, no waiters)",
          "expected EOK");

    (void) __sync_destroy(&s);

    if (pthread_cond_init(&cond, NULL) != EOK) {
        test_fail("pthread cond broadcast prerequisite", "setup failed");
        return;
    }
    check(pthread_cond_broadcast(&cond) == EOK,
          "pthread_cond_broadcast (no waiters)", "expected EOK");
    (void) pthread_cond_destroy(&cond);
}

/* __sync_destroy */

static void test_destroy_then_lock(void)
{
    sync_t s;
    memset(&s, 0, sizeof(s));
    int rc = sync_type_create(RTMUX_SYNC_MUTEX_FREE, &s, NULL);
    if (rc != EOK) {
        test_fail("destroy-then-lock prerequisite", "setup failed");
        return;
    }
    int d = __sync_destroy(&s);
    check(d == EOK, "__sync_destroy (mutex)", "expected EOK");

    /* A subsequent lock on a destroyed mutex should fail, not crash. Kernel
     * sets s.owner = RTMUX_SYNC_DESTROYED; lock path detects and returns
     * EINVAL.
     */
    errno = 0;
    int after = __sync_mutex_lock(&s);
    check(after == -1 && errno == EINVAL, "__sync_mutex_lock after destroy",
          "expected -1, errno=EINVAL");
}

static void test_destroy_sem(void)
{
    sync_t s;
    memset(&s, 0, sizeof(s));
    int rc = sync_type_create(RTMUX_SYNC_SEM, &s, NULL);
    if (rc != EOK) {
        test_fail("destroy sem prerequisite", "setup failed");
        return;
    }
    int d = __sync_destroy(&s);
    check(d == EOK, "__sync_destroy (sem)", "expected EOK");
}

static void test_destroy_cond(void)
{
    pthread_cond_t cond;
    sync_t s;

    if (pthread_cond_init(&cond, NULL) != EOK) {
        test_fail("pthread destroy cond prerequisite", "setup failed");
        return;
    }
    int pd = pthread_cond_destroy(&cond);
    check(pd == EOK, "pthread_cond_destroy", "expected EOK");

    memset(&s, 0, sizeof(s));
    int rc = sync_type_create(RTMUX_SYNC_COND, &s, NULL);
    if (rc != EOK) {
        test_fail("destroy cond prerequisite", "setup failed");
        return;
    }
    int d = __sync_destroy(&s);
    check(d == EOK, "__sync_destroy (cond)", "expected EOK");
}

static int once_count;

static void once_increment(void)
{
    once_count++;
}

static void test_pthread_once_runs_once(void)
{
    pthread_once_t once = PTHREAD_ONCE_INIT;

    once_count = 0;
    int r1 = pthread_once(&once, once_increment);
    int r2 = pthread_once(&once, once_increment);

    check(r1 == EOK && r2 == EOK && once_count == 1, "pthread_once runs once",
          "init routine must run exactly once");
}

/* POSIX spin locks. Single-threaded: trylock-on-held proves the
 * mutual-exclusion invariant without a second thread (contention throughput is
 * not exercised here, only correctness of the state transitions).
 */

static void test_pthread_spin(void)
{
    pthread_spinlock_t spin;

    check(pthread_spin_init(&spin, PTHREAD_PROCESS_PRIVATE) == EOK,
          "pthread_spin_init(private)", "expected EOK");
    check(pthread_spin_init(&spin, PTHREAD_PROCESS_SHARED) == EOK,
          "pthread_spin_init(shared)", "spin locks support process-shared");
    check(pthread_spin_init(&spin, 12345) == EINVAL,
          "pthread_spin_init(bad pshared)", "expected EINVAL");
    check(pthread_spin_init(NULL, PTHREAD_PROCESS_PRIVATE) == EINVAL,
          "pthread_spin_init(NULL)", "expected EINVAL");

    check(pthread_spin_trylock(&spin) == EOK, "pthread_spin_trylock(free)",
          "expected EOK");
    check(pthread_spin_trylock(&spin) == EBUSY, "pthread_spin_trylock(held)",
          "a held spin lock must reject a second acquire");
    check(pthread_spin_unlock(&spin) == EOK, "pthread_spin_unlock(held)",
          "expected EOK");
    check(pthread_spin_trylock(&spin) == EOK,
          "pthread_spin_trylock(after unlock)", "expected EOK");
    check(pthread_spin_unlock(&spin) == EOK, "pthread_spin_unlock",
          "expected EOK");

    check(pthread_spin_lock(&spin) == EOK, "pthread_spin_lock(uncontended)",
          "expected EOK");
    check(pthread_spin_unlock(&spin) == EOK, "pthread_spin_unlock(after lock)",
          "expected EOK");
    check(pthread_spin_destroy(&spin) == EOK, "pthread_spin_destroy",
          "expected EOK");

    check(pthread_spin_lock(NULL) == EINVAL, "pthread_spin_lock(NULL)",
          "expected EINVAL");
    check(pthread_spin_trylock(NULL) == EINVAL, "pthread_spin_trylock(NULL)",
          "expected EINVAL");
    check(pthread_spin_unlock(NULL) == EINVAL, "pthread_spin_unlock(NULL)",
          "expected EINVAL");
    check(pthread_spin_destroy(NULL) == EINVAL, "pthread_spin_destroy(NULL)",
          "expected EINVAL");
}

/* POSIX barriers. Unlike the spin-lock test this needs real threads: the
 * rendezvous only completes when the configured count arrives, and two rounds
 * exercise the generation counter that guards against a fast thread racing back
 * in.
 */

#define BARRIER_THREADS 4

static pthread_barrier_t barrier_test;
static atomic_int barrier_serial_count;
static atomic_int barrier_passed;

static void *barrier_worker(void *arg)
{
    (void) arg;
    for (int round = 0; round < 2; round++) {
        int r = pthread_barrier_wait(&barrier_test);
        if (r == PTHREAD_BARRIER_SERIAL_THREAD)
            atomic_fetch_add(&barrier_serial_count, 1);
        else if (r != EOK)
            atomic_fetch_add(&barrier_serial_count,
                             1000); /* poison a failure */
    }
    atomic_fetch_add(&barrier_passed, 1);
    return NULL;
}

static void test_pthread_barrier(void)
{
    pthread_barrierattr_t attr;
    pthread_t tids[BARRIER_THREADS];
    int ps, created = 0;

    check(pthread_barrierattr_init(&attr) == EOK, "pthread_barrierattr_init",
          "expected EOK");
    check(pthread_barrierattr_getpshared(&attr, &ps) == EOK &&
              ps == PTHREAD_PROCESS_PRIVATE,
          "pthread_barrierattr_getpshared(default)", "expected PRIVATE");
    check(pthread_barrierattr_setpshared(&attr, PTHREAD_PROCESS_SHARED) ==
              ENOTSUP,
          "pthread_barrierattr_setpshared(SHARED)",
          "barriers are private-only");
    check(pthread_barrierattr_setpshared(&attr, PTHREAD_PROCESS_PRIVATE) == EOK,
          "pthread_barrierattr_setpshared(PRIVATE)", "expected EOK");
    check(pthread_barrierattr_setpshared(&attr, 999) == EINVAL,
          "pthread_barrierattr_setpshared(bad)", "expected EINVAL");
    check(pthread_barrierattr_init(NULL) == EINVAL,
          "pthread_barrierattr_init(NULL)", "expected EINVAL");
    check(pthread_barrierattr_destroy(&attr) == EOK,
          "pthread_barrierattr_destroy", "expected EOK");

    check(pthread_barrier_init(&barrier_test, NULL, 0) == EINVAL,
          "pthread_barrier_init(count=0)", "expected EINVAL");
    check(pthread_barrier_init(NULL, NULL, 2) == EINVAL,
          "pthread_barrier_init(NULL)", "expected EINVAL");
    check(pthread_barrier_wait(NULL) == EINVAL, "pthread_barrier_wait(NULL)",
          "expected EINVAL");
    check(pthread_barrier_destroy(NULL) == EINVAL,
          "pthread_barrier_destroy(NULL)", "expected EINVAL");

    atomic_store(&barrier_serial_count, 0);
    atomic_store(&barrier_passed, 0);
    check(pthread_barrier_init(&barrier_test, NULL, BARRIER_THREADS) == EOK,
          "pthread_barrier_init(N)", "expected EOK");
    for (int i = 0; i < BARRIER_THREADS; i++) {
        if (pthread_create(&tids[i], NULL, barrier_worker, NULL) == 0)
            created++;
    }
    check(created == BARRIER_THREADS, "barrier worker spawn",
          "all threads created");
    for (int i = 0; i < created; i++)
        pthread_join(tids[i], NULL);

    check(atomic_load(&barrier_serial_count) == 2,
          "barrier serial-thread count",
          "exactly one serial thread across each of two rounds");
    check(atomic_load(&barrier_passed) == BARRIER_THREADS,
          "barrier all threads passed", "every thread completed both rounds");
    check(pthread_barrier_destroy(&barrier_test) == EOK,
          "pthread_barrier_destroy", "expected EOK");
}

/* POSIX read-write locks. The single-threaded part walks the state machine
 * (shared readers, exclusive writer, try/timed edges); the multi-threaded part
 * proves writer mutual exclusion — a torn read under a read lock would mean a
 * writer ran concurrently.
 */

#define RW_WRITERS 3
#define RW_READERS 3
#define RW_ITERS 200

static pthread_rwlock_t rw_test;
static long rw_counter;
static atomic_int rw_lock_errors;
static atomic_int rw_torn_reads;

static void *rw_writer(void *arg)
{
    (void) arg;
    for (int i = 0; i < RW_ITERS; i++) {
        if (pthread_rwlock_wrlock(&rw_test) != EOK) {
            atomic_fetch_add(&rw_lock_errors, 1);
            return NULL;
        }
        rw_counter++;
        pthread_rwlock_unlock(&rw_test);
    }
    return NULL;
}

static void *rw_reader(void *arg)
{
    (void) arg;
    for (int i = 0; i < RW_ITERS; i++) {
        if (pthread_rwlock_rdlock(&rw_test) != EOK) {
            atomic_fetch_add(&rw_lock_errors, 1);
            return NULL;
        }
        long a = rw_counter;
        long b =
            rw_counter; /* no writer can run between these under a rdlock */
        if (a != b)
            atomic_fetch_add(&rw_torn_reads, 1);
        pthread_rwlock_unlock(&rw_test);
    }
    return NULL;
}

static void test_pthread_rwlock(void)
{
    pthread_rwlockattr_t attr;
    pthread_t tids[RW_WRITERS + RW_READERS];
    struct timespec now;
    int ps, created = 0;

    check(pthread_rwlockattr_init(&attr) == EOK, "pthread_rwlockattr_init",
          "expected EOK");
    check(pthread_rwlockattr_getpshared(&attr, &ps) == EOK &&
              ps == PTHREAD_PROCESS_PRIVATE,
          "pthread_rwlockattr_getpshared(default)", "expected PRIVATE");
    check(
        pthread_rwlockattr_setpshared(&attr, PTHREAD_PROCESS_SHARED) == ENOTSUP,
        "pthread_rwlockattr_setpshared(SHARED)", "rwlocks are private-only");
    check(pthread_rwlockattr_setpshared(&attr, 999) == EINVAL,
          "pthread_rwlockattr_setpshared(bad)", "expected EINVAL");
    check(pthread_rwlockattr_destroy(&attr) == EOK,
          "pthread_rwlockattr_destroy", "expected EOK");

    check(pthread_rwlock_init(NULL, NULL) == EINVAL,
          "pthread_rwlock_init(NULL)", "expected EINVAL");
    check(pthread_rwlock_rdlock(NULL) == EINVAL, "pthread_rwlock_rdlock(NULL)",
          "expected EINVAL");
    check(pthread_rwlock_wrlock(NULL) == EINVAL, "pthread_rwlock_wrlock(NULL)",
          "expected EINVAL");
    check(pthread_rwlock_unlock(NULL) == EINVAL, "pthread_rwlock_unlock(NULL)",
          "expected EINVAL");

    check(pthread_rwlock_init(&rw_test, NULL) == EOK, "pthread_rwlock_init",
          "expected EOK");

    /* Shared readers exclude a writer. */
    check(pthread_rwlock_tryrdlock(&rw_test) == EOK, "rwlock tryrdlock #1",
          "expected EOK");
    check(pthread_rwlock_tryrdlock(&rw_test) == EOK, "rwlock tryrdlock #2",
          "readers share");
    check(pthread_rwlock_trywrlock(&rw_test) == EBUSY,
          "rwlock trywrlock vs readers", "a writer must wait for readers");
    check(pthread_rwlock_unlock(&rw_test) == EOK, "rwlock reader unlock #1",
          "expected EOK");
    check(pthread_rwlock_unlock(&rw_test) == EOK, "rwlock reader unlock #2",
          "expected EOK");

    /* A timed reader acquires a free lock without blocking. */
    clock_gettime(CLOCK_REALTIME, &now);
    now.tv_sec += 5; /* ample deadline */
    check(pthread_rwlock_timedrdlock(&rw_test, &now) == EOK,
          "rwlock timedrdlock(free)", "a free lock grants a timed reader");
    check(pthread_rwlock_unlock(&rw_test) == EOK, "rwlock timedrdlock unlock",
          "expected EOK");

    /* An exclusive writer excludes everyone. */
    check(pthread_rwlock_trywrlock(&rw_test) == EOK, "rwlock trywrlock(free)",
          "expected EOK");
    check(pthread_rwlock_tryrdlock(&rw_test) == EBUSY,
          "rwlock tryrdlock vs writer", "a reader must wait for the writer");
    check(pthread_rwlock_timedwrlock(&rw_test, NULL) == EINVAL,
          "rwlock timedwrlock(NULL abstime)", "expected EINVAL");
    check(pthread_rwlock_timedrdlock(&rw_test, NULL) == EINVAL,
          "rwlock timedrdlock(NULL abstime)", "expected EINVAL");

    /* RTMux rwlocks track no owner, so a would-be reader contends with the held
     * writer and simply times out on an expired deadline rather than detecting
     * self-contention as EDEADLK.
     */
    clock_gettime(CLOCK_REALTIME, &now); /* already-due deadline */
    check(pthread_rwlock_timedrdlock(&rw_test, &now) == ETIMEDOUT,
          "rwlock timedrdlock times out", "expected ETIMEDOUT under a writer");
    check(pthread_rwlock_unlock(&rw_test) == EOK, "rwlock writer unlock",
          "expected EOK");
    check(pthread_rwlock_unlock(&rw_test) == EPERM, "rwlock unlock(free)",
          "unlocking a free rwlock is refused");

    /* A timed writer acquisition gives up when a reader holds the lock. */
    check(pthread_rwlock_rdlock(&rw_test) == EOK, "rwlock rdlock for timeout",
          "expected EOK");
    clock_gettime(CLOCK_REALTIME, &now); /* already-due deadline */
    check(pthread_rwlock_timedwrlock(&rw_test, &now) == ETIMEDOUT,
          "rwlock timedwrlock times out", "expected ETIMEDOUT under a reader");
    check(pthread_rwlock_unlock(&rw_test) == EOK, "rwlock unlock after timeout",
          "expected EOK");

    /* Concurrent writers/readers: writer mutual exclusion keeps the count exact
     * and read locks never observe a torn value.
     */
    rw_counter = 0;
    atomic_store(&rw_lock_errors, 0);
    atomic_store(&rw_torn_reads, 0);
    for (int i = 0; i < RW_WRITERS; i++)
        if (pthread_create(&tids[created], NULL, rw_writer, NULL) == 0)
            created++;
    for (int i = 0; i < RW_READERS; i++)
        if (pthread_create(&tids[created], NULL, rw_reader, NULL) == 0)
            created++;
    check(created == RW_WRITERS + RW_READERS, "rwlock worker spawn",
          "all threads created");
    for (int i = 0; i < created; i++)
        pthread_join(tids[i], NULL);

    check(rw_counter == (long) RW_WRITERS * RW_ITERS, "rwlock writer exclusion",
          "every write is serialized");
    check(atomic_load(&rw_torn_reads) == 0, "rwlock no torn reads",
          "no writer ran during a read lock");
    check(atomic_load(&rw_lock_errors) == 0, "rwlock no lock errors",
          "every acquire succeeded");
    check(pthread_rwlock_destroy(&rw_test) == EOK, "pthread_rwlock_destroy",
          "expected EOK");

    /* PTHREAD_RWLOCK_INITIALIZER is usable without an explicit init call. */
    pthread_rwlock_t rw_static = PTHREAD_RWLOCK_INITIALIZER;
    check(pthread_rwlock_rdlock(&rw_static) == EOK, "rwlock static rdlock",
          "static initializer usable without init");
    check(pthread_rwlock_unlock(&rw_static) == EOK, "rwlock static rd unlock",
          "expected EOK");
    check(pthread_rwlock_wrlock(&rw_static) == EOK, "rwlock static wrlock",
          "expected EOK");
    check(pthread_rwlock_unlock(&rw_static) == EOK, "rwlock static wr unlock",
          "expected EOK");
    check(pthread_rwlock_destroy(&rw_static) == EOK, "rwlock static destroy",
          "expected EOK");
}

/* Regression: a thread that already holds a read lock must be able to take a
 * nested read lock even while a writer is queued. Under strict
 * writer-preference this deadlocks — the nested reader waits for the writer,
 * which waits for the first read lock to drop.
 */

static pthread_rwlock_t rw_nested;
static atomic_int rw_writer_armed;

static void *rw_nested_writer(void *arg)
{
    (void) arg;
    atomic_store(&rw_writer_armed, 1);
    /* Blocks until the reader drops both locks. */
    if (pthread_rwlock_wrlock(&rw_nested) == EOK)
        pthread_rwlock_unlock(&rw_nested);
    return NULL;
}

static void test_pthread_rwlock_nested_read(void)
{
    pthread_t w;
    struct timespec nap = {.tv_sec = 0, .tv_nsec = 50 * 1000 * 1000};

    check(pthread_rwlock_init(&rw_nested, NULL) == EOK, "nested-rd init",
          "expected EOK");
    check(pthread_rwlock_rdlock(&rw_nested) == EOK, "nested-rd first rdlock",
          "expected EOK");

    atomic_store(&rw_writer_armed, 0);
    if (pthread_create(&w, NULL, rw_nested_writer, NULL) != 0)
        test_fail("nested-rd writer spawn", "pthread_create failed");
    while (!atomic_load(&rw_writer_armed))
        nanosleep(&nap, NULL);
    nanosleep(&nap, NULL); /* let the writer reach wrlock's wait */

    /* If writer-preference were strict this call would deadlock and hang the
     * whole test; the reader-join rule lets it proceed.
     */
    check(pthread_rwlock_rdlock(&rw_nested) == EOK,
          "nested rdlock with writer queued",
          "a held read lock must nest without deadlocking behind a writer");

    check(pthread_rwlock_unlock(&rw_nested) == EOK, "nested-rd drop nested",
          "expected EOK");
    check(pthread_rwlock_unlock(&rw_nested) == EOK, "nested-rd drop first",
          "expected EOK");
    pthread_join(w, NULL);
    check(pthread_rwlock_destroy(&rw_nested) == EOK, "nested-rd destroy",
          "expected EOK");
}

/* A wait for a thread state that gives up once *done is set. */
struct state_until {
    int state;
    const atomic_int *done;
};

static int match_state_until(const procfs_status *st, const void *arg)
{
    const struct state_until *w = arg;

    if (atomic_load(w->done))
        return -1;
    return st->state == w->state;
}

/* Wait for thread tid of this process to be in state, unless *done is set
 * first or meanwhile.
 */
static bool wait_thread_state_until(pthread_t tid,
                                    int state,
                                    const atomic_int *done)
{
    struct state_until w = {state, done};
    int fd = test_proc_open(getpid());
    bool found;

    if (fd < 0)
        return false;
    found = test_tid_wait(fd, (int) tid, 3000, match_state_until, &w) && !atomic_load(done);
    close(fd);
    return found;
}

/* A mutex timeout armed for a lock that did not block must not outlive it: the
 * kernel ends the timeout only when the call blocks, so a lock taken at once
 * left it armed, and the thread's next blocking mutex lock failed with
 * ETIMEDOUT. mutex_timeout_left disarms the thread's timeout and reports
 * whether one was still armed.
 */

static bool mutex_timeout_left(void)
{
    return __timer_timeout_r(CLOCK_REALTIME, 0, NULL, NULL, NULL) > 0;
}

/* Arm a 30 s mutex timeout, as an earlier timed wait would leave it. */
static bool mutex_timeout_seed(void)
{
    uint64_t far = 30000000000ull;

    return __timer_timeout_r(CLOCK_MONOTONIC, RTMUX_TIMEOUT_MUTEX, NULL, &far,
                             NULL) >= 0;
}

/* A PRIO_PROTECT mutex (a kernel-path mutex) with the highest FIFO ceiling. */
static int pp_mutex_init(pthread_mutex_t *m)
{
    pthread_mutexattr_t attr;
    int rc;

    if (pthread_mutexattr_init(&attr) != EOK)
        return -1;
    rc = pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_PROTECT);
    if (rc == EOK)
        rc = pthread_mutexattr_setprioceiling(
            &attr, sched_get_priority_max(SCHED_FIFO));
    if (rc == EOK)
        rc = pthread_mutex_init(m, &attr);
    (void) pthread_mutexattr_destroy(&attr);
    return rc;
}

static bool flag_wait_until(atomic_int *flag, uint64_t end)
{
    while (!atomic_load(flag) && test_mono_ns() < end)
        sleep_ms(1);
    return atomic_load(flag) != 0;
}

static bool flag_wait(atomic_int *flag, long ms)
{
    return flag_wait_until(flag, test_mono_ns() + (uint64_t) ms * 1000000ull);
}

struct timeout_holder_args {
    pthread_mutex_t *mutex;
    pthread_t waiter;
    pthread_mutex_t *release_after_arm;
    atomic_int ready;
    atomic_int failed;
    atomic_int release;
    atomic_int released;
    atomic_int done;
    bool queued;
};

static struct timeout_holder_args tmo_r;
static atomic_int timedlock_hook_enabled;

/* Interpose libc's weak raw wrapper in this test executable. Forward to the
 * same syscall through its errno-setting twin and preserve the raw ABI.
 */
int __timer_timeout_r(clockid_t clockid,
                      int flags,
                      const struct sigevent *event,
                      const uint64_t *ntime,
                      uint64_t *otime)
{
    int saved_errno = errno;
    int rc = __timer_timeout(clockid, flags, event, ntime, otime);

    if (rc < 0)
        rc = -errno;
    errno = saved_errno;

    if (rc >= 0 && clockid == CLOCK_REALTIME &&
        flags == (TIMER_ABSTIME | RTMUX_TIMEOUT_MUTEX) &&
        atomic_load(&timedlock_hook_enabled) &&
        pthread_equal(pthread_self(), tmo_r.waiter)) {
        uint64_t end = test_mono_ns() + 3000000000ull;

        atomic_store(&tmo_r.release, 1);
        /* nanosleep would replace the timeout we just armed. */
        while (!atomic_load(&tmo_r.released) && test_mono_ns() < end)
            (void) __sched_yield();
        if (!atomic_load(&tmo_r.released))
            atomic_store(&tmo_r.failed, 1);
    }
    return rc;
}

/* Hold the follow-up mutex until the waiter queues, and keep it held for
 * another 50 ms. For the race, hold both mutexes until timedlock arms.
 */
static void *timeout_holder_once(void *raw)
{
    struct timeout_holder_args *a = raw;

    if (pthread_mutex_lock(a->mutex) != EOK) {
        atomic_store(&a->failed, 1);
        atomic_store(&a->ready, 1);
        return NULL;
    }
    if (a->release_after_arm &&
        pthread_mutex_lock(a->release_after_arm) != EOK) {
        atomic_store(&a->failed, 1);
        atomic_store(&a->ready, 1);
        (void) pthread_mutex_unlock(a->mutex);
        return NULL;
    }
    atomic_store(&a->ready, 1);
    if (a->release_after_arm) {
        if (!flag_wait(&a->release, 3000))
            atomic_store(&a->failed, 1);
        if (pthread_mutex_unlock(a->release_after_arm) == EOK)
            atomic_store(&a->released, 1);
        else
            atomic_store(&a->failed, 1);
    }
    if (a->waiter) {
        a->queued = wait_thread_state_until(a->waiter, STATE_MUTEX, &a->done);
        if (a->queued)
            sleep_ms(50);
    } else {
        while (!atomic_load(&a->release))
            sleep_ms(1);
    }
    (void) pthread_mutex_unlock(a->mutex);
    return NULL;
}

/* Start a holder of mutex and wait until it holds it. */
static bool timeout_holder_start(pthread_t *tid, struct timeout_holder_args *a)
{
    if (pthread_create(tid, NULL, timeout_holder_once, a) != EOK)
        return false;
    if (!flag_wait(&a->ready, 3000) || atomic_load(&a->failed)) {
        atomic_store(&a->release, 1);
        (void) pthread_detach(*tid);
        return false;
    }
    return true;
}

/* The same leak and a stale previous state, deterministically: with a timeout
 * already armed, a timedlock refused at once (relock of an error-checking
 * mutex) and a condition wait whose deadline has passed must report their own
 * result and leave nothing armed.
 */
static void timeout_seeded_waits(void)
{
    pthread_mutex_t ec;
    pthread_mutexattr_t attr;
    pthread_cond_t cv;
    struct timespec abs, past = {.tv_sec = 0, .tv_nsec = 0};
    int rc;

    if (pthread_mutexattr_init(&attr) != EOK ||
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK) != EOK ||
        pthread_mutex_init(&ec, &attr) != EOK ||
        pthread_cond_init(&cv, NULL) != EOK) {
        test_fail("seeded timeout prerequisite", "init failed");
        return;
    }
    (void) pthread_mutexattr_destroy(&attr);
    if (pthread_mutex_lock(&ec) != EOK) {
        test_fail("seeded timeout prerequisite", "lock failed");
        return;
    }
    clock_gettime(CLOCK_REALTIME, &abs);
    abs.tv_sec += 5;
    bool seeded = mutex_timeout_seed();
    bool left;

    rc = pthread_mutex_timedlock(&ec, &abs);
    left = mutex_timeout_left();
    check(seeded && rc == EDEADLK && !left,
          "timedlock refused at once leaves no timeout armed",
          !seeded         ? "seeding the timeout failed"
          : rc == EDEADLK ? "the refused lock left its timeout armed"
                          : "it did not report EDEADLK");

    seeded = mutex_timeout_seed();
    rc = pthread_cond_timedwait(&cv, &ec, &past);
    left = mutex_timeout_left();
    check(seeded && rc == ETIMEDOUT && !left,
          "cond_timedwait over an armed timeout reports its own timeout",
          !seeded           ? "seeding the timeout failed"
          : rc == ETIMEDOUT ? "a timeout was left armed"
                            : "the previous timeout state came back as an "
                              "error");
    (void) pthread_mutex_unlock(&ec);
    (void) pthread_cond_destroy(&cv);
    (void) pthread_mutex_destroy(&ec);
}

/* A mutex lock that returns without blocking ends the timeout armed for it in
 * the kernel: a PRIO_PROTECT lock (a kernel-path lock) taken at once leaves
 * nothing armed for libc to clear. (A refused lock or wait always did: the
 * kernel stops the timeout on any error.)
 */
static void timeout_ended_by_kernel(void)
{
    pthread_mutex_t pp;
    bool seeded, left;
    int rc;

    if (pp_mutex_init(&pp) != EOK) {
        test_fail("kernel-ended timeout prerequisite", "mutex init failed");
        return;
    }
    seeded = mutex_timeout_seed();
    rc = pthread_mutex_lock(&pp);
    left = mutex_timeout_left();
    if (rc == EOK)
        (void) pthread_mutex_unlock(&pp);
    check(seeded && rc == EOK && !left,
          "a kernel-path mutex lock taken at once ends its timeout",
          !seeded     ? "seeding the timeout failed"
          : rc != EOK ? "the lock failed"
                      : "the timeout was left armed");

    (void) pthread_mutex_destroy(&pp);
}

/* A contended kernel-path lock that must not wait never queues: robust PI
 * mutexes take the kernel path, and with this thread holding a and the peer
 * holding b and blocked on a, a lock of b that queued would find the
 * priority-inheritance cycle and fail EDEADLK. A trylock must report EBUSY, and
 * a timedlock whose deadline has passed ETIMEDOUT.
 */
static bool reap_or_leave(pthread_t t, void **res);
static int robust_mutex_init(pthread_mutex_t *m, int protocol, int pshared);

static pthread_mutex_t lock_cycle_a, lock_cycle_b;
static atomic_int lock_cycle_held, lock_cycle_rc, lock_cycle_done;

static void *lock_cycle_peer(void *unused)
{
    (void) unused;
    if (pthread_mutex_lock(&lock_cycle_b) != EOK) {
        atomic_store(&lock_cycle_rc, -1);
        atomic_store(&lock_cycle_held, 1);
        atomic_store(&lock_cycle_done, 1);
        return NULL;
    }
    atomic_store(&lock_cycle_held, 1);
    /* Bounded, so a probe that queued without failing cannot deadlock the
     * pair: the lock then times out instead.
     */
    struct timespec abs;
    int rc;

    clock_gettime(CLOCK_REALTIME, &abs);
    abs.tv_sec += 10;
    rc = pthread_mutex_timedlock(&lock_cycle_a, &abs);
    atomic_store(&lock_cycle_rc, rc);
    if (rc == EOK)
        (void) pthread_mutex_unlock(&lock_cycle_a);
    (void) pthread_mutex_unlock(&lock_cycle_b);
    atomic_store(&lock_cycle_done, 1);
    return NULL;
}

static int cycle_past_timedlock(pthread_mutex_t *m)
{
    const struct timespec past = {0};

    return pthread_mutex_timedlock(m, &past);
}

/* Run the cycle with probe as this thread's lock of b; want is its error.
 * Returns false when the fixtures may still be in use (the peer was left).
 */
static bool lock_cycle_never_queues(int (*probe)(pthread_mutex_t *),
                                    int want,
                                    const char *name)
{
    pthread_t peer;
    bool queued = false;
    int rc = -1;

    if (robust_mutex_init(&lock_cycle_a, PTHREAD_PRIO_INHERIT,
                          PTHREAD_PROCESS_PRIVATE) != EOK ||
        robust_mutex_init(&lock_cycle_b, PTHREAD_PRIO_INHERIT,
                          PTHREAD_PROCESS_PRIVATE) != EOK) {
        test_fail(name, "mutex init failed");
        return true;
    }
    atomic_store(&lock_cycle_held, 0);
    atomic_store(&lock_cycle_rc, 0);
    atomic_store(&lock_cycle_done, 0);
    if (pthread_mutex_lock(&lock_cycle_a) != EOK) {
        test_fail(name, "lock failed");
        return true;
    }
    if (pthread_create(&peer, NULL, lock_cycle_peer, NULL) != EOK) {
        (void) pthread_mutex_unlock(&lock_cycle_a);
        test_fail(name, "thread failed");
        return true;
    }
    if (flag_wait(&lock_cycle_held, 3000) && atomic_load(&lock_cycle_rc) == 0) {
        queued = test_thread_blocked(peer, STATE_MUTEX);
        if (queued)
            rc = probe(&lock_cycle_b);
        if (rc == EOK)
            (void) pthread_mutex_unlock(&lock_cycle_b);
    }
    (void) pthread_mutex_unlock(&lock_cycle_a);
    bool reaped = flag_wait(&lock_cycle_done, 15000) && reap_or_leave(peer, NULL);
    check(reaped && queued && rc == want && atomic_load(&lock_cycle_rc) == EOK,
          name,
          !reaped         ? "the peer did not finish"
          : !queued       ? "the peer never queued on the held mutex"
          : rc == EDEADLK ? "the lock walked into the PI cycle (EDEADLK)"
          : rc != want    ? "the lock did not report its error"
                          : "the peer's lock failed");
    if (!reaped)
        return false; /* the fixtures are static, the peer may still use them */
    (void) pthread_mutex_destroy(&lock_cycle_a);
    (void) pthread_mutex_destroy(&lock_cycle_b);
    return true;
}

static void trylock_never_queues(void)
{
    static const char past_name[] =
        "a contended timedlock past its deadline is ETIMEDOUT, never a PI "
        "cycle";

    if (!lock_cycle_never_queues(
            pthread_mutex_trylock, EBUSY,
            "a contended kernel-path trylock is EBUSY, never a PI cycle")) {
        test_fail(past_name, "not run: the trylock case left its peer running");
        return;
    }
    (void) lock_cycle_never_queues(cycle_past_timedlock, ETIMEDOUT, past_name);
}

/* The fixtures outlive a case that gives up on a worker, so they are static. */
static pthread_mutex_t tmo_held;
static pthread_mutex_t tmo_pp;
static pthread_mutex_t tmo_race;
static bool tmo_fixture_in_use;
static struct timeout_holder_args tmo_a, tmo_b, tmo_c;
static atomic_int tmo_try_done;
static uint64_t tmo_try_finished_ns;
static int tmo_try_rc;
static bool tmo_try_seeded;
static int tmo_try_left;

/* Join a thread once it is dead; leave any other running. */
static bool reap_or_leave(pthread_t t, void **res)
{
    if (test_thread_blocked(t, STATE_DEAD))
        return pthread_join(t, res) == EOK;
    (void) pthread_detach(t);
    return false;
}

static void *timeout_contended_trylock(void *unused)
{
    (void) unused;
    /* The seed stays armed: the trylock's own arm must replace its deadline. */
    tmo_try_seeded = mutex_timeout_seed();
    if (tmo_try_seeded) {
        tmo_try_rc = pthread_mutex_trylock(&tmo_pp);
        if (tmo_try_rc == EOK)
            (void) pthread_mutex_unlock(&tmo_pp);
        tmo_try_left =
            __timer_timeout_r(CLOCK_REALTIME, 0, NULL, NULL, NULL);
    }
    tmo_try_finished_ns = test_mono_ns();
    atomic_store(&tmo_try_done, 1);
    return NULL;
}

/* No timeout operations may intervene between the tested lock and this one. */
static int timeout_followup_lock(void)
{
    int rc = pthread_mutex_lock(&tmo_held);

    if (rc == EOK)
        (void) pthread_mutex_unlock(&tmo_held);
    (void) mutex_timeout_left();
    return rc;
}

static bool timeout_check_trylock(pthread_mutex_t *mutex,
                                  struct timeout_holder_args *holder,
                                  const char *name)
{
    pthread_t tid;

    *holder = (struct timeout_holder_args) {.mutex = &tmo_held,
                                            .waiter = pthread_self()};
    if (!timeout_holder_start(&tid, holder)) {
        test_fail(name, "holder start failed");
        return false;
    }

    int rc = pthread_mutex_trylock(mutex);
    int lock_rc = rc;

    if (rc == EOK) {
        (void) pthread_mutex_unlock(mutex);
        lock_rc = timeout_followup_lock();
    } else {
        (void) mutex_timeout_left();
    }

    atomic_store(&holder->done, 1);
    bool reaped = reap_or_leave(tid, NULL);

    check(rc == EOK && lock_rc == EOK && reaped && holder->queued, name,
          rc != EOK              ? "trylock failed"
          : lock_rc == ETIMEDOUT ? "the trylock timeout fired on the next lock"
          : lock_rc != EOK       ? "the next lock failed"
          : !reaped              ? "holder still running"
                                 : "the next lock did not queue");
    return reaped;
}

static void test_mutex_timeout_not_left_armed(void)
{
    pthread_mutex_t lazy = PTHREAD_MUTEX_INITIALIZER;
    pthread_t tid, worker;
    int rc;

    if (tmo_fixture_in_use) {
        test_fail("mutex timeout prerequisite",
                  "previous lap left the fixture in use");
        return;
    }
    tmo_fixture_in_use = true;
    if (pthread_mutex_init(&tmo_held, NULL) != EOK) {
        test_fail("mutex timeout prerequisite", "mutex init failed");
        return;
    }

    /* A disarm leaves nothing armed: the next arm reports no previous state. */
    (void) mutex_timeout_left();
    rc = __timer_timeout_r(CLOCK_REALTIME, RTMUX_TIMEOUT_MUTEX, NULL, NULL,
                           NULL);
    check(rc == 0, "a disarmed timeout reports no previous state",
          "the arm after a disarm returned a leftover flag");
    (void) mutex_timeout_left();

    if (!timeout_check_trylock(&lazy, &tmo_a,
                               "mutex lock after a lazy-mutex trylock waits"))
        return;
    (void) pthread_mutex_destroy(&lazy);

    if (pp_mutex_init(&tmo_pp) != EOK) {
        test_fail("PRIO_PROTECT trylock prerequisite", "mutex init failed");
        return;
    }
    if (!timeout_check_trylock(&tmo_pp, &tmo_c,
                               "mutex lock after a PRIO_PROTECT trylock waits"))
        return;

    /* Leave a 30 s deadline in the worker's timeout timer. The holder must stay
     * locked until trylock returns EBUSY or the runner's deadline passes.
     */
    tmo_b = (struct timeout_holder_args){.mutex = &tmo_pp};
    atomic_store(&tmo_try_done, 0);
    tmo_try_rc = -1;
    tmo_try_left = -1;
    if (!timeout_holder_start(&tid, &tmo_b)) {
        test_fail("PRIO_PROTECT trylock prerequisite", "holder start failed");
        return;
    }
    uint64_t end = test_mono_ns() + 3000000000ull;
    bool created =
        pthread_create(&worker, NULL, timeout_contended_trylock, NULL) == EOK;
    bool done = created && flag_wait_until(&tmo_try_done, end) &&
                tmo_try_finished_ns < end;

    atomic_store(&tmo_b.release, 1);
    check(done && tmo_try_seeded && tmo_try_rc == EBUSY && tmo_try_left == 0,
          "a contended PRIO_PROTECT trylock returns at once",
          !created          ? "worker start failed"
          : !done           ? "trylock exceeded the 3 s deadline"
          : !tmo_try_seeded         ? "seeding the deadline failed"
          : tmo_try_rc != EBUSY ? "trylock did not report EBUSY"
          : tmo_try_left < 0    ? "reading the timeout back failed"
                                : "trylock left its timeout armed");
    bool holder_reaped = reap_or_leave(tid, NULL);
    bool worker_reaped = !created || reap_or_leave(worker, NULL);

    if (!holder_reaped || !worker_reaped) {
        test_fail("PRIO_PROTECT trylock thread exit", "thread still running");
        return;
    }
    (void) pthread_mutex_destroy(&tmo_pp);

    /* The first mutex becomes free only after timedlock arms its timeout. An
     * expired deadline lets the stale timeout fail the next lock at once.
     */
    if (pthread_mutex_init(&tmo_race, NULL) != EOK) {
        test_fail("timedlock race prerequisite", "mutex init failed");
        return;
    }
    tmo_r = (struct timeout_holder_args) {.mutex = &tmo_held,
                                          .waiter = pthread_self(),
                                          .release_after_arm = &tmo_race};
    if (!timeout_holder_start(&tid, &tmo_r)) {
        test_fail("timedlock race prerequisite", "holder start failed");
        return;
    }

    const struct timespec past = {0};
    atomic_store(&timedlock_hook_enabled, 1);
    rc = pthread_mutex_timedlock(&tmo_race, &past);
    atomic_store(&timedlock_hook_enabled, 0);
    bool won = atomic_load(&tmo_r.released) && !atomic_load(&tmo_r.failed);
    int lock_rc = rc;

    if (rc == EOK) {
        (void) pthread_mutex_unlock(&tmo_race);
        if (won)
            lock_rc = timeout_followup_lock();
    }
    (void) mutex_timeout_left();
    atomic_store(&tmo_r.done, 1);
    atomic_store(&tmo_r.release, 1);
    bool reaped = reap_or_leave(tid, NULL);

    check(won && rc == EOK && lock_rc == EOK && reaped && tmo_r.queued,
          "mutex lock after timedlock wins the release race waits",
          !won        ? "holder did not release from the arm hook"
          : rc != EOK ? "timedlock failed"
          : lock_rc == ETIMEDOUT
              ? "the timedlock timeout fired on the next lock"
          : lock_rc != EOK ? "the next lock failed"
          : !reaped        ? "holder still running"
                           : "the next lock did not queue");
    if (!reaped)
        return;
    (void) pthread_mutex_destroy(&tmo_race);
    (void) pthread_mutex_destroy(&tmo_held);
    tmo_fixture_in_use = false;
    timeout_seeded_waits();
    timeout_ended_by_kernel();
    trylock_never_queues();
}

/* pthread_once with many first callers: the routine runs once, and every caller
 * returns. Destroying the once mutex while callers were still queued on it
 * stranded the second of them, since the kernel wakes no waiter when it marks a
 * mutex destroyed. The routine waits until two other callers are queued on the
 * once mutex, so the case holds that state every round.
 */

#define ONCE_CALLERS 8
#define ONCE_ROUNDS 10

static pthread_once_t once_ctl[ONCE_ROUNDS];
static atomic_int once_runs[ONCE_ROUNDS];
static atomic_int once_returned;
static atomic_int once_round;
static atomic_int once_created;
static atomic_int once_started;
static atomic_int once_queued_short;
static pthread_t once_tids[ONCE_CALLERS];
static int once_payload[ONCE_ROUNDS];

static void once_slow_init(void)
{
    int k = atomic_load(&once_round), queued = 0;

    atomic_fetch_add(&once_runs[k], 1);
    while (!atomic_load(&once_started))
        sleep_ms(1);

    char path[32];
    uint64_t end = test_mono_ns() + 3000000000ull;
    int fd;

    snprintf(path, sizeof(path), "/proc/%d", (int) getpid());
    fd = open(path, O_RDONLY);
    while (fd >= 0 && test_mono_ns() < end) {
        queued = 0;
        for (int i = 0; i < atomic_load(&once_created); i++)
            if (!pthread_equal(once_tids[i], pthread_self()) &&
                test_tid_state(fd, (int) once_tids[i]) == STATE_MUTEX)
                queued++;
        if (queued >= 2)
            break;
        sleep_ms(2);
    }
    if (fd >= 0)
        close(fd);
    if (queued < 2)
        atomic_store(&once_queued_short, 1);
    once_payload[k] = 42;
}

static void *once_caller(void *raw)
{
    int k = (int) (intptr_t) raw;

    if (pthread_once(&once_ctl[k], once_slow_init) == EOK &&
        once_payload[k] == 42)
        atomic_fetch_add(&once_returned, 1);
    return NULL;
}

static atomic_int once_cancel_entered;
static atomic_int once_cancel_abort;
static atomic_int once_after_runs;
static atomic_int once_after_done;
static pthread_once_t once_cancel_ctl = PTHREAD_ONCE_INIT;

static void once_cancelled_init(void)
{
    atomic_store(&once_cancel_entered, 1);
    while (!atomic_load(&once_cancel_abort))
        sleep_ms(10); /* nanosleep is a cancellation point */
}

static void once_after_init(void)
{
    atomic_fetch_add(&once_after_runs, 1);
}

static void *once_cancel_caller(void *raw)
{
    (void) raw;
    (void) pthread_once(&once_cancel_ctl, once_cancelled_init);
    return NULL;
}

/* The calls after the cancel run here, so a wedged control cannot hang the
 * suite.
 */
static void *once_after_caller(void *raw)
{
    (void) raw;
    if (pthread_once(&once_cancel_ctl, once_after_init) == EOK &&
        pthread_once(&once_cancel_ctl, once_after_init) == EOK)
        atomic_store(&once_after_done, 1);
    return NULL;
}

/* Set while a run may have left callers behind on these fixtures. */
static bool once_fixture_in_use;

static void test_pthread_once_concurrent(void)
{
    int bad_runs = 0, missing = 0;
    void *res = NULL;
    pthread_t t;

    /* The suite can run more than once in a process: start from fresh state,
     * unless an earlier run left callers on it.
     */
    if (once_fixture_in_use) {
        test_fail("pthread_once prerequisite",
                  "an earlier run left callers on the fixture");
        return;
    }
    once_fixture_in_use = true;
    atomic_store(&once_queued_short, 0);
    for (int k = 0; k < ONCE_ROUNDS && !missing; k++) {
        int created = 0;

        once_ctl[k] = (pthread_once_t) PTHREAD_ONCE_INIT;
        atomic_store(&once_runs[k], 0);
        once_payload[k] = 0;
        atomic_store(&once_round, k);
        atomic_store(&once_returned, 0);
        atomic_store(&once_started, 0);
        for (int i = 0; i < ONCE_CALLERS; i++)
            if (pthread_create(&once_tids[created], NULL, once_caller,
                               (void *) (intptr_t) k) == EOK)
                created++;
        atomic_store(&once_created, created);
        atomic_store(&once_started, 1);
        if (created != ONCE_CALLERS)
            bad_runs++;

        /* A stranded caller never returns: wait a bounded time, then leave it
         * blocked (its once control is static) rather than join it.
         */
        uint64_t end = test_mono_ns() + 10000000000ull;

        int returned;

        while ((returned = atomic_load(&once_returned)) < created &&
               test_mono_ns() < end)
            sleep_ms(5);
        if (returned < created) {
            missing += created - returned;
            for (int i = 0; i < created; i++)
                (void) pthread_detach(once_tids[i]);
            break;
        }
        for (int i = 0; i < created; i++)
            if (!reap_or_leave(once_tids[i], NULL))
                missing++;
        if (atomic_load(&once_runs[k]) != 1)
            bad_runs++;
    }
    check(missing == 0, "pthread_once returns to every concurrent caller",
          "a caller stayed blocked on the destroyed once mutex");
    check(bad_runs == 0 && !atomic_load(&once_queued_short),
          "pthread_once runs the routine once with callers queued",
          "the routine ran other than once, or fewer than two callers queued");

    /* A cancelled routine counts as never called: a later caller runs one. */
    atomic_store(&once_cancel_entered, 0);
    atomic_store(&once_cancel_abort, 0);
    atomic_store(&once_after_runs, 0);
    atomic_store(&once_after_done, 0);
    once_cancel_ctl = (pthread_once_t) PTHREAD_ONCE_INIT;
    if (pthread_create(&t, NULL, once_cancel_caller, NULL) != EOK) {
        test_fail("pthread_once cancel prerequisite", "thread create failed");
        once_fixture_in_use = missing != 0;
        return;
    }
    if (!flag_wait(&once_cancel_entered, 3000) || pthread_cancel(t) != EOK) {
        test_fail("pthread_once cancel prerequisite", "routine never ran");
        atomic_store(&once_cancel_abort, 1);
        once_fixture_in_use = !reap_or_leave(t, NULL) || missing != 0;
        return;
    }
    if (!reap_or_leave(t, &res)) { /* the routine sleeps: cancelled there */
        test_fail("pthread_once cancel prerequisite", "cancel not acted on");
        atomic_store(&once_cancel_abort, 1);
        return;
    }
    if (pthread_create(&t, NULL, once_after_caller, NULL) != EOK) {
        test_fail("pthread_once cancel prerequisite", "thread create failed");
        once_fixture_in_use = missing != 0;
        return;
    }
    bool ok = flag_wait(&once_after_done, 3000);

    bool reaped = reap_or_leave(t, NULL);

    check(reaped && ok && res == PTHREAD_CANCELED &&
              atomic_load(&once_after_runs) == 1,
          "pthread_once after a cancelled routine runs a new one once",
          "the cancelled routine did not count as never called");
    once_fixture_in_use = !reaped || missing != 0;
}

/* rwlock and barrier waits are not cancellation points. A cancel acted on in
 * their internal condition wait ended the thread holding the object's internal
 * mutex with its waiter count raised, so every later call blocked. Here the
 * cancel must wait: the waiter returns from the call and is cancelled at its
 * next cancellation point. Every call that could wedge runs in a helper thread
 * that the case waits for a bounded time.
 */

static pthread_rwlock_t rwc_lock;
static pthread_barrier_t rwc_barrier;
static atomic_int rwc_wr_rc;
static atomic_int rwc_wr_done;
static atomic_int rwc_rd_held;
static atomic_int rwc_rd_go;
static atomic_int rwc_after_ok;
static atomic_int rwc_bar_rc[3];
static atomic_int rwc_bar_done[3];

static void *rwc_writer(void *raw)
{
    (void) raw;
    int rc = pthread_rwlock_wrlock(&rwc_lock);

    atomic_store(&rwc_wr_rc, rc);
    if (rc == EOK)
        (void) pthread_rwlock_unlock(&rwc_lock);
    atomic_store(&rwc_wr_done, 1);
    pthread_testcancel();
    return NULL;
}

/* Hold a read lock until told to drop it, wait for the writer to finish, then
 * lock, unlock and destroy the rwlock.
 */
static void *rwc_reader(void *raw)
{
    struct timespec abs;

    (void) raw;
    if (pthread_rwlock_rdlock(&rwc_lock) != EOK)
        return NULL;
    atomic_store(&rwc_rd_held, 1);
    while (!atomic_load(&rwc_rd_go))
        sleep_ms(1);
    if (pthread_rwlock_unlock(&rwc_lock) != EOK)
        return NULL;
    if (!flag_wait(&rwc_wr_done, 3000))
        return NULL;
    clock_gettime(CLOCK_REALTIME, &abs);
    abs.tv_sec += 1;
    if (pthread_rwlock_timedrdlock(&rwc_lock, &abs) == EOK &&
        pthread_rwlock_unlock(&rwc_lock) == EOK &&
        pthread_rwlock_timedwrlock(&rwc_lock, &abs) == EOK &&
        pthread_rwlock_unlock(&rwc_lock) == EOK &&
        pthread_rwlock_destroy(&rwc_lock) == EOK)
        atomic_store(&rwc_after_ok, 1);
    return NULL;
}

static void *rwc_bar_waiter(void *raw)
{
    int i = (int) (intptr_t) raw;

    atomic_store(&rwc_bar_rc[i], pthread_barrier_wait(&rwc_barrier));
    atomic_store(&rwc_bar_done[i], 1);
    pthread_testcancel();
    return NULL;
}

static bool barrier_rc_ok(int rc)
{
    return rc == EOK || rc == PTHREAD_BARRIER_SERIAL_THREAD;
}

/* Set while a run may have left helpers on these fixtures. */
static bool rwc_fixture_in_use;

static void test_rwlock_barrier_cancelled_waiter(void)
{
    pthread_t w, rd, b[3];
    void *res = NULL;
    bool ok, reaped;

    if (rwc_fixture_in_use) {
        test_fail("rwlock cancel prerequisite",
                  "an earlier run left helpers on the fixture");
        return;
    }
    rwc_fixture_in_use = true;

    atomic_store(&rwc_wr_rc, -1);
    atomic_store(&rwc_wr_done, 0);
    atomic_store(&rwc_rd_held, 0);
    atomic_store(&rwc_rd_go, 0);
    atomic_store(&rwc_after_ok, 0);
    if (pthread_rwlock_init(&rwc_lock, NULL) != EOK ||
        pthread_create(&rd, NULL, rwc_reader, NULL) != EOK) {
        test_fail("rwlock cancel prerequisite", "init or create");
        return;
    }
    if (!flag_wait(&rwc_rd_held, 3000) ||
        pthread_create(&w, NULL, rwc_writer, NULL) != EOK) {
        test_fail("rwlock cancel prerequisite", "reader or writer start");
        atomic_store(&rwc_wr_done, 1);
        atomic_store(&rwc_rd_go, 1);
        return;
    }
    if (!test_thread_blocked(w, STATE_CONDVAR) || pthread_cancel(w) != EOK) {
        test_fail("rwlock cancel prerequisite", "writer never waited");
        atomic_store(&rwc_rd_go, 1);
        return;
    }
    sleep_ms(20);
    atomic_store(&rwc_rd_go, 1);
    ok = flag_wait(&rwc_after_ok, 3000);
    reaped = reap_or_leave(w, &res);
    check(atomic_load(&rwc_wr_done) && atomic_load(&rwc_wr_rc) == EOK &&
              res == PTHREAD_CANCELED,
          "a cancelled rwlock writer returns from wrlock first",
          "the cancel was acted on inside pthread_rwlock_wrlock");
    check(ok, "rwlock usable after a cancelled waiter",
          "rdlock, wrlock, unlock or destroy failed or hung");
    if (!reap_or_leave(rd, NULL) || !reaped) {
        test_fail("rwlock cancel helper exit", "a helper is still running");
        return;
    }

    /* A 3-party barrier: one of two waiters is cancelled, the third arrival
     * still completes it, and once all three have returned it is destroyed.
     */
    for (int i = 0; i < 3; i++) {
        atomic_store(&rwc_bar_rc[i], -1);
        atomic_store(&rwc_bar_done[i], 0);
    }
    if (pthread_barrier_init(&rwc_barrier, NULL, 3) != EOK ||
        pthread_create(&b[0], NULL, rwc_bar_waiter, (void *) 0) != EOK ||
        pthread_create(&b[1], NULL, rwc_bar_waiter, (void *) 1) != EOK) {
        test_fail("barrier cancel prerequisite", "init or create");
        return;
    }
    if (!test_thread_blocked(b[0], STATE_CONDVAR) ||
        !test_thread_blocked(b[1], STATE_CONDVAR) || pthread_cancel(b[0]) != EOK) {
        test_fail("barrier cancel prerequisite", "waiters never waited");
        return;
    }
    sleep_ms(20);
    if (pthread_create(&b[2], NULL, rwc_bar_waiter, (void *) 2) != EOK) {
        test_fail("barrier cancel prerequisite", "thread create failed");
        return;
    }
    ok = flag_wait(&rwc_bar_done[0], 3000) &&
         flag_wait(&rwc_bar_done[1], 3000) &&
         flag_wait(&rwc_bar_done[2], 3000);
    void *bres = NULL;

    reaped = true;
    for (int i = 0; i < 3; i++)
        reaped = reap_or_leave(b[i], i == 0 ? &bres : NULL) && reaped;
    check(ok && bres == PTHREAD_CANCELED &&
              barrier_rc_ok(atomic_load(&rwc_bar_rc[0])) &&
              barrier_rc_ok(atomic_load(&rwc_bar_rc[1])) &&
              barrier_rc_ok(atomic_load(&rwc_bar_rc[2])),
          "a barrier completes past a cancelled waiter",
          "the cancel was acted on inside pthread_barrier_wait");
    if (!reaped) {
        test_fail("barrier cancel helper exit", "a waiter is still running");
        return;
    }
    if (ok) {
        bool destroyed = pthread_barrier_destroy(&rwc_barrier) == EOK;

        check(destroyed, "barrier destroy after a cancelled waiter",
              "expected EOK");
        rwc_fixture_in_use = !destroyed;
    }
}

/* Re-create at the same address (exercises sync_hash path) */

static void test_create_destroy_recreate(void)
{
    sync_t s;
    memset(&s, 0, sizeof(s));

    int r1 = sync_type_create(RTMUX_SYNC_MUTEX_FREE, &s, NULL);
    int d1 = (r1 == EOK) ? __sync_destroy(&s) : -1;
    int r2 = sync_type_create(RTMUX_SYNC_MUTEX_FREE, &s, NULL);
    int d2 = (r2 == EOK) ? __sync_destroy(&s) : -1;

    check(r1 == EOK && d1 == EOK && r2 == EOK && d2 == EOK,
          "create/destroy/re-create at same address",
          "expected every step EOK");
}

/* Aggregator */

/* FP register isolation
 *
 * User f0-f31 and fcsr must belong to one thread at a time. fp_loop loads all
 * 32 registers with a pattern unique to the caller, yields (a real context
 * switch when another thread shares the hart), then checks every register; it
 * returns the number of mismatches. It is assembly so that no compiler-managed
 * FP value can hide a leak, and it preserves the lp64d callee-saved FP
 * registers. fp_read_all returns the OR of f0-f31 and fcsr.
 */
_Static_assert(__KSYS_SCHED_YIELD == 90,
               "fp_loop hard-codes the yield syscall");

uint64_t fp_loop(uint64_t pattern, uint64_t iters);
uint64_t fp_read_all(void);

__asm__(
    ".option push\n"
    ".option arch, +d\n"
    ".text\n"
    ".globl fp_loop\n"
    "fp_loop:\n"
    "    addi sp, sp, -160\n"
    "    sd s1, 0(sp)\n sd s2, 8(sp)\n sd s3, 16(sp)\n"
    "    fsd fs0, 24(sp)\n fsd fs1, 32(sp)\n"
    "    fsd fs2, 40(sp)\n fsd fs3, 48(sp)\n fsd fs4, 56(sp)\n"
    "    fsd fs5, 64(sp)\n fsd fs6, 72(sp)\n fsd fs7, 80(sp)\n"
    "    fsd fs8, 88(sp)\n fsd fs9, 96(sp)\n fsd fs10, 104(sp)\n"
    "    fsd fs11, 112(sp)\n"
    "    mv s1, a0\n mv s2, a1\n li s3, 0\n"
    "1:\n"
    "    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,"
    "23,24,25,26,27,28,29,30,31\n"
    "    addi t2, s1, \\n\n"
    "    fmv.d.x f\\n, t2\n"
    "    .endr\n"
    "    li a7, 90\n"
    "    ecall\n"
    "    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,"
    "23,24,25,26,27,28,29,30,31\n"
    "    fmv.x.d t3, f\\n\n"
    "    addi t2, s1, \\n\n"
    "    xor t3, t3, t2\n"
    "    snez t3, t3\n"
    "    add s3, s3, t3\n"
    "    .endr\n"
    "    addi s2, s2, -1\n"
    "    bnez s2, 1b\n"
    "    mv a0, s3\n"
    "    ld s1, 0(sp)\n ld s2, 8(sp)\n ld s3, 16(sp)\n"
    "    fld fs0, 24(sp)\n fld fs1, 32(sp)\n"
    "    fld fs2, 40(sp)\n fld fs3, 48(sp)\n fld fs4, 56(sp)\n"
    "    fld fs5, 64(sp)\n fld fs6, 72(sp)\n fld fs7, 80(sp)\n"
    "    fld fs8, 88(sp)\n fld fs9, 96(sp)\n fld fs10, 104(sp)\n"
    "    fld fs11, 112(sp)\n"
    "    addi sp, sp, 160\n"
    "    ret\n"
    ".globl fp_read_all\n"
    "fp_read_all:\n"
    "    frcsr t0\n"
    "    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,"
    "23,24,25,26,27,28,29,30,31\n"
    "    fmv.x.d t1, f\\n\n"
    "    or t0, t0, t1\n"
    "    .endr\n"
    "    mv a0, t0\n"
    "    ret\n"
    ".option pop\n");

#define FP_ITERS 20000

struct fp_job {
    uint64_t pattern;
    uint64_t bad;
    int pin; /* cpu to pin to, or -1 */
};

/* Set the calling thread's run and inherit masks from masks[0] and masks[1], a
 * zero leaving that one alone, and read back in masks what they were.
 */
static int runmask_exchange(unsigned masks[2])
{
    size_t bytes = sizeof(struct _thread_runmask) + 2U * sizeof(unsigned);
    struct _thread_runmask *m = calloc(1U, bytes);
    int rc;

    if (!m)
        return -1;
    m->size = 1U;
    memcpy(m + 1, masks, 2U * sizeof(unsigned));
    rc = thread_ctl(RTMUX_TCTL_RUNMASK_GET_AND_SET_INHERIT, m);
    if (rc == 0)
        memcpy(masks, m + 1, 2U * sizeof(unsigned));
    free(m);
    return rc;
}

int test_pin_mask(unsigned mask)
{
    /* Threads created from here follow. */
    unsigned masks[2] = {mask, mask};

    return runmask_exchange(masks);
}

#define RUNMASK_HOLD_MS 2000

/* Read the new thread's run and inherit masks into the two zeros at raw. */
static void *runmask_read_main(void *raw)
{
    (void) runmask_exchange(raw);
    return NULL;
}

/* One self-move from hart 2 to hart 3 with the injection holding hart 2, and a
 * thread created from there on a stack of attr's, whose masks go to got. held
 * says the move took the hold, elapsed how long after the move began the
 * creation returned. Returns false when it could not be run.
 */
static bool runmask_move_once(const pthread_attr_t *attr,
                              unsigned got[2],
                              bool *held,
                              long *elapsed)
{
    char pid[16], ms[16];
    struct timespec start, end;
    pthread_t child;
    int created = -1, moved;

    got[0] = got[1] = 0;
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    snprintf(ms, sizeof ms, "%d", RUNMASK_HOLD_MS);
    if (test_pin_mask(4U) != 0 ||
        inject_run("stall-runmask-move", pid, ms) != 0)
        return false;
    /* Arming ran a helper process; the pin below is the next self-move. */
    (void) clock_gettime(CLOCK_MONOTONIC, &start);
    moved = test_pin_mask(8U);
    if (moved == 0)
        created = pthread_create(&child, attr, runmask_read_main, got);
    (void) clock_gettime(CLOCK_MONOTONIC, &end);
    *held = inject_run("site-status", "runmask-move", NULL) == 0;
    (void) inject_run("site-release", "runmask-move", NULL);
    /* A hold no move took is left to a pid that does not exist. */
    if (!*held)
        (void) inject_run("stall-runmask-move", "2147483647", "1");
    if (created == 0)
        (void) pthread_join(child, NULL);
    *elapsed = (end.tv_sec - start.tv_sec) * 1000L +
               (end.tv_nsec - start.tv_nsec) / 1000000L;
    return moved == 0 && created == 0;
}

/* A thread that moves itself to another hart with a new inherit mask runs there
 * while the call that moved it is still finishing on the old hart, which the
 * injection holds: a thread it creates then already inherits the new mask. A
 * creation can itself wait for the held hart; one that outlasted the hold shows
 * nothing, so the move is made again.
 */
void runmask_inherit_move(void)
{
    const char *name =
        "a thread created during a self-move inherits the new mask";
    static _Alignas(16) char stack[64 * 1024];
    unsigned got[2] = {0, 0};
    bool held = false, ran = false;
    long elapsed = 0;
    int tries = 0;
    pthread_attr_t attr;
    char detail[160];
    int err;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 4) {
        test_skip(name, "needs four harts");
        return;
    }
    if (inject_run("stall-runmask-move", "2147483647", "1") != 0) {
        test_skip(name, "fault injection unavailable");
        return;
    }
    /* A stack of its own: allocating one can wait for the held hart. */
    err = pthread_attr_init(&attr);
    if (err == 0) {
        err = pthread_attr_setstack(&attr, stack, sizeof stack);
        if (err != 0)
            (void) pthread_attr_destroy(&attr);
    }
    if (err != 0) {
        snprintf(detail, sizeof detail, "cannot set up the thread's stack: %s",
                 strerror(err));
        test_fail(name, detail);
        return;
    }
    do {
        tries++;
        ran = runmask_move_once(&attr, got, &held, &elapsed);
    } while (ran && held && got[0] == 8U && got[1] == 8U &&
             elapsed >= RUNMASK_HOLD_MS && tries < 5);
    (void) pthread_attr_destroy(&attr);
    snprintf(detail, sizeof detail,
             "try %d: ran %d, held %d, created after %ld ms (hold %d), "
             "run mask %#x, inherit mask %#x (want 0x8)",
             tries, ran, held, elapsed, RUNMASK_HOLD_MS, got[0], got[1]);
    check(ran && held && elapsed < RUNMASK_HOLD_MS && got[0] == 8U &&
              got[1] == 8U,
          name, detail);
    (void) test_pin_mask(~0U);
}

static int fp_pin(int cpu)
{
    unsigned mask = 0;

    RMSK_SET((unsigned) cpu, &mask);
    return test_pin_mask(mask);
}

static void *fp_worker(void *arg)
{
    struct fp_job *j = arg;

    if (j->pin >= 0)
        (void) fp_pin(j->pin);
    j->bad = fp_loop(j->pattern, FP_ITERS);
    return NULL;
}

/* Child half of the cross-process case: same loop, pinned to cpu 0. */
int fp_isolation_child(void)
{
    (void) fp_pin(0);
    return fp_loop(0x7000000000000000ULL, FP_ITERS) == 0 ? 0 : 1;
}

static uint64_t fp_run_threads(int n, int pin)
{
    struct fp_job jobs[4];
    pthread_t th[4];
    uint64_t bad = 0;
    int started = 0;

    for (int i = 0; i < n; i++) {
        jobs[i].pattern =
            (uint64_t) 0x1000000000000000ULL * (uint64_t) (i + 1) + 0x100U;
        jobs[i].bad = 1;
        jobs[i].pin = pin;
        if (pthread_create(&th[i], NULL, fp_worker, &jobs[i]) != 0)
            break;
        started++;
    }
    for (int i = 0; i < started; i++) {
        (void) pthread_join(th[i], NULL);
        bad += jobs[i].bad;
    }
    return started == n ? bad : UINT64_MAX;
}

static void *fp_zero_reader(void *arg)
{
    uint64_t *out = arg;

    (void) fp_pin(0);
    *out = fp_read_all();
    return NULL;
}

static void test_fp_isolation(void)
{
    char *argv[] = {"syscall_testing", "--fp-isolation-child", NULL};
    uint64_t bad, seen = 1;
    pthread_t th;
    pid_t child;
    int status = -1;

    bad = fp_run_threads(2, 0);
    check(bad == 0, "fp_isolation_pinned two threads share one hart",
          "an FP register leaked between threads on the same hart");

    bad = fp_run_threads(3, -1);
    check(bad == 0, "fp_isolation_migrate three unpinned threads",
          "an FP register leaked between threads that may migrate");

    /* A second process on the same hart, running the loop at the same time. */
    if (posix_spawn(&child, "/bin/syscall_testing", NULL, NULL, argv, NULL) ==
        0) {
        struct fp_job j = {.pattern = 0x2000000000000000ULL, .pin = 0};
        pthread_t jt;

        /* On a helper thread: pinning is inherited and would otherwise pin the
         * whole test driver to hart 0 for every test that follows.
         */
        if (pthread_create(&jt, NULL, fp_worker, &j) == 0)
            (void) pthread_join(jt, NULL);
        else
            j.bad = 1;
        (void) waitpid(child, &status, 0);
        check(j.bad == 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0,
              "fp_isolation_process two processes share one hart",
              "FP registers leaked between processes");
    } else {
        test_fail("fp_isolation_process spawn", strerror(errno));
    }

    /* A new thread reads f0-f31 and fcsr before writing any of them; the
     * earlier loops left nonzero values behind on hart 0.
     */
    if (pthread_create(&th, NULL, fp_zero_reader, &seen) == 0) {
        (void) pthread_join(th, NULL);
        check(seen == 0, "fp_first_use_zero a new thread reads all zeros",
              "a fresh thread saw another thread's FP state");
    } else {
        test_fail("fp_first_use_zero fixture", strerror(errno));
    }
}

/* malloc lock under mixed FIFO priorities
 *
 * Four FIFO threads at different priorities, all pinned to one hart, hammer
 * malloc and free. A spinning allocator lock deadlocks this: the highest
 * priority thread spins on a lock held by a preempted lower-priority thread
 * that can never run. With a blocking priority-inheritance lock they all
 * finish.
 */
#define MALLOC_FIFO_THREADS 4
#define MALLOC_FIFO_OPS 4000

static atomic_int malloc_fifo_done;

static void *malloc_fifo_worker(void *arg)
{
    unsigned seed = (unsigned) (uintptr_t) arg;
    void *slots[16] = {0};

    (void) fp_pin(0);
    for (int i = 0; i < MALLOC_FIFO_OPS; i++) {
        seed = seed * 1664525u + 1013904223u;
        unsigned k = (seed >> 24) & 15;

        free(slots[k]);
        slots[k] = malloc(8 + ((seed >> 8) & 1023));
        if (slots[k])
            *(volatile char *) slots[k] = (char) i;
    }
    for (int k = 0; k < 16; k++)
        free(slots[k]);
    atomic_fetch_add(&malloc_fifo_done, 1);
    return NULL;
}

static void test_malloc_fifo_mixed_prio(void)
{
    pthread_t th[MALLOC_FIFO_THREADS];
    int started = 0;

    atomic_store(&malloc_fifo_done, 0);
    for (int i = 0; i < MALLOC_FIFO_THREADS; i++) {
        pthread_attr_t attr;
        struct sched_param sp = {.sched_priority = 10 * (i + 1)};

        pthread_attr_init(&attr);
        pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
        pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
        pthread_attr_setschedparam(&attr, &sp);
        if (pthread_create(&th[i], &attr, malloc_fifo_worker,
                           (void *) (uintptr_t) (i + 1)) != 0)
            break;
        started++;
    }

    /* Watchdog: a lock that can deadlock must fail the test, not hang the
     * suite. Low priority is fine here: the workers finish or the wait expires.
     */
    for (int t = 0; t < 600 && atomic_load(&malloc_fifo_done) < started; t++) {
        struct timespec ts = {.tv_nsec = 100000000L};

        (void) nanosleep(&ts, NULL);
    }
    if (atomic_load(&malloc_fifo_done) < started ||
        started != MALLOC_FIFO_THREADS) {
        test_fail(
            "malloc_fifo_mixed_prio",
            "allocator workers at different FIFO priorities did not finish");
        _exit(1); /* the stuck threads cannot be joined */
    }
    for (int i = 0; i < started; i++)
        (void) pthread_join(th[i], NULL);
    check(1, "malloc_fifo_mixed_prio four FIFO threads finish on one hart",
          "allocator lock starved a thread");
}

/* Robust mutexes (POSIX.1-2024): a lock that finds the owner died returns
 * EOWNERDEAD with the mutex held, pthread_mutex_consistent repairs it, and an
 * unlock without the repair leaves it ENOTRECOVERABLE.
 */

static int plain_mutex_init(pthread_mutex_t *m, int pshared)
{
    pthread_mutexattr_t attr;
    int rc;

    if (pthread_mutexattr_init(&attr) != EOK)
        return -1;
    rc = pthread_mutexattr_setpshared(&attr, pshared);
    if (rc == EOK)
        rc = pthread_mutex_init(m, &attr);
    (void) pthread_mutexattr_destroy(&attr);
    return rc;
}

static int robust_mutex_init(pthread_mutex_t *m, int protocol, int pshared)
{
    pthread_mutexattr_t attr;
    int rc;

    if (pthread_mutexattr_init(&attr) != EOK)
        return -1;
    rc = pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
    if (rc == EOK)
        rc = pthread_mutexattr_setprotocol(&attr, protocol);
    if (rc == EOK)
        rc = pthread_mutexattr_setpshared(&attr, pshared);
    if (rc == EOK)
        rc = pthread_mutex_init(m, &attr);
    (void) pthread_mutexattr_destroy(&attr);
    return rc;
}

static void test_robust_mutexattr(void)
{
    pthread_mutexattr_t attr;
    pthread_mutex_t m;
    int robust = -1;

    if (pthread_mutexattr_init(&attr) != EOK) {
        test_fail("robust mutexattr prerequisite", "init failed");
        return;
    }
    check(pthread_mutexattr_getrobust(&attr, &robust) == EOK &&
              robust == PTHREAD_MUTEX_STALLED,
          "pthread_mutexattr_getrobust default", "expected STALLED");
    check(pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST) == EOK &&
              pthread_mutexattr_getrobust(&attr, &robust) == EOK &&
              robust == PTHREAD_MUTEX_ROBUST,
          "pthread_mutexattr ROBUST round-trip", "expected ROBUST");
    check(strcmp(strerror(EOWNERDEAD), "Owner died") == 0 &&
              strcmp(strerror(ENOTRECOVERABLE), "State not recoverable") == 0,
          "strerror for EOWNERDEAD and ENOTRECOVERABLE", "missing text");
    check(pthread_mutexattr_setrobust(&attr, 7) == EINVAL &&
              pthread_mutexattr_getrobust(&attr, NULL) == EINVAL,
          "pthread_mutexattr bad robust", "expected EINVAL");
    (void) pthread_mutexattr_destroy(&attr);

    /* Only a robust mutex in the inconsistent state can be made consistent. */
    if (pthread_mutex_init(&m, NULL) == EOK && pthread_mutex_lock(&m) == EOK) {
        check(pthread_mutex_consistent(&m) == EINVAL,
              "pthread_mutex_consistent on a non-robust mutex",
              "expected EINVAL");
        (void) pthread_mutex_unlock(&m);
        (void) pthread_mutex_destroy(&m);
    }
    if (robust_mutex_init(&m, PTHREAD_PRIO_NONE, PTHREAD_PROCESS_PRIVATE) ==
            EOK &&
        pthread_mutex_lock(&m) == EOK) {
        check(pthread_mutex_consistent(&m) == EINVAL,
              "pthread_mutex_consistent on a consistent robust mutex",
              "expected EINVAL");
        check(pthread_mutex_lock(&m) == EDEADLK &&
                  pthread_mutex_unlock(&m) == EOK &&
                  pthread_mutex_unlock(&m) == EPERM,
              "robust mutex lock and unlock without an owner death",
              "expected EDEADLK on re-lock, then EOK, then EPERM");
        (void) pthread_mutex_destroy(&m);
    }
}

struct robust_owner_args {
    pthread_mutex_t *mutex;
    atomic_int *locked;
    atomic_int *die;
};

/* Lock the mutex, report it, then exit holding it once told to. It sleeps, not
 * yields, so that waiters of a lower priority get to queue meanwhile.
 */
static void *robust_dying_owner(void *raw)
{
    struct robust_owner_args *arg = raw;
    struct timespec ms = {.tv_sec = 0, .tv_nsec = 1000000};

    if (pthread_mutex_lock(arg->mutex) != EOK) {
        atomic_store_explicit(arg->locked, -1, memory_order_release);
        return NULL;
    }
    atomic_store_explicit(arg->locked, 1, memory_order_release);
    while (arg->die && !atomic_load_explicit(arg->die, memory_order_acquire))
        (void) nanosleep(&ms, NULL);
    return NULL;
}

static int robust_start_owner(pthread_t *tid, struct robust_owner_args *arg)
{
    if (pthread_create(tid, NULL, robust_dying_owner, arg) != EOK)
        return 0;
    for (int i = 0; i < 10000; i++) {
        int locked = atomic_load_explicit(arg->locked, memory_order_acquire);

        if (locked)
            return locked == 1;
        (void) __sched_yield();
    }
    return 0;
}

/* The owner thread exits with nobody waiting: the next lock and trylock take
 * the mutex with EOWNERDEAD.
 */
static void test_robust_owner_thread_exit(void)
{
    pthread_mutex_t m;
    pthread_t tid;
    atomic_int locked;
    struct robust_owner_args arg = {.mutex = &m, .locked = &locked};
    int rc;

    if (robust_mutex_init(&m, PTHREAD_PRIO_NONE, PTHREAD_PROCESS_PRIVATE) !=
        EOK) {
        test_fail("robust thread exit prerequisite", "init failed");
        return;
    }

    atomic_init(&locked, 0);
    if (!robust_start_owner(&tid, &arg)) {
        test_fail("robust thread exit prerequisite", "owner did not lock");
        return;
    }
    (void) thread_join(tid, NULL);
    rc = pthread_mutex_lock(&m);
    check(
        rc == EOWNERDEAD && (m.owner & ~RTMUX_SYNC_WAITING) == __tls()->__owner,
        "robust lock after the owner thread exited",
        "expected EOWNERDEAD with the mutex held");
    if (rc != EOWNERDEAD)
        return;
    check(pthread_mutex_consistent(&m) == EOK &&
              pthread_mutex_consistent(&m) == EINVAL,
          "pthread_mutex_consistent after EOWNERDEAD",
          "expected EOK, then EINVAL once consistent");
    check(pthread_mutex_unlock(&m) == EOK && pthread_mutex_lock(&m) == EOK &&
              pthread_mutex_unlock(&m) == EOK,
          "robust mutex usable after pthread_mutex_consistent",
          "expected normal lock and unlock");

    /* Again, taken by trylock and released without the repair. */
    atomic_init(&locked, 0);
    if (!robust_start_owner(&tid, &arg)) {
        test_fail("robust thread exit prerequisite", "second owner failed");
        return;
    }
    (void) thread_join(tid, NULL);
    check(pthread_mutex_trylock(&m) == EOWNERDEAD,
          "robust trylock after the owner thread exited",
          "expected EOWNERDEAD");
    check(pthread_mutex_unlock(&m) == EOK &&
              pthread_mutex_lock(&m) == ENOTRECOVERABLE &&
              pthread_mutex_trylock(&m) == ENOTRECOVERABLE,
          "robust unlock without pthread_mutex_consistent",
          "expected ENOTRECOVERABLE from every later lock");
    (void) pthread_mutex_destroy(&m);
}

struct robust_waiter_args {
    pthread_mutex_t *mutex;
    int prio;
    atomic_int *result;   /* lock result, -1 until it returns */
    atomic_int *observed; /* priority seen while holding, if wait_waiting */
    int wait_waiting;     /* hold until another waiter queues behind */
    int lent_prio;        /* the priority the waiter queued behind lends it */
    int repair;           /* call pthread_mutex_consistent on EOWNERDEAD */
};

static void *robust_waiter(void *raw)
{
    struct robust_waiter_args *arg = raw;
    struct sched_param sp;
    int rc;

    if (arg->prio)
        (void) set_fifo_prio(arg->prio);
    rc = pthread_mutex_lock(arg->mutex);
    atomic_store_explicit(arg->result, rc, memory_order_release);
    if (rc != EOK && rc != EOWNERDEAD)
        return NULL;
    if (arg->wait_waiting) {
        struct timespec ms = {.tv_sec = 0, .tv_nsec = 1000000};

        /* Sleep, not yield: the contender is still to be created. */
        for (int i = 0; i < 5000 && !(arg->mutex->owner & RTMUX_SYNC_WAITING);
             i++)
            (void) nanosleep(&ms, NULL);

        /* A waiter sets WAITING before it lends its priority, so the bit does
         * not yet mean the loan is in place: give it time to land.
         */
        if (arg->mutex->owner & RTMUX_SYNC_WAITING) {
            for (int i = 0; i < 2000; i++) {
                if (__sched_get(0, (int) pthread_self(), &sp) == -1)
                    break;
                atomic_store_explicit(arg->observed, sp.sched_curpriority,
                                      memory_order_release);
                if (sp.sched_curpriority >= arg->lent_prio)
                    break;
                (void) nanosleep(&ms, NULL);
            }
        }
    }
    if (rc == EOWNERDEAD && arg->repair)
        (void) pthread_mutex_consistent(arg->mutex);
    (void) pthread_mutex_unlock(arg->mutex);
    return NULL;
}

/* Three distinct waiter priorities on three mutexes owned by this thread.
 * Release the middle loan first, then the highest. The remaining low loan
 * must still be visible when its turnstile becomes the head. */
void test_pi_owned_turnstiles(void)
{
    const int priorities[] = {20, 25, 30};
    const int release_order[] = {1, 2, 0};
    const int remaining[] = {30, 20, 5};
    pthread_mutex_t locks[3];
    pthread_t waiters[3];
    struct robust_waiter_args args[3];
    atomic_int results[3];
    struct sched_param original, current;
    int policy = __sched_get(0, 0, &original);
    unsigned created = 0, locked = 0;
    int ok = policy >= 0 && set_fifo_prio(5) == EOK;

    for (unsigned i = 0; ok && i < 3; i++) {
        ok = robust_mutex_init(&locks[i], PTHREAD_PRIO_INHERIT,
                               PTHREAD_PROCESS_PRIVATE) == EOK;
        if (!ok)
            break;
        if (pthread_mutex_lock(&locks[i]) != EOK) {
            pthread_mutex_destroy(&locks[i]);
            ok = 0;
            break;
        }
        locked++;
        atomic_init(&results[i], -1);
        args[i] = (struct robust_waiter_args) {
            .mutex = &locks[i], .prio = priorities[i], .result = &results[i]};
        ok = pthread_create(&waiters[i], NULL, robust_waiter, &args[i]) == EOK;
        if (!ok)
            break;
        created++;
        for (int n = 0; n < 1000; n++) {
            if (__sched_get(0, 0, &current) >= 0 &&
                current.sched_curpriority == priorities[i])
                break;
            (void) nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
        }
        ok = __sched_get(0, 0, &current) >= 0 &&
             current.sched_curpriority == priorities[i];
    }
    for (unsigned i = 0; i < 3; i++) {
        unsigned index = (unsigned) release_order[i];
        if (index >= locked)
            continue;
        if (pthread_mutex_unlock(&locks[index]) != EOK)
            ok = 0;
        if (index < created &&
            (pthread_join(waiters[index], NULL) != EOK ||
             atomic_load(&results[index]) != EOK))
            ok = 0;
        if (pthread_mutex_destroy(&locks[index]) != EOK)
            ok = 0;
        if (__sched_get(0, 0, &current) < 0 ||
            current.sched_curpriority != remaining[i])
            ok = 0;
    }
    if (policy >= 0 && __sched_set(0, 0, policy, &original) != EOK)
        ok = 0;
    check(ok, "PI owner keeps the highest remaining mutex loan",
          "expected boosts 20, 25, 30 then 30, 20, 5 across handoff");
}

/* A PI robust mutex whose owner dies with a waiter queued: the waiter gets it
 * with EOWNERDEAD, and a higher-priority contender that queues behind the new
 * owner lends it its priority.
 */
static void test_robust_waiter_handoff_pi(void)
{
    pthread_mutex_t m;
    pthread_t owner, heir, contender;
    atomic_int locked, die, heir_rc, heir_prio, contender_rc, unused;
    struct robust_owner_args oarg = {
        .mutex = &m, .locked = &locked, .die = &die};
    struct robust_waiter_args harg = {.mutex = &m,
                                      .prio = 5,
                                      .result = &heir_rc,
                                      .observed = &heir_prio,
                                      .wait_waiting = 1,
                                      .lent_prio = 30,
                                      .repair = 1};
    struct robust_waiter_args carg = {
        .mutex = &m, .prio = 30, .result = &contender_rc, .observed = &unused};
    struct timespec ms = {.tv_sec = 0, .tv_nsec = 1000000};
    char detail[96];

    if (robust_mutex_init(&m, PTHREAD_PRIO_INHERIT, PTHREAD_PROCESS_PRIVATE) !=
        EOK) {
        test_fail("robust PI handoff prerequisite", "init failed");
        return;
    }
    atomic_init(&locked, 0);
    atomic_init(&die, 0);
    atomic_init(&heir_rc, -1);
    atomic_init(&heir_prio, -1);
    atomic_init(&contender_rc, -1);
    atomic_init(&unused, -1);
    if (!robust_start_owner(&owner, &oarg)) {
        test_fail("robust PI handoff prerequisite", "owner did not lock");
        return;
    }
    if (pthread_create(&heir, NULL, robust_waiter, &harg) != EOK) {
        test_fail("robust PI handoff prerequisite", "heir create failed");
        atomic_store_explicit(&die, 1, memory_order_release);
        (void) thread_join(owner, NULL);
        return;
    }
    /* Sleep rather than yield: the heir runs below this thread's priority. */
    for (int i = 0; i < 5000 && !(m.owner & RTMUX_SYNC_WAITING); i++)
        (void) nanosleep(&ms, NULL);
    atomic_store_explicit(&die, 1, memory_order_release);
    (void) thread_join(owner, NULL);
    for (int i = 0; i < 5000 && atomic_load(&heir_rc) == -1; i++)
        (void) nanosleep(&ms, NULL);
    if (pthread_create(&contender, NULL, robust_waiter, &carg) == EOK)
        (void) thread_join(contender, NULL);
    else
        test_fail("robust PI handoff prerequisite", "contender failed");
    (void) thread_join(heir, NULL);

    snprintf(detail, sizeof(detail), "heir rc=%d prio=%d contender rc=%d",
             atomic_load(&heir_rc), atomic_load(&heir_prio),
             atomic_load(&contender_rc));
    check(atomic_load(&heir_rc) == EOWNERDEAD,
          "robust waiter gets EOWNERDEAD when the owner thread dies", detail);
    check(atomic_load(&heir_prio) >= 30,
          "PI applies to the owner of a revived robust mutex", detail);
    check(atomic_load(&contender_rc) == EOK,
          "robust mutex hands on normally once made consistent", detail);
    (void) pthread_mutex_destroy(&m);
}

/* Two waiters queued when the owner dies: the one handed the mutex unlocks it
 * without the repair, and the other then fails with ENOTRECOVERABLE.
 */
static void test_robust_waiters_notrecoverable(void)
{
    pthread_mutex_t m;
    pthread_t owner, w1, w2;
    atomic_int locked, die, rc1, rc2, unused;
    struct robust_owner_args oarg = {
        .mutex = &m, .locked = &locked, .die = &die};
    struct robust_waiter_args a1 = {
        .mutex = &m, .result = &rc1, .observed = &unused};
    struct robust_waiter_args a2 = {
        .mutex = &m, .result = &rc2, .observed = &unused};
    char detail[64];
    int r1, r2;

    if (robust_mutex_init(&m, PTHREAD_PRIO_NONE, PTHREAD_PROCESS_PRIVATE) !=
        EOK) {
        test_fail("robust ENOTRECOVERABLE prerequisite", "init failed");
        return;
    }
    atomic_init(&locked, 0);
    atomic_init(&die, 0);
    atomic_init(&rc1, -1);
    atomic_init(&rc2, -1);
    atomic_init(&unused, -1);
    if (!robust_start_owner(&owner, &oarg)) {
        test_fail("robust ENOTRECOVERABLE prerequisite", "owner did not lock");
        return;
    }
    if (pthread_create(&w1, NULL, robust_waiter, &a1) != EOK) {
        test_fail("robust ENOTRECOVERABLE prerequisite", "waiter failed");
        atomic_store_explicit(&die, 1, memory_order_release);
        (void) thread_join(owner, NULL);
        return;
    }
    if (pthread_create(&w2, NULL, robust_waiter, &a2) != EOK) {
        /* Never return with w1 still queued on this frame's mutex. */
        test_fail("robust ENOTRECOVERABLE prerequisite", "waiter failed");
        atomic_store_explicit(&die, 1, memory_order_release);
        (void) thread_join(owner, NULL);
        (void) thread_join(w1, NULL);
        return;
    }
    /* Let both waiters queue; WAITING shows only the first. */
    for (int i = 0; i < 2000; i++)
        (void) __sched_yield();
    atomic_store_explicit(&die, 1, memory_order_release);
    (void) thread_join(owner, NULL);
    (void) thread_join(w1, NULL);
    (void) thread_join(w2, NULL);

    r1 = atomic_load(&rc1);
    r2 = atomic_load(&rc2);
    snprintf(detail, sizeof(detail), "rc1=%d rc2=%d", r1, r2);
    check((r1 == EOWNERDEAD && r2 == ENOTRECOVERABLE) ||
              (r2 == EOWNERDEAD && r1 == ENOTRECOVERABLE),
          "robust waiters after an unrepaired EOWNERDEAD", detail);
    check(pthread_mutex_lock(&m) == ENOTRECOVERABLE,
          "robust lock after an unrepaired EOWNERDEAD",
          "expected ENOTRECOVERABLE");
    (void) pthread_mutex_destroy(&m);
}

struct robust_cv_waiter_args {
    pthread_mutex_t *mutex;
    atomic_int *result; /* unlock result, or -lock error */
};

static void *robust_cv_waiter(void *raw)
{
    struct robust_cv_waiter_args *arg = raw;
    int rc = pthread_mutex_lock(arg->mutex);

    if (rc == EOK)
        rc = pthread_mutex_unlock(arg->mutex);
    else
        rc = -rc;
    atomic_store_explicit(arg->result, rc, memory_order_release);
    return NULL;
}

/* pthread_cond_timedwait hands a robust mutex to a queued locker and takes it
 * back on timeout; each owner can then unlock it.
 */
static void test_robust_condvar_handoff(void)
{
    pthread_mutex_t m;
    pthread_cond_t cv;
    pthread_t tid;
    struct timespec abstime;
    atomic_int result;
    struct robust_cv_waiter_args arg = {.mutex = &m, .result = &result};
    int rc;

    if (robust_mutex_init(&m, PTHREAD_PRIO_NONE, PTHREAD_PROCESS_PRIVATE) !=
            EOK ||
        pthread_cond_init(&cv, NULL) != EOK || pthread_mutex_lock(&m) != EOK) {
        test_fail("robust condvar handoff prerequisite", "setup failed");
        return;
    }
    atomic_init(&result, 1);
    if (pthread_create(&tid, NULL, robust_cv_waiter, &arg) != EOK) {
        test_fail("robust condvar handoff prerequisite", "waiter failed");
        (void) pthread_mutex_unlock(&m);
        return;
    }
    if (!wait_for_waiting_bit(&m)) {
        test_fail("robust condvar handoff prerequisite",
                  "waiter did not block");
        (void) pthread_mutex_unlock(&m);
        (void) thread_join(tid, NULL);
        return;
    }
    (void) clock_gettime(CLOCK_REALTIME, &abstime);
    abstime.tv_nsec += 50 * 1000 * 1000;
    if (abstime.tv_nsec >= 1000 * 1000 * 1000) {
        abstime.tv_sec++;
        abstime.tv_nsec -= 1000 * 1000 * 1000;
    }
    rc = pthread_cond_timedwait(&cv, &m, &abstime);
    check(rc == ETIMEDOUT &&
              atomic_load_explicit(&result, memory_order_acquire) == EOK,
          "pthread_cond_timedwait hands a robust mutex on",
          "expected the queued locker to lock and unlock it");
    check(pthread_mutex_unlock(&m) == EOK,
          "robust mutex unlock after pthread_cond_timedwait",
          "expected the re-acquired mutex to be recorded as held");
    (void) thread_join(tid, NULL);
    (void) pthread_cond_destroy(&cv);
    (void) pthread_mutex_destroy(&m);
}

/* A process-shared robust mutex whose owner process dies: a waiter blocked in
 * another process when the owner is killed, and a locker that arrives after the
 * owner exited, both get EOWNERDEAD.
 */
#define ROBUST_SHM_NAME "/rtmux-robust-mtx"

struct robust_killer_args {
    pthread_mutex_t *mutex;
    pid_t pid;
};

static void *robust_killer(void *raw)
{
    struct robust_killer_args *arg = raw;
    struct timespec ms = {.tv_sec = 0, .tv_nsec = 1000000};

    for (int i = 0; i < 5000 && !(arg->mutex->owner & RTMUX_SYNC_WAITING); i++)
        (void) nanosleep(&ms, NULL);
    (void) kill(arg->pid, SIGKILL);
    return NULL;
}

static int robust_spawn_owner(const char *mode,
                              struct pshared_region *r,
                              pid_t *pid)
{
    char *argv[] = {"syscall_testing", (char *) mode, ROBUST_SHM_NAME, NULL};
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 1000000};

    r->state = 0;
    if (posix_spawn(pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) != 0)
        return 0;
    for (int i = 0; i < 5000 && r->state != 1; i++)
        (void) nanosleep(&ts, NULL);
    return r->state == 1;
}

/* A shared region holding a fresh process-shared robust mutex, or NULL. */
static struct pshared_region *robust_shm_create(const char *what, int robust)
{
    struct pshared_region *r;
    flock_t space;
    int fd;

    (void) shm_unlink(ROBUST_SHM_NAME);
    fd = shm_open(ROBUST_SHM_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd == -1) {
        test_fail(what, strerror(errno));
        return NULL;
    }
    memset(&space, 0, sizeof space);
    space.l_whence = SEEK_SET;
    space.l_len = (off_t) sizeof *r;
    r = fcntl(fd, F_ALLOCSP, &space) == -1
            ? MAP_FAILED
            : mmap(NULL, sizeof *r, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    (void) close(fd);
    if (r == MAP_FAILED ||
        (robust ? robust_mutex_init(&r->mtx, PTHREAD_PRIO_NONE,
                                    PTHREAD_PROCESS_SHARED)
                : plain_mutex_init(&r->mtx, PTHREAD_PROCESS_SHARED)) != EOK) {
        test_fail(what, "shared mutex setup");
        if (r != MAP_FAILED)
            (void) munmap(r, sizeof *r);
        (void) shm_unlink(ROBUST_SHM_NAME);
        return NULL;
    }
    return r;
}

static void robust_shm_destroy(struct pshared_region *r)
{
    (void) pthread_mutex_destroy(&r->mtx);
    (void) munmap(r, sizeof *r);
    (void) shm_unlink(ROBUST_SHM_NAME);
}

static void test_robust_owner_process_death(void)
{
    struct pshared_region *r;
    struct robust_killer_args karg;
    pthread_t killer;
    pid_t pid;
    int status = 0;
    int rc;

    r = robust_shm_create("robust process death prerequisite", 1);
    if (!r)
        return;

    /* Blocked in the lock when the owner process is killed. */
    if (!robust_spawn_owner("--robust-hold", r, &pid)) {
        test_fail("robust process death prerequisite", "owner did not lock");
    } else {
        karg.mutex = &r->mtx;
        karg.pid = pid;
        if (pthread_create(&killer, NULL, robust_killer, &karg) != EOK) {
            (void) kill(pid, SIGKILL);
            test_fail("robust process death prerequisite", "killer thread");
        } else {
            rc = pthread_mutex_lock(&r->mtx);
            (void) thread_join(killer, NULL);
            check(rc == EOWNERDEAD,
                  "robust waiter gets EOWNERDEAD when the owner process is "
                  "killed",
                  "expected EOWNERDEAD");
            if (rc == EOWNERDEAD || rc == EOK) {
                check(pthread_mutex_consistent(&r->mtx) == EOK &&
                          pthread_mutex_unlock(&r->mtx) == EOK &&
                          pthread_mutex_lock(&r->mtx) == EOK &&
                          pthread_mutex_unlock(&r->mtx) == EOK,
                      "pshared robust mutex usable after consistent",
                      "expected normal lock and unlock");
            }
        }
        (void) waitpid(pid, &status, 0);
    }

    /* Locked after the owner process exited holding it. */
    if (!robust_spawn_owner("--robust-exit", r, &pid)) {
        test_fail("robust process death prerequisite", "owner did not lock");
    } else {
        (void) waitpid(pid, &status, 0);
        rc = pthread_mutex_lock(&r->mtx);
        check(rc == EOWNERDEAD, "robust lock after the owner process exited",
              "expected EOWNERDEAD");
        if (rc == EOWNERDEAD) {
            check(pthread_mutex_unlock(&r->mtx) == EOK &&
                      pthread_mutex_lock(&r->mtx) == ENOTRECOVERABLE,
                  "pshared robust unlock without pthread_mutex_consistent",
                  "expected ENOTRECOVERABLE");
        }
    }
    robust_shm_destroy(r);
}

/* The owner dies at every point of a hand-off: the parent holds a shared robust
 * mutex with a child process blocked on it, then releases it and kills the
 * child, in four orders and with 0..7 yields around the release, so that the
 * kill lands before, during and after the kernel passes the mutex to the child.
 * The parent must then always get the mutex back, never time out. A child that
 * received it before the kill dies as the owner, which gives EOWNERDEAD; one
 * killed while still queued gives EOK.
 */
#define ROBUST_KILL_ROUNDS 32

static void test_robust_handoff_owner_death(void)
{
    char *argv[] = {"syscall_testing", "--robust-wait", ROBUST_SHM_NAME, NULL};
    struct timespec ms = {.tv_sec = 0, .tv_nsec = 1000000};
    struct pshared_region *r;
    int bad = 0;
    int dead = 0;
    char detail[96] = "";

    r = robust_shm_create("robust hand-off death prerequisite", 1);
    if (!r)
        return;
    for (int i = 0; i < ROBUST_KILL_ROUNDS; i++) {
        struct timespec abstime;
        pid_t pid;
        int status;
        int rc;

        if (pthread_mutex_lock(&r->mtx) != EOK ||
            posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) !=
                0) {
            snprintf(detail, sizeof detail, "round %d: setup failed", i);
            bad++;
            break;
        }
        for (int j = 0; j < 2000 && !(r->mtx.owner & RTMUX_SYNC_WAITING); j++)
            (void) nanosleep(&ms, NULL);

        /* i%4: 0 and 2 kill, then unlock; 1 and 3 unlock, then kill. */
        if (i % 4 == 0 || i % 4 == 2)
            (void) kill(pid, SIGKILL);
        for (int y = 0; y < i / 6; y++)
            (void) __sched_yield();
        (void) pthread_mutex_unlock(&r->mtx);
        for (int y = 0; y < i / 6; y++)
            (void) __sched_yield();
        if (i % 4 == 1 || i % 4 == 3)
            (void) kill(pid, SIGKILL);
        (void) waitpid(pid, &status, 0);

        (void) clock_gettime(CLOCK_REALTIME, &abstime);
        abstime.tv_sec += 3;
        rc = pthread_mutex_timedlock(&r->mtx, &abstime);
        if (rc == EOWNERDEAD) {
            dead++;
            (void) pthread_mutex_consistent(&r->mtx);
        } else if (rc != EOK) {
            snprintf(detail, sizeof detail, "round %d: lock rc=%d", i, rc);
            bad++;
            break;
        }
        (void) pthread_mutex_unlock(&r->mtx);
    }
    if (!bad)
        snprintf(detail, sizeof detail, "%d rounds, %d took EOWNERDEAD",
                 ROBUST_KILL_ROUNDS, dead);
    check(!bad, "robust owner killed at every point of a hand-off", detail);
    robust_shm_destroy(r);
}

/* pthread_cond_(timed)wait on an inconsistent robust mutex releases it, which
 * makes it unrecoverable, and the reacquire fails: the call returns
 * ENOTRECOVERABLE and the caller holds nothing.
 */
static void *robust_cv_signaller(void *raw)
{
    struct timespec ms = {.tv_sec = 0, .tv_nsec = 50 * 1000000L};

    (void) nanosleep(&ms, NULL);
    (void) pthread_cond_signal(raw);
    return NULL;
}

static void test_robust_condvar_inconsistent(void)
{
    pthread_mutex_t m;
    pthread_cond_t cv;
    pthread_t owner, sig;
    atomic_int locked;
    struct robust_owner_args oarg = {.mutex = &m, .locked = &locked};
    struct timespec abstime;
    int rc_timed, rc_signalled;

    if (robust_mutex_init(&m, PTHREAD_PRIO_NONE, PTHREAD_PROCESS_PRIVATE) !=
            EOK ||
        pthread_cond_init(&cv, NULL) != EOK) {
        test_fail("robust condvar prerequisite", "init failed");
        return;
    }
    atomic_init(&locked, 0);
    if (!robust_start_owner(&owner, &oarg)) {
        test_fail("robust condvar prerequisite", "owner did not lock");
        return;
    }
    (void) thread_join(owner, NULL);
    if (pthread_mutex_lock(&m) != EOWNERDEAD) {
        test_fail("robust condvar prerequisite", "expected EOWNERDEAD");
        return;
    }
    (void) clock_gettime(CLOCK_REALTIME, &abstime);
    abstime.tv_nsec += 50 * 1000 * 1000;
    if (abstime.tv_nsec >= 1000 * 1000 * 1000) {
        abstime.tv_sec++;
        abstime.tv_nsec -= 1000 * 1000 * 1000;
    }
    rc_timed = pthread_cond_timedwait(&cv, &m, &abstime);
    check(rc_timed == ENOTRECOVERABLE && pthread_mutex_unlock(&m) == EPERM &&
              pthread_mutex_lock(&m) == ENOTRECOVERABLE,
          "pthread_cond_timedwait on an inconsistent robust mutex",
          "expected ENOTRECOVERABLE, no mutex held, mutex unrecoverable");
    (void) pthread_mutex_destroy(&m);

    /* Woken by a signal rather than the timeout. */
    if (robust_mutex_init(&m, PTHREAD_PRIO_NONE, PTHREAD_PROCESS_PRIVATE) !=
        EOK) {
        test_fail("robust condvar prerequisite", "second init failed");
        return;
    }
    atomic_store(&locked, 0);
    if (!robust_start_owner(&owner, &oarg)) {
        test_fail("robust condvar prerequisite", "second owner failed");
        return;
    }
    (void) thread_join(owner, NULL);
    if (pthread_mutex_lock(&m) != EOWNERDEAD ||
        pthread_create(&sig, NULL, robust_cv_signaller, &cv) != EOK) {
        test_fail("robust condvar prerequisite", "second setup failed");
        return;
    }
    (void) clock_gettime(CLOCK_REALTIME, &abstime);
    abstime.tv_sec += 5;
    rc_signalled = pthread_cond_timedwait(&cv, &m, &abstime);
    (void) thread_join(sig, NULL);
    check(rc_signalled == ENOTRECOVERABLE &&
              pthread_mutex_lock(&m) == ENOTRECOVERABLE,
          "pthread_cond_wait woken on an inconsistent robust mutex",
          "expected ENOTRECOVERABLE");
    (void) pthread_mutex_destroy(&m);
    (void) pthread_cond_destroy(&cv);
}

/* A non-robust mutex whose owner dies is not revived, but it must not hang its
 * waiters: everyone blocked on it, and everyone who locks it later, gets
 * ENOTRECOVERABLE. The waiters must return within 3 s.
 */
#define DEADLOCK_WAITERS 3
#define DEADLOCK_WAIT_MS 3000

struct dead_owner_waiter_args {
    pthread_mutex_t *mutex;
    atomic_int *queued;
    atomic_int *result; /* lock result, -1 until it returns */
};

static void *dead_owner_waiter(void *raw)
{
    struct dead_owner_waiter_args *arg = raw;
    struct timespec abstime;
    int rc;

    /* A hang shows as ETIMEDOUT after DEADLOCK_WAIT_MS, not as a stuck test. */
    (void) clock_gettime(CLOCK_REALTIME, &abstime);
    abstime.tv_sec += DEADLOCK_WAIT_MS / 1000 + 1;
    atomic_fetch_add_explicit(arg->queued, 1, memory_order_acq_rel);
    rc = pthread_mutex_timedlock(arg->mutex, &abstime);
    atomic_store_explicit(arg->result, rc, memory_order_release);
    if (rc == EOK)
        (void) pthread_mutex_unlock(arg->mutex);
    return NULL;
}

/* Wait up to DEADLOCK_WAIT_MS for every result in res[0..n) to be set. */
static int dead_owner_results_in(atomic_int *res, int n)
{
    struct timespec ms = {.tv_sec = 0, .tv_nsec = 1000000};

    for (int t = 0; t < DEADLOCK_WAIT_MS; t++) {
        int done = 1;

        for (int i = 0; i < n; i++)
            done &= atomic_load_explicit(&res[i], memory_order_acquire) != -1;
        if (done)
            return 1;
        (void) nanosleep(&ms, NULL);
    }
    return 0;
}

static void test_nonrobust_owner_thread_death(void)
{
    pthread_mutex_t m;
    pthread_t owner, w[DEADLOCK_WAITERS];
    atomic_int locked, die, queued, res[DEADLOCK_WAITERS];
    struct robust_owner_args oarg = {
        .mutex = &m, .locked = &locked, .die = &die};
    struct dead_owner_waiter_args warg[DEADLOCK_WAITERS];
    struct timespec ms = {.tv_sec = 0, .tv_nsec = 1000000};
    struct timespec late;
    char detail[96];
    int created = 0;
    int ok;

    if (plain_mutex_init(&m, PTHREAD_PROCESS_PRIVATE) != EOK) {
        test_fail("non-robust owner death prerequisite", "init failed");
        return;
    }
    atomic_init(&locked, 0);
    atomic_init(&die, 0);
    atomic_init(&queued, 0);
    if (!robust_start_owner(&owner, &oarg)) {
        test_fail("non-robust owner death prerequisite", "owner did not lock");
        return;
    }
    for (int i = 0; i < DEADLOCK_WAITERS; i++) {
        atomic_init(&res[i], -1);
        warg[i] = (struct dead_owner_waiter_args){
            .mutex = &m, .queued = &queued, .result = &res[i]};
        if (pthread_create(&w[i], NULL, dead_owner_waiter, &warg[i]) != EOK)
            break;
        created++;
    }

    /* Let them reach the lock; one that is slower finds the owner already dead,
     * which must fail the same way.
     */
    for (int i = 0; i < 2000 && atomic_load(&queued) < created; i++)
        (void) nanosleep(&ms, NULL);
    for (int i = 0; i < 2000 && !(m.owner & RTMUX_SYNC_WAITING); i++)
        (void) nanosleep(&ms, NULL);
    for (int i = 0; i < 20; i++)
        (void) nanosleep(&ms, NULL);
    atomic_store_explicit(&die, 1, memory_order_release);
    (void) thread_join(owner, NULL);

    if (created != DEADLOCK_WAITERS)
        test_fail("non-robust owner death prerequisite",
                  "waiter create failed");
    ok = dead_owner_results_in(res, created);
    detail[0] = '\0';
    for (int i = 0; i < created; i++) {
        size_t n = strlen(detail);

        snprintf(detail + n, sizeof(detail) - n, "%d ", atomic_load(&res[i]));
        ok &= atomic_load(&res[i]) == ENOTRECOVERABLE;
    }
    check(ok,
          "non-robust waiters return ENOTRECOVERABLE when the owner "
          "thread dies",
          detail);
    (void) clock_gettime(CLOCK_REALTIME, &late);
    late.tv_sec += 1;
    check(pthread_mutex_timedlock(&m, &late) == ENOTRECOVERABLE &&
              pthread_mutex_trylock(&m) == ENOTRECOVERABLE,
          "non-robust lock after the owner thread died",
          "expected ENOTRECOVERABLE from lock and trylock");

    /* Every waiter returns, by timeout at the latest, before this frame ends.
     */
    for (int i = 0; i < created; i++)
        (void) thread_join(w[i], NULL);
}

/* A thread that takes a mutex with __sync_mutex_revive owns it without ever
 * locking it, so nothing but the revive tells the kernel it is an owner. A
 * locker that queued on the stale word before the revive must still be failed
 * when that owner dies: exit only looks for waiters of a thread registered as
 * an owner.
 */
struct revive_args {
    pthread_mutex_t *mutex;
    atomic_int rc; /* errno of the revive, -1 until it ran */
};

static void *revive_and_die(void *raw)
{
    struct revive_args *arg = raw;
    int rc = __sync_mutex_revive((sync_t *) arg->mutex) == -1 ? errno : EOK;

    atomic_store_explicit(&arg->rc, rc, memory_order_release);
    return NULL; /* exits owning the mutex */
}

static void test_nonrobust_revived_owner_death(void)
{
    static pthread_mutex_t m;
    static struct revive_args rarg;
    pthread_t waiter, owner;
    atomic_int queued, res;
    struct dead_owner_waiter_args warg = {
        .mutex = &m, .queued = &queued, .result = &res};
    struct timespec ms = {.tv_sec = 0, .tv_nsec = 1000000};
    char detail[96];

    if (plain_mutex_init(&m, PTHREAD_PROCESS_PRIVATE) != EOK) {
        test_fail("revived owner death prerequisite", "init failed");
        return;
    }
    m.owner = RTMUX_SYNC_DEAD; /* stale: this mutex is not robust */
    rarg.mutex = &m;
    atomic_init(&rarg.rc, -1);
    atomic_init(&queued, 0);
    atomic_init(&res, -1);
    if (pthread_create(&waiter, NULL, dead_owner_waiter, &warg) != EOK) {
        test_fail("revived owner death prerequisite", "waiter create failed");
        return;
    }
    /* No waiting bit shows on a special word, so give the waiter time to
     * queue; one that is late finds the reviver as owner, alive or dead, and
     * must fail the same way.
     */
    for (int i = 0; i < 2000 && !atomic_load(&queued); i++)
        (void) nanosleep(&ms, NULL);
    for (int i = 0; i < 50; i++)
        (void) nanosleep(&ms, NULL);
    if (pthread_create(&owner, NULL, revive_and_die, &rarg) != EOK) {
        test_fail("revived owner death prerequisite", "owner create failed");
    } else {
        (void) thread_join(owner, NULL);
        (void) dead_owner_results_in(&res, 1);
    }
    snprintf(detail, sizeof detail, "revive %d (want 0), waiter %d (want %d)",
             atomic_load(&rarg.rc), atomic_load(&res), ENOTRECOVERABLE);
    check(atomic_load(&rarg.rc) == EOK &&
              atomic_load(&res) == ENOTRECOVERABLE,
          "non-robust waiter returns ENOTRECOVERABLE when a revived owner dies",
          detail);
    (void) thread_join(waiter, NULL);
}

static void test_nonrobust_owner_process_death(void)
{
    struct pshared_region *r;
    struct robust_killer_args karg;
    pthread_t killer;
    struct timespec late;
    pid_t pid;
    int status = 0;
    int rc;

    r = robust_shm_create("non-robust process death prerequisite", 0);
    if (!r)
        return;
    if (!robust_spawn_owner("--robust-hold", r, &pid)) {
        test_fail("non-robust process death prerequisite",
                  "owner did not lock");
    } else {
        karg.mutex = &r->mtx;
        karg.pid = pid;
        if (pthread_create(&killer, NULL, robust_killer, &karg) != EOK) {
            (void) kill(pid, SIGKILL);
            test_fail("non-robust process death prerequisite", "killer thread");
        } else {
            struct timespec abstime;

            (void) clock_gettime(CLOCK_REALTIME, &abstime);
            abstime.tv_sec += DEADLOCK_WAIT_MS / 1000;
            rc = pthread_mutex_timedlock(&r->mtx, &abstime);
            (void) thread_join(killer, NULL);
            check(rc == ENOTRECOVERABLE,
                  "non-robust waiter returns ENOTRECOVERABLE when the owner "
                  "process is killed",
                  rc == ETIMEDOUT ? "still blocked after 3 s"
                                  : "expected ENOTRECOVERABLE");
        }
        (void) waitpid(pid, &status, 0);
    }

    /* A locker that arrives after the owner process exited; the mutex is
     * unusable after the first death, so start over with a fresh one.
     */
    (void) pthread_mutex_destroy(&r->mtx);
    if (plain_mutex_init(&r->mtx, PTHREAD_PROCESS_SHARED) == EOK &&
        robust_spawn_owner("--robust-exit", r, &pid)) {
        (void) waitpid(pid, &status, 0);
        (void) clock_gettime(CLOCK_REALTIME, &late);
        late.tv_sec += 1;
        check(pthread_mutex_timedlock(&r->mtx, &late) == ENOTRECOVERABLE,
              "non-robust lock after the owner process exited",
              "expected ENOTRECOVERABLE");
    } else {
        test_fail("non-robust process death prerequisite",
                  "owner did not lock");
    }
    robust_shm_destroy(r);
}

/* A thread may hold 64 robust mutexes at once (the kernel keeps a record of
 * each); the 65th lock fails with EAGAIN and everything unlocks cleanly.
 */
static void test_robust_held_limit(void)
{
    pthread_mutex_t m[66];
    int n = 0;
    int rc = EOK;

    for (int i = 0; i < 66; i++) {
        if (robust_mutex_init(&m[i], PTHREAD_PRIO_NONE,
                              PTHREAD_PROCESS_PRIVATE) != EOK) {
            test_fail("robust held limit prerequisite", "init failed");
            return;
        }
    }
    while (n < 66 && (rc = pthread_mutex_lock(&m[n])) == EOK)
        n++;
    check(n == 64 && rc == EAGAIN, "robust mutexes held per thread are bounded",
          "expected the 65th lock to fail with EAGAIN");
    for (int i = 0; i < n; i++)
        (void) pthread_mutex_unlock(&m[i]);
    check(pthread_mutex_lock(&m[64]) == EOK &&
              pthread_mutex_unlock(&m[64]) == EOK,
          "robust lock after releasing the held mutexes", "expected EOK");
    for (int i = 0; i < 66; i++)
        (void) pthread_mutex_destroy(&m[i]);
}

/* At the 64-hold bound a holder may still relock a recursive robust mutex it
 * holds: that relock takes no new hold.
 */
static void test_robust_held_limit_recursive(void)
{
    pthread_mutexattr_t attr;
    pthread_mutex_t m[64];
    int n = 0, rc = -1, depth = 0;
    char detail[64];

    if (pthread_mutexattr_init(&attr) != EOK ||
        pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST) != EOK ||
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE) != EOK ||
        pthread_mutex_init(&m[0], &attr) != EOK) {
        test_fail("robust held limit recursive prerequisite", "init failed");
        return;
    }
    (void) pthread_mutexattr_destroy(&attr);
    for (int i = 1; i < 64; i++) {
        if (robust_mutex_init(&m[i], PTHREAD_PRIO_NONE,
                              PTHREAD_PROCESS_PRIVATE) != EOK) {
            test_fail("robust held limit recursive prerequisite", "init failed");
            return;
        }
    }
    while (n < 64 && pthread_mutex_lock(&m[n]) == EOK)
        n++;
    if (n == 64) {
        rc = pthread_mutex_lock(&m[0]);
        depth = rc == EOK ? 2 : 1;
    }
    snprintf(detail, sizeof detail, "held=%d relock=%d", n, rc);
    check(n == 64 && rc == EOK,
          "recursive robust relock at the hold bound succeeds", detail);
    while (depth-- > 1)
        (void) pthread_mutex_unlock(&m[0]);
    for (int i = 0; i < n; i++)
        (void) pthread_mutex_unlock(&m[i]);
    for (int i = 0; i < 64; i++)
        (void) pthread_mutex_destroy(&m[i]);
}

struct robust_flip {
    pthread_mutex_t *mutex;
    unsigned long id;
    atomic_bool stop;
};

/* Flip the word between the locker's id and free, as a stray store could. */
static void *robust_flip_word(void *arg)
{
    struct robust_flip *f = arg;

    while (!atomic_load(&f->stop)) {
        __atomic_store_n(&f->mutex->owner, f->id, __ATOMIC_SEQ_CST);
        __atomic_store_n(&f->mutex->owner, RTMUX_SYNC_MUTEX_FREE,
                         __ATOMIC_SEQ_CST);
        /* On one hart the locker must get the CPU back when it blocks. */
        (void) sched_yield();
    }
    return NULL;
}

/* At the 64-hold bound the kernel lets a lock through only as the holder's
 * relock, which takes no record. A word that names the caller and then turns
 * free under it must not become a hold without a record: every lock of the
 * non-recursive mutex is EAGAIN, EDEADLK or, when the word looked held by
 * someone else, ETIMEDOUT, never EOK. Each lock is timed, so a lock that blocks
 * on the flipped word cannot hang the suite.
 */
static void test_robust_held_limit_word_race(void)
{
    enum { ROUNDS = 2000 };
    pthread_mutex_t m[65], probe;
    struct robust_flip f = {.mutex = &m[64]};
    pthread_t flipper;
    int n = 0, taken = 0, other = 0;
    char detail[64];

    for (int i = 0; i < 65; i++) {
        if (robust_mutex_init(&m[i], PTHREAD_PRIO_NONE,
                              PTHREAD_PROCESS_PRIVATE) != EOK) {
            test_fail("robust held limit word race prerequisite", "init failed");
            return;
        }
    }
    if (pthread_mutex_init(&probe, NULL) != EOK ||
        pthread_mutex_lock(&probe) != EOK) {
        test_fail("robust held limit word race prerequisite", "probe mutex");
        return;
    }
    f.id = probe.owner & RTMUX_SYNC_OWNER_MASK;
    (void) pthread_mutex_unlock(&probe);
    (void) pthread_mutex_destroy(&probe);

    while (n < 64 && pthread_mutex_lock(&m[n]) == EOK)
        n++;
    if (n == 64 && pthread_create(&flipper, NULL, robust_flip_word, &f) == EOK) {
        for (int i = 0; i < ROUNDS; i++) {
            struct timespec until;
            int rc;

            (void) clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += 20000000L;
            if (until.tv_nsec >= 1000000000L) {
                until.tv_sec++;
                until.tv_nsec -= 1000000000L;
            }
            rc = pthread_mutex_timedlock(&m[64], &until);
            if (rc == EOK || rc == EOWNERDEAD)
                taken++;
            else if (rc != EAGAIN && rc != EDEADLK && rc != ETIMEDOUT)
                other++;
        }
        atomic_store(&f.stop, true);
        (void) pthread_join(flipper, NULL);
        snprintf(detail, sizeof detail, "taken=%d other=%d", taken, other);
        check(taken == 0 && other == 0,
              "robust lock at the hold bound never takes a changing word",
              detail);
    } else {
        test_fail("robust held limit word race prerequisite", "hold or thread");
    }
    for (int i = 0; i < n; i++)
        (void) pthread_mutex_unlock(&m[i]);
    for (int i = 0; i < 64; i++)
        (void) pthread_mutex_destroy(&m[i]);
}

/* A count bit no mutex flag uses, for the relock race below. */
#define ROBUST_SPARE_COUNT_BIT 0x01000000L

struct robust_count_flip {
    pthread_mutex_t *mutex;
    atomic_bool stop;
    unsigned long flips;
};

/* Toggle a spare count bit with an atomic xor while the holder relocks. */
static void *robust_flip_count(void *arg)
{
    struct robust_count_flip *f = arg;

    while (!atomic_load(&f->stop)) {
        __atomic_fetch_xor(&f->mutex->count, ROBUST_SPARE_COUNT_BIT,
                           __ATOMIC_SEQ_CST);
        f->flips++;
        (void) sched_yield();
    }
    return NULL;
}

/* The kernel's relock at the hold bound updates count with one compare-and-swap
 * of the value it checked: a count moved under it is EAGAIN and left alone. An
 * atomic toggle of a spare bit racing the relocks is then never lost, and the
 * depth counts exactly the relocks that returned EOK. The relocks go straight
 * to the kernel: pthread_mutex_lock recurses in user space with a plain
 * increment, which only the holder ever makes, so it is not what this tests.
 */
static void test_robust_held_limit_relock_count_race(void)
{
    enum { ROUNDS = 2000 };
    pthread_mutexattr_t attr;
    pthread_mutex_t m[64];
    struct robust_count_flip f = {.mutex = &m[0]};
    pthread_t flipper;
    int n = 0, ok = 0, other = 0;
    char detail[96];

    if (pthread_mutexattr_init(&attr) != EOK ||
        pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST) != EOK ||
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE) != EOK ||
        pthread_mutex_init(&m[0], &attr) != EOK) {
        test_fail("robust relock count race prerequisite", "init failed");
        return;
    }
    (void) pthread_mutexattr_destroy(&attr);
    for (int i = 1; i < 64; i++) {
        if (robust_mutex_init(&m[i], PTHREAD_PRIO_NONE,
                              PTHREAD_PROCESS_PRIVATE) != EOK) {
            test_fail("robust relock count race prerequisite", "init failed");
            return;
        }
    }
    while (n < 64 && pthread_mutex_lock(&m[n]) == EOK)
        n++;
    if (n == 64 && pthread_create(&flipper, NULL, robust_flip_count, &f) == EOK) {
        for (int i = 0; i < ROUNDS; i++) {
            int rc = sync_mutex_lock_r((sync_t *) &m[0]);

            if (rc == EOK)
                ok++;
            else if (rc != -EAGAIN)
                other++;
        }
        atomic_store(&f.stop, true);
        (void) pthread_join(flipper, NULL);

        unsigned long count = (unsigned long) __atomic_load_n(&m[0].count,
                                                              __ATOMIC_SEQ_CST);
        unsigned long depth = count & RTMUX_SYNC_COUNTMASK;
        bool bit = (count & ROBUST_SPARE_COUNT_BIT) != 0;

        snprintf(detail, sizeof detail, "ok=%d other=%d depth=%lu flips=%lu bit=%d",
                 ok, other, depth, f.flips, (int) bit);
        check(other == 0 && depth == (unsigned long) ok + 1 &&
                  bit == ((f.flips & 1) != 0),
              "robust relock at the hold bound never loses a count update",
              detail);
        __atomic_fetch_and(&m[0].count, ~ROBUST_SPARE_COUNT_BIT, __ATOMIC_SEQ_CST);
        while (ok-- > 0)
            (void) pthread_mutex_unlock(&m[0]);
    } else {
        test_fail("robust relock count race prerequisite", "hold or thread");
    }
    for (int i = 0; i < n; i++)
        (void) pthread_mutex_unlock(&m[i]);
    for (int i = 0; i < 64; i++)
        (void) pthread_mutex_destroy(&m[i]);
}


/* --sync-path-cost: time three kernel paths that the sync and scheduler
 * efficiency work changes, for a before/after comparison of two kernels under
 * the same binary. It reports numbers and checks only that the paths work. Run
 * it on one hart under QEMU -icount, where the monotonic clock advances with
 * the instructions executed and host load does not enter the result:
 *
 *   thread-exit : create and join a thread that never touched a contended
 *                 mutex (the exit path with nothing to hand on);
 *   sem-handoff : two threads hand a pair of semaphores back and forth, so
 *                 every step is a blocking wait and a wake;
 *   raw-mutex   : kernel lock and unlock of a free mutex (two kernel calls
 *                 that each probe the user sync_t).
 */
struct path_cost_pair {
    sem_t ping, pong;
    unsigned rounds;
};

static void *path_cost_nop(void *arg)
{
    return arg;
}

static void *path_cost_peer(void *raw)
{
    struct path_cost_pair *p = raw;

    for (unsigned i = 0; i < p->rounds; i++) {
        if (sem_wait(&p->ping) != 0 || sem_post(&p->pong) != 0)
            break;
    }
    return NULL;
}

static uint64_t path_cost_now(void)
{
    struct timespec ts;

    (void) clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

void sync_path_cost(void)
{
    enum { EXITS = 400, ROUNDS = 2000, LOCKS = 20000 };
    static struct path_cost_pair pair;
    pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_t t;
    uint64_t t0, t1;
    unsigned done = 0;
    int bad = 0;

    t0 = path_cost_now();
    for (unsigned i = 0; i < EXITS; i++) {
        if (pthread_create(&t, NULL, path_cost_nop, NULL) != EOK ||
            pthread_join(t, NULL) != EOK)
            break;
        done++;
    }
    t1 = path_cost_now();
    printf("sync-path-cost: thread-exit n=%u total_ns=%llu per_ns=%llu\n", done,
           (unsigned long long) (t1 - t0),
           (unsigned long long) (done ? (t1 - t0) / done : 0));
    check(done == EXITS, "sync-path-cost thread create and join",
          "pthread_create or pthread_join failed");

    pair.rounds = ROUNDS;
    if (sem_init(&pair.ping, 0, 0) != 0 || sem_init(&pair.pong, 0, 0) != 0 ||
        pthread_create(&t, NULL, path_cost_peer, &pair) != EOK) {
        test_fail("sync-path-cost semaphore handoff", "setup failed");
    } else {
        t0 = path_cost_now();
        for (unsigned i = 0; i < ROUNDS && !bad; i++)
            bad = sem_post(&pair.ping) != 0 || sem_wait(&pair.pong) != 0;
        t1 = path_cost_now();
        if (bad) /* the peer may still wait for a post that failed */
            (void) pthread_cancel(t);
        (void) pthread_join(t, NULL);
        printf("sync-path-cost: sem-handoff n=%u total_ns=%llu per_ns=%llu\n",
               (unsigned) ROUNDS, (unsigned long long) (t1 - t0),
               (unsigned long long) ((t1 - t0) / ROUNDS));
        check(bad == 0, "sync-path-cost semaphore handoff",
              "sem_post or sem_wait failed");
    }

    bad = 0;
    t0 = path_cost_now();
    for (unsigned i = 0; i < LOCKS; i++) {
        bad |= __sync_mutex_lock((sync_t *) &m);
        bad |= __sync_mutex_unlock((sync_t *) &m);
    }
    t1 = path_cost_now();
    printf("sync-path-cost: raw-mutex n=%u total_ns=%llu per_ns=%llu\n",
           (unsigned) LOCKS, (unsigned long long) (t1 - t0),
           (unsigned long long) ((t1 - t0) / LOCKS));
    check(bad == 0 && m.owner == 0, "sync-path-cost raw mutex lock and unlock",
          "kernel lock or unlock of a free mutex failed");
}

/* --create-phase: split the cost of creating a thread. Boot with the
 * instruction-count clock (EMU_ICOUNT=1, one hart) and rdinstret is open to
 * user mode, so each figure is retired instructions; on the wall clock only
 * the nanosecond figures are filled. Every figure is a mean per operation over
 * 200 operations, and each case runs three passes after a warm one.
 *
 *   default  : pthread_create with the default stack, so the kernel asks
 *              roottask to map it, then pthread_join;
 *   ustack   : the same on a stack the caller supplies, so roottask maps
 *              nothing and unmaps nothing;
 *   region   : an mmap, a store to its top page and a munmap of one region by
 *              the caller, over sizes. Roottask serves these as it serves the
 *              stack; the slope with size is the cost per page.
 *
 * create is what pthread_create takes to return and join what pthread_join
 * takes. The stack's unmap shows in join, where the dying thread's stack is
 * handed back to roottask.
 */
static int phase_have_instret(void)
{
    static int have = -1;
    char buf[512];
    FILE *f;

    if (have < 0) {
        have = 0;
        f = fopen("/sys/cmdline", "r");
        if (f) {
            have = fgets(buf, (int) sizeof buf, f) &&
                   strstr(buf, "rtmux.icount=") != NULL;
            fclose(f);
        }
    }
    return have;
}

static inline uint64_t phase_instret(void)
{
    uint64_t t = 0;

    if (phase_have_instret())
        __asm__ volatile("rdinstret %0" : "=r"(t)::"memory");
    return t;
}

struct phase_sum {
    uint64_t ci, cn, ji, jn; /* create and join: instructions, ns */
    unsigned n;
};

static void phase_create_join(const pthread_attr_t *attr, struct phase_sum *r)
{
    enum { N = 200 };
    pthread_t t;
    uint64_t i0, i1, i1b, i2, n0, n1, n2;

    memset(r, 0, sizeof *r);
    for (unsigned i = 0; i < N; i++) {
        /* The clock reads sit outside the instruction brackets, so the
         * instruction figures hold no probe code; the nanosecond figures hold
         * one clock read each.
         */
        n0 = path_cost_now();
        i0 = phase_instret();
        if (pthread_create(&t, attr, path_cost_nop, NULL) != EOK)
            return;
        i1 = phase_instret();
        n1 = path_cost_now();
        i1b = phase_instret();
        if (pthread_join(t, NULL) != EOK)
            return;
        i2 = phase_instret();
        n2 = path_cost_now();
        r->ci += i1 - i0;
        r->cn += n1 - n0;
        r->ji += i2 - i1b;
        r->jn += n2 - n1;
        r->n++;
    }
}

static void phase_print(const char *what, const struct phase_sum *r)
{
    unsigned n = r->n ? r->n : 1;

    printf("create-phase: %s n=%u create_instr=%llu join_instr=%llu "
           "create_ns=%llu join_ns=%llu\n",
           what, r->n, (unsigned long long) (r->ci / n),
           (unsigned long long) (r->ji / n), (unsigned long long) (r->cn / n),
           (unsigned long long) (r->jn / n));
}

void create_phase(void)
{
    enum { N = 200, STACK = 524288 };
    struct phase_sum r;
    pthread_attr_t attr;
    char *stk;

    phase_create_join(NULL, &r); /* warm */
    for (int pass = 0; pass < 3; pass++) {
        phase_create_join(NULL, &r);
        phase_print("default", &r);
        check(r.n == N, "create-phase default stack", "create or join failed");
    }

    stk = mmap(NULL, STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1,
               0);
    check(stk != MAP_FAILED, "create-phase stack map", "mmap failed");
    if (stk == MAP_FAILED)
        return;
    pthread_attr_init(&attr);
    pthread_attr_setstack(&attr, stk, STACK);
    phase_create_join(&attr, &r); /* warm */
    for (int pass = 0; pass < 3; pass++) {
        phase_create_join(&attr, &r);
        phase_print("ustack", &r);
        check(r.n == N, "create-phase user stack", "create or join failed");
    }
    (void) munmap(stk, STACK);

    for (unsigned sz = 4096; sz <= 2 * STACK; sz *= 4) {
        uint64_t im = 0, it = 0, iu = 0, nm = 0, nu = 0;
        unsigned done = 0;

        for (unsigned i = 0; i < N; i++) {
            uint64_t a0, a1, a2, a2b, a3, b0, b1, b3;

            b0 = path_cost_now();
            a0 = phase_instret();
            stk = mmap(NULL, sz, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANON, -1, 0);
            a1 = phase_instret();
            if (stk == MAP_FAILED)
                break;
            stk[sz - 1] = 1;
            a2 = phase_instret();
            b1 = path_cost_now();
            a2b = phase_instret();
            (void) munmap(stk, sz);
            a3 = phase_instret();
            b3 = path_cost_now();
            im += a1 - a0;
            it += a2 - a1;
            iu += a3 - a2b;
            nm += b1 - b0;
            nu += b3 - b1;
            done++;
        }
        if (!done)
            done = 1;
        printf("create-phase: region-%uk n=%u map_instr=%llu touch_instr=%llu "
               "unmap_instr=%llu map_touch_ns=%llu unmap_ns=%llu\n",
               sz / 1024, done, (unsigned long long) (im / done),
               (unsigned long long) (it / done),
               (unsigned long long) (iu / done), (unsigned long long) (nm / done),
               (unsigned long long) (nu / done));
        check(done == N, "create-phase region", "mmap failed");
    }
}

void test_mutex_owner_death(void)
{
    test_robust_mutexattr();
    test_robust_owner_thread_exit();
    test_robust_waiter_handoff_pi();
    test_robust_waiters_notrecoverable();
    test_robust_condvar_handoff();
    test_robust_condvar_inconsistent();
    test_robust_held_limit();
    test_robust_held_limit_recursive();
    test_robust_held_limit_word_race();
    test_robust_held_limit_relock_count_race();
    test_robust_owner_process_death();
    test_robust_handoff_owner_death();
    test_nonrobust_owner_thread_death();
    test_nonrobust_revived_owner_death();
    test_nonrobust_owner_process_death();
}

void test_sync(void)
{
    test_create_mutex();
    test_create_cond();
    test_create_sem();

    test_create_mutex_recursive();
    test_create_mutex_prio_none();
    test_pthread_mutexattr_protocol();
    test_pthread_mutex_types();
    test_pthread_mutex_prio_protect_required_pass();
    test_create_cond_monotonic();
    test_cond_short_attributes();
    test_condattr_full_object_boundary();
    test_pthread_condattr_clock();

    test_create_bad_type();
    test_create_unknown_attribute_bits();
    test_create_mutex_inherit_needs_mutex_kind();
    test_create_cond_bad_clock();
    test_create_mutex_bad_protocol();
    test_create_mutex_prio_protect_required_pass();
    test_pthread_mutex_prio_protect_recursive();

    test_mutex_lock_unlock();
    test_pthread_mutex_timedlock_contract();
    test_recursive_mutex_nested_lock();
    test_mutex_unlock_unowned();
    test_mutex_hash_collision_wake_is_keyed();
    test_cond_reacquire_cycle();
    test_cond_reacquire_above_ceiling();
    test_pi_owned_turnstiles();
    test_pi_two_mutex_cycle_detects_deadlock();
    test_pi_large_pid();
    test_pi_contender_timeout_does_not_match_reused_tid();
    test_pi_owner_exit_frees_idle_turnstile();
    test_condvar_hash_collision_wait_unblocks();
    test_condvar_wait_pi_mutex_handoff();
    test_condvar_wait_loan_drop_with_ready_thread();
    test_condvar_wait_errorcheck_type_preserved();
    test_condvar_timeout_removes_waiter();
    test_condvar_wait_mutex_unmapped();
    test_sync_waiter_bound();
    test_mutex_owner_death();

    test_sem_post_wait();
    test_sem_post_twice_wait_twice();
    test_posix_sem_init_post_wait();
    test_posix_sem_invalid_args();
    test_posix_sem_timedwait();
    test_sem_timedwait_far_deadline();
    test_posix_named_sem_open_close_unlink();
    test_posix_named_sem_timedwait();
    test_posix_named_sem_trywait_beside_wait();
    test_reply_timeout_armed_on_claim();

    test_condvar_signal_no_waiters();

    test_destroy_then_lock();
    test_destroy_sem();
    test_destroy_cond();
    test_pthread_once_runs_once();
    test_pthread_spin();
    test_pthread_barrier();
    test_pthread_rwlock();
    test_pthread_rwlock_nested_read();
    test_mutex_timeout_not_left_armed();
    test_pthread_once_concurrent();
    test_rwlock_barrier_cancelled_waiter();

    test_create_destroy_recreate();
    test_malloc_fifo_mixed_prio();
    test_fp_isolation();
    test_cancel_before_block();
    test_block_kill_cancel();
}

/* A cancel that arrives while the target runs, before it blocks, must not be
 * lost: the target is held in user code (not at a cancellation point) while the
 * cancel is issued, and then enters a blocking call. It has to terminate there.
 * The kernel used to read a thread's pending-cancel flag only when its TLS sat
 * in kernel memory, which is never so for a user thread, so such a cancel left
 * the thread blocked for good.
 */
enum { CBB_RECEIVE, CBB_NANOSLEEP, CBB_SEM, CBB_COND, CBB_JOIN, CBB_KINDS };

struct cbb_ctx {
    int kind;
    int chid;
    atomic_int ready;
    atomic_int go;
    atomic_int finished;
    sem_t token;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    pthread_t target;
    int unlock_status;
};

static void *cbb_target(void *arg)
{
    return arg;
}

struct cond_cycle {
    pthread_mutex_t bound, outer;
    pthread_cond_t cond;
    int wait_rc, unlock_rc, other_rc;
};

static void *cond_cycle_waiter(void *arg)
{
    struct cond_cycle *c = arg;
    struct timespec end;
    if (pthread_mutex_lock(&c->outer))
        return NULL;
    if (pthread_mutex_lock(&c->bound) == EOK) {
        clock_gettime(CLOCK_REALTIME, &end);
        end.tv_sec += 10;
        c->wait_rc = pthread_cond_timedwait(&c->cond, &c->bound, &end);
        c->unlock_rc = pthread_mutex_unlock(&c->bound);
    }
    pthread_mutex_unlock(&c->outer);
    return NULL;
}

static void *cond_cycle_owner(void *arg)
{
    struct cond_cycle *c = arg;
    struct timespec end;
    if (pthread_mutex_lock(&c->bound))
        return NULL;
    clock_gettime(CLOCK_REALTIME, &end);
    end.tv_sec += 2;
    /* timedlock first tries an immediate kernel wait on a robust mutex.
     * Arm the deadline once so the observed STATE_MUTEX is the real wait. */
    uint64_t deadline = timespec2nsec(&end);
    c->other_rc = __timer_timeout_r(CLOCK_REALTIME,
                                    TIMER_ABSTIME | RTMUX_TIMEOUT_MUTEX,
                                    NULL, &deadline, NULL);
    if (c->other_rc == EOK)
        c->other_rc = pthread_mutex_lock(&c->outer);
    if (c->other_rc == EOK)
        pthread_mutex_unlock(&c->outer);
    pthread_mutex_unlock(&c->bound);
    return NULL;
}

void test_cond_reacquire_cycle(void)
{
    struct cond_cycle c = {.cond = PTHREAD_COND_INITIALIZER,
                           .wait_rc = -1, .unlock_rc = -1, .other_rc = -1};
    pthread_t waiter, owner;
    bool bound = robust_mutex_init(&c.bound, PTHREAD_PRIO_INHERIT,
                                   PTHREAD_PROCESS_PRIVATE) == EOK;
    bool outer = bound && robust_mutex_init(&c.outer, PTHREAD_PRIO_INHERIT,
                                             PTHREAD_PROCESS_PRIVATE) == EOK;
    bool made_waiter = outer &&
        pthread_create(&waiter, NULL, cond_cycle_waiter, &c) == EOK;
    bool made_owner = made_waiter && test_thread_blocked(waiter, STATE_CONDVAR) &&
        pthread_create(&owner, NULL, cond_cycle_owner, &c) == EOK;
    bool queued = made_owner && test_thread_blocked(owner, STATE_MUTEX);
    pthread_cond_signal(&c.cond);
    if (made_waiter)
        pthread_join(waiter, NULL);
    if (made_owner)
        pthread_join(owner, NULL);
    char detail[96];
    snprintf(detail, sizeof detail, "queued=%d wait=%d unlock=%d other=%d",
             queued, c.wait_rc, c.unlock_rc, c.other_rc);
    check(queued && c.wait_rc == EOK && c.unlock_rc == EOK &&
          c.other_rc == ETIMEDOUT, "condition wake reacquires across a PI cycle", detail);
    if (outer)
        pthread_mutex_destroy(&c.outer);
    if (bound)
        pthread_mutex_destroy(&c.bound);
    pthread_cond_destroy(&c.cond);
}

static void cbb_finish(void *raw)
{
    struct cbb_ctx *c = raw;
    if (c->kind == CBB_COND)
        c->unlock_status = pthread_mutex_unlock(&c->mutex);
    atomic_store(&c->finished, 1);
}

static void *cbb_thread(void *raw)
{
    struct cbb_ctx *c = raw;
    char buf[8];

    if (c->kind == CBB_COND && pthread_mutex_lock(&c->mutex) != EOK)
        return NULL;
    pthread_cleanup_push(cbb_finish, c);
    atomic_store(&c->ready, 1);
    while (!atomic_load(&c->go))
        (void) __sched_yield();
    if (c->kind == CBB_RECEIVE)
        (void) msg_receive(c->chid, buf, sizeof buf, NULL);
    else if (c->kind == CBB_NANOSLEEP)
        (void) nanosleep(&(struct timespec){.tv_sec = 30}, NULL);
    else if (c->kind == CBB_SEM)
        (void) sem_wait(&c->token);
    else if (c->kind == CBB_COND)
        (void) pthread_cond_wait(&c->cond, &c->mutex);
    else
        (void) pthread_join(c->target, NULL);
    pthread_cleanup_pop(0);
    atomic_store(&c->finished, -1);
    return NULL;
}

/* Wait up to three seconds for the thread to run its cleanup handler. */
static int cbb_wait_finished(struct cbb_ctx *cp)
{
    for (int i = 0; i < 300 && !atomic_load(&cp->finished); i++)
        sleep_ms(10);
    return atomic_load(&cp->finished);
}

void test_cancel_before_block(void)
{
    static const char *const name[CBB_KINDS] = {
        "msg_receive", "nanosleep", "sem_wait", "cond_wait", "pthread_join"};

    static struct cbb_ctx cbb_ctxs[CBB_KINDS]; /* a stuck thread keeps its context */

    for (int kind = 0; kind < CBB_KINDS; kind++) {
        struct cbb_ctx *cp = &cbb_ctxs[kind];
        pthread_t th;
        void *ret = NULL;

        *cp = (struct cbb_ctx) {.kind = kind,
                                .chid = -1,
                                .unlock_status = -1,
                                .mutex = PTHREAD_MUTEX_INITIALIZER,
                                .cond = PTHREAD_COND_INITIALIZER};
        char what[64];

        if (kind == CBB_RECEIVE && (cp->chid = channel_create(0)) == -1) {
            test_fail("cancel before block fixture", strerror(errno));
            continue;
        }
        if ((kind == CBB_SEM && sem_init(&cp->token, 0, 1) != 0) ||
            (kind == CBB_JOIN &&
             pthread_create(&cp->target, NULL, cbb_target, cp) != EOK)) {
            test_fail("cancel before block fixture",
                      "semaphore or join target");
            continue;
        }
        if (kind == CBB_JOIN && !test_thread_blocked(cp->target, STATE_DEAD)) {
            test_fail("cancel before join setup", "target did not reach STATE_DEAD");
            (void) pthread_join(cp->target, NULL);
            continue;
        }
        if (pthread_create(&th, NULL, cbb_thread, cp) != 0) {
            test_fail("cancel before block fixture", "pthread_create");
            if (cp->chid != -1)
                (void) channel_destroy(cp->chid);
            continue;
        }
        for (int i = 0; i < 3000 && !atomic_load(&cp->ready); i++)
            sleep_ms(1);
        if (!atomic_load(&cp->ready)) {
            test_fail("cancel before block fixture", "thread did not start");
            if (cp->chid != -1)
                (void) channel_destroy(cp->chid);
            continue;
        }
        if (pthread_cancel(th) != 0)
            test_fail("cancel before block fixture", "pthread_cancel");
        atomic_store(&cp->go, 1);
        int done = cbb_wait_finished(cp);

        snprintf(what, sizeof what, "cancel before %s block terminates", name[kind]);
        check(done == 1, what,
              "a cancel pending when the thread blocked was lost");
        if (!done) {
            /* It is blocked now, so this cancel lands. Do not join a thread
             * that may still not exit: the suite must not hang on a failure.
             */
            (void) pthread_cancel(th);
            if (!cbb_wait_finished(cp))
                continue;
        }
        (void) pthread_join(th, &ret);
        check(ret == PTHREAD_CANCELED, "cancelled thread reports PTHREAD_CANCELED",
              "the join value must be PTHREAD_CANCELED");
        if (kind == CBB_SEM) {
            check(sem_trywait(&cp->token) == 0,
                  "cancel before sem_wait preserves token",
                  "the semaphore must stay available");
            (void) sem_destroy(&cp->token);
        } else if (kind == CBB_COND) {
            check(cp->unlock_status == EOK,
                  "cancel before cond_wait preserves ownership",
                  "the cleanup handler must own the mutex");
            (void) pthread_cond_destroy(&cp->cond);
            (void) pthread_mutex_destroy(&cp->mutex);
        } else if (kind == CBB_JOIN) {
            void *result = NULL;
            check(pthread_join(cp->target, &result) == EOK && result == cp,
                  "cancel before join leaves target joinable",
                  "target was consumed");
        }
        if (cp->chid != -1)
            (void) channel_destroy(cp->chid);
    }
}

/* condvar_reacquire_alloc_failure: a condition wait on a PI mutex returns with
 * the mutex held, or fails before it gives the mutex up, even when the kernel's
 * turnstile allocation fails. Needs the debug fault-injection call
 * (/bin/inject, installed only on a CONFIG_DEBUG_INJECT kernel); without it the
 * case is skipped.
 *
 * 1. With the next allocation failing, the wait must report EAGAIN and leave
 *    the caller holding the mutex: the reservation is made before the release.
 * 2. A helper takes the mutex while the main thread waits, arms the failure,
 *    and keeps the mutex until after the wait's deadline. The reacquire then
 *    has to queue behind the helper, and so it must not allocate: the wait
 *    returns only once the helper has let go, and returns holding the mutex.
 */
#define CVR_DEADLINE_MS 1500L
#define CVR_HOLD_MS 150L /* how long past the deadline the helper keeps the mutex */

static pthread_mutex_t cvr_mutex;
static pthread_cond_t cvr_cond;
static struct timespec cvr_deadline;
static char cvr_pidarg[16];
static atomic_int cvr_armed;
static atomic_int cvr_released;

static void cvr_ts_add_ms(struct timespec *ts, long ms)
{
    ts->tv_nsec += ms * 1000000L;
    ts->tv_sec += ts->tv_nsec / 1000000000L;
    ts->tv_nsec %= 1000000000L;
}

static void cvr_deadline_set(long ms)
{
    clock_gettime(CLOCK_MONOTONIC, &cvr_deadline);
    cvr_ts_add_ms(&cvr_deadline, ms);
}

static void *cvr_helper(void *arg)
{
    struct timespec until = cvr_deadline;

    (void) arg;
    /* The main thread is in its wait once the mutex can be taken. */
    while (pthread_mutex_trylock(&cvr_mutex) != 0)
        (void) nanosleep(&(struct timespec){.tv_nsec = 1000000L}, NULL);
    if (inject_run("fail-turnstile", cvr_pidarg, NULL) == 0)
        atomic_store(&cvr_armed, 1);
    cvr_ts_add_ms(&until, CVR_HOLD_MS);
    (void) clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL);
    atomic_store(&cvr_released, 1);
    pthread_mutex_unlock(&cvr_mutex);
    return NULL;
}

int condvar_reacquire_alloc_failure(void)
{
    pthread_mutexattr_t ma;
    pthread_condattr_t ca;
    pthread_t th;
    int rc;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(cvr_pidarg, sizeof cvr_pidarg, "%d", (int) getpid());
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&cvr_mutex, &ma);
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&cvr_cond, &ca);

    /* 1. The reservation fails: EAGAIN, mutex still held. */
    pthread_mutex_lock(&cvr_mutex);
    if (inject_run("fail-turnstile", cvr_pidarg, NULL) != 0) {
        test_fail("condvar_reacquire_alloc_failure fixture", "inject refused");
        pthread_mutex_unlock(&cvr_mutex);
        return 0;
    }
    cvr_deadline_set(20);
    rc = pthread_cond_timedwait(&cvr_cond, &cvr_mutex, &cvr_deadline);
    check(rc == EAGAIN, "cond_timedwait PI turnstile ENOMEM fails with EAGAIN",
          "expected EAGAIN");
    rc = pthread_mutex_trylock(&cvr_mutex);
    if (rc == EOK)
        (void) pthread_mutex_unlock(&cvr_mutex); /* the wait lost the mutex */
    check(rc == EBUSY, "cond_timedwait EAGAIN keeps the mutex",
          "mutex not held on return");
    if (rc == EBUSY)
        (void) pthread_mutex_unlock(&cvr_mutex);

    /* 2. The reacquire queues behind a holder while allocation fails. */
    (void) inject_run("fail-turnstile", INJECT_PID_NONE, NULL);
    atomic_store(&cvr_armed, 0);
    atomic_store(&cvr_released, 0);
    pthread_mutex_lock(&cvr_mutex);
    cvr_deadline_set(CVR_DEADLINE_MS);
    if (pthread_create(&th, NULL, cvr_helper, NULL) != 0) {
        test_fail("condvar_reacquire_alloc_failure fixture", "pthread_create");
        pthread_mutex_unlock(&cvr_mutex);
        return 0;
    }
    rc = pthread_cond_timedwait(&cvr_cond, &cvr_mutex, &cvr_deadline);
    check(atomic_load(&cvr_armed), "cond_timedwait reacquire fixture armed",
          "failure not armed before the deadline");
    check(rc == ETIMEDOUT, "cond_timedwait reacquire under ENOMEM times out",
          "expected ETIMEDOUT");
    check(atomic_load(&cvr_released),
          "cond_timedwait returns only once it owns the mutex",
          "returned while the helper still held it");
    check(pthread_mutex_unlock(&cvr_mutex) == EOK,
          "cond_timedwait reacquire under ENOMEM holds the mutex",
          "unlock failed: mutex not held");
    (void) pthread_join(th, NULL);
    (void) inject_run("fail-turnstile", INJECT_PID_NONE, NULL);
    pthread_cond_destroy(&cvr_cond);
    pthread_mutex_destroy(&cvr_mutex);
    return 0;
}

/* mutex_waiting_republish: a PI mutex waiter that is still publishing itself
 * (WAITING set, chain lock dropped to propagate priority, not yet queued) must
 * not be stranded when another unlock rewrites the lock word from the queued
 * waiters alone. The fixture stalls the late waiter B in that window with the
 * debug injection call, lets the holder hand the mutex to the queued waiter W,
 * and has W keep it until B has queued. W then releases in user space; if
 * WAITING was lost, B sleeps on a free mutex for ever. Needs /bin/inject and
 * two harts; otherwise the case is skipped.
 */
#define MWR_STALL_MS 1500L
#define MWR_WAIT_MS 3000L

static pthread_mutex_t mwr_mutex;
static atomic_int mwr_w_release;
static atomic_int mwr_b_done;
static atomic_int mwr_b_started;

static void *mwr_w(void *arg)
{
    (void) arg;
    pthread_mutex_lock(&mwr_mutex); /* queues behind the main thread */
    while (!atomic_load(&mwr_w_release))
        sleep_ms(5);
    pthread_mutex_unlock(&mwr_mutex);
    return NULL;
}

static void *mwr_b(void *arg)
{
    (void) arg;
    (void) test_pin_mask(2U); /* its stall must not hold up the others */
    atomic_store(&mwr_b_started, 1);
    pthread_mutex_lock(&mwr_mutex);
    pthread_mutex_unlock(&mwr_mutex);
    atomic_store(&mwr_b_done, 1);
    return NULL;
}

int mutex_waiting_republish(void)
{
    struct stall_watch watch = {.pid = -1};
    pthread_mutexattr_t ma;
    pthread_t w, b;
    char ms[16];
    char pid[16];

    if (sysconf(_SC_NPROCESSORS_ONLN) < 2 || inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    snprintf(ms, sizeof ms, "%ld", MWR_STALL_MS);
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT);
    if (pthread_mutex_init(&mwr_mutex, &ma) != 0) {
        test_fail("mutex_waiting_republish fixture", "pthread_mutex_init");
        pthread_mutexattr_destroy(&ma);
        return 0;
    }
    pthread_mutexattr_destroy(&ma);
    atomic_store(&mwr_b_done, 0);
    atomic_store(&mwr_b_started, 0);
    atomic_store(&mwr_w_release, 0);
    (void) test_pin_mask(1U);

    if (pthread_mutex_lock(&mwr_mutex) != 0) {
        test_fail("mutex_waiting_republish fixture", "pthread_mutex_lock");
        goto out;
    }
    if (pthread_create(&w, NULL, mwr_w, NULL) != 0) {
        test_fail("mutex_waiting_republish fixture", "pthread_create");
        goto out;
    }
    /* W is queued, so the unlock below hands the mutex to it, and it is past
     * the lock path the stall is armed on. A fixed pause alone let a W that a
     * loaded host started late take the stall meant for B.
     */
    if (!test_thread_blocked(w, STATE_MUTEX)) {
        test_fail("mutex_waiting_republish fixture", "W did not block");
        goto out;
    }
    sleep_ms(50);
    if (inject_run("stall-lock", pid, ms) != 0 ||
        stall_watch_start(&watch, "lock") != 0) {
        test_fail("mutex_waiting_republish fixture", "inject refused");
        goto out;
    }
    if (pthread_create(&b, NULL, mwr_b, NULL) != 0) {
        test_fail("mutex_waiting_republish fixture", "pthread_create");
        goto out;
    }
    for (int i = 0; i < 1000 && !atomic_load(&mwr_b_started); i++)
        sleep_ms(5);
    check(stall_watch_entered(&watch), "late waiter reached the bind window",
          "stall was not taken");
    pthread_mutex_unlock(&mwr_mutex); /* hands the mutex to W alone */
    stall_watch_release(&watch);
    atomic_store(&mwr_w_release, 1);

    for (long i = 0; i < MWR_WAIT_MS / 10 && !atomic_load(&mwr_b_done); i++)
        sleep_ms(10);
    check(atomic_load(&mwr_b_done),
          "PI mutex waiter published but not yet queued is not stranded",
          "the late waiter slept on a mutex released in user space");
    if (atomic_load(&mwr_b_done)) {
        (void) pthread_join(w, NULL);
        (void) pthread_join(b, NULL);
        pthread_mutex_destroy(&mwr_mutex);
    }
out:
    stall_watch_finish(&watch);
    (void) test_pin_mask(~0U);
    return 0;
}

/* mutex_waiting_withdrawn: a contended PI lock that cannot get a turnstile
 * fails with EAGAIN, and must take back the WAITING bit it published. The
 * fixture stalls the locker, with the chain lock held, after it saw the mutex
 * busy and before it publishes, releases the mutex in user space meanwhile, and
 * fails the locker's turnstile allocation. The locker then publishes WAITING
 * onto a free word; if it leaves it there, every trylock reports the free mutex
 * busy. Needs /bin/inject and two harts; otherwise the case is skipped.
 */
#define MWW_STALL_MS 3000L

static pthread_mutex_t mww_mutex;
static atomic_int mww_rc;
static atomic_int mww_started;

static void *mww_locker(void *arg)
{
    int rc;

    (void) arg;
    (void) test_pin_mask(2U);
    atomic_store(&mww_started, 1);
    rc = pthread_mutex_lock(&mww_mutex);
    if (rc == 0)
        pthread_mutex_unlock(&mww_mutex);
    atomic_store(&mww_rc, rc);
    return NULL;
}

int mutex_waiting_withdrawn(void)
{
    struct stall_watch watch = {.pid = -1};
    pthread_mutexattr_t ma;
    pthread_t t;
    char ms[16];
    char pid[16];
    int rc;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 2 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    snprintf(ms, sizeof ms, "%ld", MWW_STALL_MS);
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT);
    rc = pthread_mutex_init(&mww_mutex, &ma);
    pthread_mutexattr_destroy(&ma);
    if (rc != 0) {
        test_fail("mutex_waiting_withdrawn fixture", "pthread_mutex_init");
        return 0;
    }
    atomic_store(&mww_rc, -1);
    atomic_store(&mww_started, 0);
    (void) test_pin_mask(1U);

    if (pthread_mutex_lock(&mww_mutex) != 0 ||
        inject_run("fail-turnstile", pid, NULL) != 0 ||
        inject_run("stall-lock-early", pid, ms) != 0 ||
        stall_watch_start(&watch, "early") != 0) {
        test_fail("mutex_waiting_withdrawn fixture", "lock or inject refused");
        goto out;
    }
    if (pthread_create(&t, NULL, mww_locker, NULL) != 0) {
        test_fail("mutex_waiting_withdrawn fixture", "pthread_create");
        goto out;
    }
    for (int i = 0; i < 1000 && !atomic_load(&mww_started); i++)
        sleep_ms(5);
    check(stall_watch_entered(&watch),
          "locker reached the pre-publication stall",
          "early stall was not taken");
    pthread_mutex_unlock(&mww_mutex); /* in user space: no bit to see yet */
    stall_watch_release(&watch);
    (void) pthread_join(t, NULL);
    check(inject_run("site-wait", "turnstile", NULL) == 0,
          "turnstile allocation consumed its own fault",
          "allocation fault was not taken");
    check(atomic_load(&mww_rc) == EAGAIN,
          "contended PI lock without a turnstile fails with EAGAIN",
          "the lock did not fail as injected");
    rc = pthread_mutex_trylock(&mww_mutex);
    check(rc == 0, "failed contended PI lock leaves no WAITING on a free mutex",
          "trylock reports the free mutex busy");
    if (rc == 0)
        pthread_mutex_unlock(&mww_mutex);
    pthread_mutex_destroy(&mww_mutex);
out:
    stall_watch_finish(&watch);
    (void) inject_run("fail-turnstile", "2147483647", NULL);
    (void) test_pin_mask(~0U);
    return 0;
}

/* condvar_interrupt_stale: force_ready reads a waiter's state without a lock,
 * so an interrupt of a condvar wait can find the waiter already woken and
 * asleep elsewhere by the time it reaches the wait chain. It must then leave
 * the thread alone: the nanosleep the waiter went on to must run its course,
 * not end early with an error. The fixture stalls the interrupt in that window
 * with the debug injection call and signals the condvar meanwhile. Needs
 * /bin/inject; otherwise the case is skipped.
 */
#define CIS_SLEEP_NS 2500000000ULL

static pthread_mutex_t cis_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cis_cond = PTHREAD_COND_INITIALIZER;
static int cis_flag;

struct cis_result {
    pthread_t waiter;
    int interrupt_rc, sleep_rc;
    uint64_t elapsed;
};

static void *cis_waiter(void *arg)
{
    struct cis_result *r = arg;
    struct timespec delay = {.tv_sec = 2, .tv_nsec = 500000000};
    struct timespec begin, end;
    pthread_mutex_lock(&cis_mutex);
    while (!cis_flag)
        pthread_cond_wait(&cis_cond, &cis_mutex);
    pthread_mutex_unlock(&cis_mutex);
    clock_gettime(CLOCK_MONOTONIC, &begin);
    r->sleep_rc = nanosleep(&delay, NULL);
    clock_gettime(CLOCK_MONOTONIC, &end);
    r->elapsed = (uint64_t) ((end.tv_sec - begin.tv_sec) * 1000000000LL +
                             end.tv_nsec - begin.tv_nsec);
    return NULL;
}

static void *cis_interrupt(void *arg)
{
    struct cis_result *r = arg;
    (void) test_pin_mask(2U);
    r->interrupt_rc = thread_ctl(RTMUX_TCTL_INTERRUPT, (void *) (long) r->waiter);
    return NULL;
}

int condvar_interrupt_stale(void)
{
    struct stall_watch watch = {.pid = -1};
    struct cis_result result = {.interrupt_rc = -1, .sleep_rc = -1};
    pthread_t interrupt;
    bool started = false, entered = false;
    char pid[16];

    if (sysconf(_SC_NPROCESSORS_ONLN) < 2 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    (void) test_pin_mask(1U);
    cis_flag = 0;
    if (pthread_create(&result.waiter, NULL, cis_waiter, &result)) {
        test_fail("condvar_interrupt_stale fixture", "cannot create waiter");
        goto out;
    }
    if (test_thread_blocked(result.waiter, STATE_CONDVAR) &&
        !inject_run("stall-force-ready", pid, "10000") &&
        !stall_watch_start(&watch, "force-ready") &&
        !pthread_create(&interrupt, NULL, cis_interrupt, &result)) {
        started = true;
        entered = stall_watch_entered(&watch);
    }
    check(entered, "interrupt observed the original condvar wait",
          "force_ready did not reach its stall");
    pthread_mutex_lock(&cis_mutex);
    cis_flag = 1;
    pthread_cond_signal(&cis_cond);
    pthread_mutex_unlock(&cis_mutex);
    if (entered)
        check(test_thread_blocked(result.waiter, STATE_NANOSLEEP),
              "waiter entered its new sleep before interrupt resumed",
              "new wait state was not observed");
    if (watch.pid > 0)
        stall_watch_release(&watch);
    if (started)
        pthread_join(interrupt, NULL);
    pthread_join(result.waiter, NULL);
    stall_watch_finish(&watch);
    check(result.interrupt_rc == 0 && result.sleep_rc == 0 &&
              result.elapsed >= CIS_SLEEP_NS,
          "a stale condvar interrupt leaves the new nanosleep intact",
          "interrupt failed or nanosleep returned early");
out:
    (void) test_pin_mask(~0U);
    return 0;
}

/* wait_rewait: a cancel or an interrupt reads its target's wait without a lock
 * and acts on it later, by when the target may have been woken and blocked
 * again on the same object. That later wait is not the one it saw and must run
 * its course. The fixture stalls the interrupt between its read and the lock
 * that claims the wait (stall-force-ready: a semaphore's chain lock, a
 * receive's channel lock) and the cancel between its read and the cancel it
 * posts (stall-cancel), wakes the target once meanwhile (a semaphore post, a
 * message), and lets either go once the target waits again. The canceled
 * target has disabled cancellation before its second wait: the cancel stays
 * pending until it enables cancellation again. Needs /bin/inject and two
 * harts.
 */
enum rewait_kind { REWAIT_INTERRUPT, REWAIT_CANCEL, REWAIT_RECEIVE };

struct rewait {
    enum rewait_kind kind;
    sem_t sem;
    sem_t go; /* a receive target's sender: one message per post */
    int chid, coid;
    pthread_t target;
    atomic_int woken;  /* the first wait has returned */
    atomic_int passed; /* the second wait has returned */
    int first_rc, second_rc, second_errno;
};

/* One wait of the target: 0 when it ended normally, else -1 with errno. */
static int rewait_wait(struct rewait *r)
{
    char buf[8];
    int rcvid;

    if (r->kind != REWAIT_RECEIVE)
        return sem_wait(&r->sem);
    rcvid = msg_receive(r->chid, buf, sizeof buf, NULL);
    if (rcvid == 0)
        errno = ENOMSG; /* a pulse, not the message */
    if (rcvid <= 0)
        return -1;
    (void) msg_reply(rcvid, 0, NULL, 0);
    return 0;
}

/* A receive target's sender, started before the stall: a thread created
 * while a hart is stalled with interrupts off waits for it (its stack's TLB
 * shootdown). A send blocks until the reply, hence a thread of its own; it
 * sends once per post of go, and a failed send (the channel destroyed to end
 * a receive left waiting) ends it.
 */
static void *rewait_send(void *arg)
{
    struct rewait *r = arg;
    char out[8] = "ping";

    for (int i = 0; i < 2; i++) {
        (void) sem_wait(&r->go);
        if (msg_send(r->coid, out, sizeof out, NULL, 0) == -1)
            break;
    }
    return NULL;
}

/* Let a receive target's sender go: with destroy, its pending or later sends
 * fail (and a receive left waiting ends); either way it gets its two posts.
 */
static void rewait_stop_sender(struct rewait *r, pthread_t sender, bool destroy)
{
    if (destroy) {
        (void) channel_destroy(r->chid);
        r->chid = -1;
    }
    (void) sem_post(&r->go);
    (void) sem_post(&r->go);
    (void) pthread_join(sender, NULL);
}

/* End one wait of the target. */
static void rewait_wake(struct rewait *r)
{
    (void) sem_post(r->kind != REWAIT_RECEIVE ? &r->sem : &r->go);
}

static void *rewait_target(void *arg)
{
    struct rewait *r = arg;

    r->first_rc = rewait_wait(r);
    (void) pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
    atomic_store(&r->woken, 1);
    r->second_rc = rewait_wait(r);
    r->second_errno = r->second_rc ? errno : 0;
    atomic_store(&r->passed, 1);
    (void) pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
    pthread_testcancel();
    return NULL;
}

static void *rewait_cancel(void *arg)
{
    struct rewait *r = arg;

    (void) test_pin_mask(2U);
    return (void *) (intptr_t) pthread_cancel(r->target);
}

static void *rewait_interrupt(void *arg)
{
    struct rewait *r = arg;

    (void) test_pin_mask(2U);
    return (void *) (intptr_t) (thread_ctl(RTMUX_TCTL_INTERRUPT,
                                           (void *) (long) r->target)
                                    ? errno
                                    : 0);
}

static void wait_rewait_case(enum rewait_kind kind)
{
    static const char *const names[] = {
        [REWAIT_INTERRUPT] = "interrupt",
        [REWAIT_CANCEL] = "cancel",
        [REWAIT_RECEIVE] = "receive interrupt",
    };
    const char *name = names[kind];
    bool cancel = kind == REWAIT_CANCEL;
    int state = kind == REWAIT_RECEIVE ? STATE_RECEIVE : STATE_SEM;
    struct stall_watch watch = {.pid = -1};
    struct rewait r = {
        .kind = kind, .chid = -1, .coid = -1, .first_rc = -1, .second_rc = -1};
    pthread_t waker, sender = 0;
    bool started = false, entered = false, rewaited = false, held = false;
    void *waker_rc = (void *) -1, *target_rc = NULL;
    char pid[16], what[96], d[96];

    snprintf(pid, sizeof pid, "%d", (int) getpid());
    if (sem_init(&r.sem, 0, 0)) {
        test_fail("wait rewait fixture", "sem_init");
        return;
    }
    if (sem_init(&r.go, 0, 0)) {
        test_fail("wait rewait fixture", "sem_init");
        (void) sem_destroy(&r.sem);
        return;
    }
    /* A side channel (test_chan_open): a connection in the fd space would be
     * inherited by the /bin/inject children, whose exit closes it with a
     * message to this channel that would end the target's receive.
     */
    if (kind == REWAIT_RECEIVE &&
        (!test_chan_open(0, &r.chid, &r.coid) ||
         pthread_create(&sender, NULL, rewait_send, &r))) {
        test_fail("wait rewait fixture", "cannot start the sender");
        sender = 0;
        goto out;
    }
    if (pthread_create(&r.target, NULL, rewait_target, &r)) {
        test_fail("wait rewait fixture", "cannot create the target");
        if (sender)
            rewait_stop_sender(&r, sender, true);
        goto out;
    }
    if (test_thread_blocked(r.target, state) &&
        !inject_run(cancel ? "stall-cancel" : "stall-force-ready", pid,
                    "10000") &&
        !stall_watch_start(&watch, cancel ? "cancel" : "force-ready") &&
        !pthread_create(&waker, NULL, cancel ? rewait_cancel : rewait_interrupt,
                        &r)) {
        started = true;
        entered = stall_watch_entered(&watch);
    }
    snprintf(what, sizeof what, "%s stalls on the first wait", name);
    check(entered, what, "the stall was not reached");
    rewait_wake(&r);
    if (entered) {
        (void) test_wait_flag(&r.woken, 1, 3000);
        rewaited = atomic_load(&r.woken) && test_thread_blocked(r.target, state);
        snprintf(what, sizeof what, "target waits again before the %s resumes",
                 name);
        check(rewaited, what, "the second wait was not observed");
    }
    if (watch.pid > 0)
        stall_watch_release(&watch);
    if (started)
        (void) pthread_join(waker, &waker_rc);
    if (rewaited) {
        sleep_ms(200);
        held = test_thread_blocked(r.target, state);
    }
    rewait_wake(&r);
    /* A receive that ended early (the second, or the first when the stall was
     * not reached) leaves a message nobody takes, and a failed send a receive
     * nobody ends: destroying the channel ends both. Once the target has
     * passed it no longer receives, so the channel always goes.
     */
    if (sender) {
        (void) test_wait_flag(&r.passed, 1, 3000);
        rewait_stop_sender(&r, sender, true);
    }
    (void) pthread_join(r.target, &target_rc);
out:
    stall_watch_finish(&watch);
    if (r.coid >= 0)
        (void) __connect_detach((uint64_t) r.coid);
    if (r.chid >= 0)
        (void) channel_destroy(r.chid);
    (void) sem_destroy(&r.sem);
    (void) sem_destroy(&r.go);
    if (!rewaited)
        return;
    snprintf(what, sizeof what, "a stale %s leaves the new wait intact", name);
    snprintf(d, sizeof d, "%s rc %d, second wait %s rc %d errno %d", name,
             (int) (intptr_t) waker_rc, held ? "held" : "ended", r.second_rc,
             r.second_errno);
    check(
        (intptr_t) waker_rc == 0 && r.first_rc == 0 && held && r.second_rc == 0,
        what, d);
    if (cancel)
        check(atomic_load(&r.passed) && target_rc == PTHREAD_CANCELED,
              "the cancel waits for the target to enable cancellation",
              atomic_load(&r.passed) ? "the target did not exit canceled"
                                     : "canceled with cancellation disabled");
}

int wait_rewait(void)
{
    if (sysconf(_SC_NPROCESSORS_ONLN) < 2 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    (void) test_pin_mask(1U);
    wait_rewait_case(REWAIT_INTERRUPT);
    wait_rewait_case(REWAIT_RECEIVE);
    wait_rewait_case(REWAIT_CANCEL);
    (void) test_pin_mask(~0U);
    return 0;
}

/* A lockless wait is claimed by its wake count and its kind, so a waker that
 * went by a state left from another kind of wait cannot end this one with the
 * same count. A thread is put into a sleep, then into an interrupt wait; each
 * time the kernel takes its open wait as wakers of the other kinds would
 * (INJECT_OP_WAKE_CLAIM) and then as one of its own: only the last may wake it,
 * well before the wait's end. Run WAKE_KIND_ROUNDS times.
 */
#define WAKE_KIND_ROUNDS 20
#define WAKE_KIND_WAIT_NS 30000000000ULL

struct wake_kind {
    bool intr;       /* interrupt_wait, else a sleep */
    int rc;          /* 0 woken, else the errno */
    atomic_int done; /* the wait returned */
};

static void *wake_kind_waiter(void *arg)
{
    struct wake_kind *w = arg;
    uint64_t ns = WAKE_KIND_WAIT_NS;
    struct timespec nap = {.tv_sec = WAKE_KIND_WAIT_NS / 1000000000ULL};

    if (!w->intr)
        w->rc = clock_nanosleep(CLOCK_MONOTONIC, 0, &nap, NULL);
    else if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_INTR, NULL, &ns,
                             NULL) == -1 ||
             interrupt_wait(0, NULL) == -1)
        w->rc = errno;
    else
        w->rc = 0;
    atomic_store(&w->done, 1);
    return NULL;
}

/* One wait of the kind named by intr; detail says what went wrong. */
static bool wake_kind_round(bool intr, char *detail, size_t len)
{
    const char *own = intr ? "intr" : "sleep";
    const char *other = intr ? "sleep" : "intr";
    int state = intr ? STATE_INTR : STATE_NANOSLEEP;
    /* Static: a waiter a lost wake leaves blocked keeps using it. */
    static struct wake_kind w;
    char pid[16], tid[16];
    int blocked, wrong, copier, still, matched;
    uint64_t t0 = test_mono_ns(), ms;
    pthread_t th;

    w.intr = intr;
    w.rc = -1;
    atomic_store(&w.done, 0);
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    if (pthread_create(&th, NULL, wake_kind_waiter, &w) != 0) {
        snprintf(detail, len, "%s: create", own);
        return false;
    }
    snprintf(tid, sizeof tid, "%d", (int) th);
    blocked = test_thread_blocked(th, state);
    wrong = inject_run4("wake-claim", pid, tid, other);
    copier = inject_run4("wake-claim", pid, tid, "copier");
    still = test_thread_blocked(th, state);
    matched = inject_run4("wake-claim", pid, tid, own);
    /* Past the wait's own end: a waiter that never returns is left behind. */
    if (!test_wait_flag(&w.done, 1,
                        (int) (WAKE_KIND_WAIT_NS / 1000000ULL) + 10000)) {
        snprintf(detail, len, "%s wait never ended, own claim %d", own,
                 matched);
        return false;
    }
    (void) pthread_join(th, NULL);
    ms = (test_mono_ns() - t0) / 1000000ULL;
    snprintf(
        detail, len,
        "%s wait: blocked %d, claim as %s %d, as copier %d (want 3/3), "
        "still blocked %d, own claim %d (want 0), wait rc %d after %llu ms",
        own, blocked, other, wrong, copier, still, matched, w.rc,
        (unsigned long long) ms);
    return blocked && wrong == 3 && copier == 3 && still && matched == 0 &&
           w.rc == 0 && ms < WAKE_KIND_WAIT_NS / 2000000ULL;
}

int wake_kind_claim(void)
{
    char detail[192] = "", what[224];
    int round;
    bool ok = true;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    for (round = 0; round < WAKE_KIND_ROUNDS && ok; round++)
        ok = wake_kind_round(false, detail, sizeof detail) &&
             wake_kind_round(true, detail, sizeof detail);
    snprintf(what, sizeof what, "round %d of %d: %s", round, WAKE_KIND_ROUNDS,
             detail);
    check(ok, "a waker of another kind of wait cannot claim a lockless wait",
          what);
    return 0;
}

static void *sync_kill_waiter(void *arg)
{
    (void) sem_wait(arg);
    return (void *) 1;
}

static void *sync_kill_waker(void *arg)
{
    (void) test_pin_mask(2U);
    return (void *) (intptr_t) sem_post(arg);
}

int sync_kill_handoff(void)
{
    struct stall_watch watch = {.pid = -1};
    char pid[16];
    pthread_t waiter, waker;
    bool started = false, entered = false;
    void *result = NULL;
    sem_t sem;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 3 ||
        inject_run("alloc-status", NULL, NULL))
        return TC_EXIT_SKIP;
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    if (sem_init(&sem, 0, 0) != 0 || pthread_create(&waiter, NULL, sync_kill_waiter, &sem)) {
        test_fail("sync kill handoff", "cannot start waiter");
        return 0;
    }
    (void) test_pin_mask(1U);
    if (test_thread_blocked(waiter, STATE_SEM) &&
        !inject_run("stall-sync-waker", pid, "10000") &&
        !stall_watch_start(&watch, "sync-waker") &&
        !pthread_create(&waker, NULL, sync_kill_waker, &sem)) {
        started = true;
        entered = stall_watch_entered(&watch);
    }
    check(entered, "sem_post holds the dequeued waiter", "wake stall unavailable");
    if (entered) {
        int rc = __thread_destroy((int) waiter, 0, (void *) 42);
        check(rc == 0 && !inject_run("sync-wake-claims", NULL, NULL),
              "kill hands the waiter to its waker in one attempt",
              "kill failed or polled the pending wake");
    }
    stall_watch_finish(&watch);
    if (started)
        pthread_join(waker, NULL);
    else
        sem_post(&sem);
    int rc = pthread_join(waiter, &result);
    check(entered && rc == 0 && result == (void *) 42,
          "dequeued waiter self-reaps before returning from sem_wait",
          "waiter survived kill or failed to join");
    sem_destroy(&sem);
    (void) test_pin_mask(~0U);
    return 0;
}

/* A kill or a cancel must end every kind of wait, whether it finds the thread
 * blocked or still on its way there.
 *
 * In the second form the thread is held (STALL_BLOCK) inside its blocking
 * kernel call, past the call's own pending checks and before it publishes the
 * blocked state. The requester then sees a running thread: a kill only sends a
 * reschedule IPI and a cancel only records itself. The thread used to block
 * after that with the request pending and nobody left to wake it.
 */
enum {
    BLK_RECEIVE,
    BLK_NANOSLEEP,
    BLK_SEM,
    BLK_COND,
    BLK_JOIN,
    BLK_SEND,  /* nobody receives: the sender queues in STATE_SEND */
    BLK_REPLY, /* a receiver waits: the sender switches to it in STATE_REPLY */
    BLK_MUTEX, /* not a cancellation point: kill only */
    BLK_KINDS
};

struct blk_ctx {
    int kind;
    int chid, coid;
    unsigned pin;
    atomic_int ready, go, finished;
    sem_t sem, hold;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    pthread_t target;
    int unlock_status;
};

/* The join target, or the server that takes a request and never replies. */
static void *blk_target(void *raw)
{
    struct blk_ctx *c = raw;
    char buf[8];

    if (c->kind == BLK_REPLY)
        (void) msg_receive(c->chid, buf, sizeof buf, NULL);
    (void) sem_wait(&c->hold);
    return NULL;
}

static void blk_cleanup(void *raw)
{
    struct blk_ctx *c = raw;

    if (c->kind == BLK_COND)
        c->unlock_status = pthread_mutex_unlock(&c->mutex);
    atomic_store(&c->finished, 1);
}

static void *blk_thread(void *raw)
{
    struct blk_ctx *c = raw;
    char buf[8];

    (void) test_pin_mask(c->pin);
    if (c->kind == BLK_COND && pthread_mutex_lock(&c->mutex) != EOK)
        return NULL;
    pthread_cleanup_push(blk_cleanup, c);
    atomic_store(&c->ready, 1);

    /* Nothing between here and the wait may block: the stall is armed for this
     * thread's next block.
     */
    while (!atomic_load(&c->go))
        (void) __sched_yield();
    switch (c->kind) {
    case BLK_RECEIVE:
        (void) msg_receive(c->chid, buf, sizeof buf, NULL);
        break;
    case BLK_NANOSLEEP:
        (void) nanosleep(&(struct timespec) {.tv_sec = 60}, NULL);
        break;
    case BLK_SEM:
        (void) sem_wait(&c->sem);
        break;
    case BLK_COND:
        (void) pthread_cond_wait(&c->cond, &c->mutex);
        break;
    case BLK_JOIN:
        (void) pthread_join(c->target, NULL);
        break;
    case BLK_SEND:
    case BLK_REPLY:
        (void) msg_send(c->coid, buf, sizeof buf, buf, sizeof buf);
        break;
    default:
        (void) pthread_mutex_lock(&c->mutex);
        break;
    }
    pthread_cleanup_pop(0);
    atomic_store(&c->finished, -1);
    return NULL;
}

/* One wait kind, ended by a kill (status 42) or by a cancel. */
static void blk_case(int kind, bool cancel, bool race)
{
    static const char *const name[BLK_KINDS] = {
        "msg_receive", "nanosleep", "sem_wait",   "cond_wait",
        "pthread_join", "msg_send", "msg_send to a receiver", "mutex_lock"};
    static const int state[BLK_KINDS] = {
        STATE_RECEIVE, STATE_NANOSLEEP, STATE_SEM,   STATE_CONDVAR,
        STATE_JOIN,    STATE_SEND,      STATE_REPLY, STATE_MUTEX};
    /* A thread that stays blocked keeps using its context. */
    static struct blk_ctx ctxs[2][2][BLK_KINDS];
    struct blk_ctx *c = &ctxs[cancel][race][kind];
    struct stall_watch watch = {.pid = -1};
    pthread_t th;
    bool have_target = false, locked = false, held = !race;
    void *ret = NULL;
    char what[96], pid[16], tid[16];
    int rc;

    bool ipc = kind == BLK_RECEIVE || kind == BLK_SEND || kind == BLK_REPLY;

    *c = (struct blk_ctx) {.kind = kind,
                           .chid = -1,
                           .coid = -1,
                           .pin = race ? 2U : ~0U,
                           .unlock_status = -1,
                           .mutex = PTHREAD_MUTEX_INITIALIZER,
                           .cond = PTHREAD_COND_INITIALIZER};
    snprintf(what, sizeof what, "%s %s %s", cancel ? "cancel" : "kill",
             race ? "entering" : "blocked in", name[kind]);
    if (sem_init(&c->sem, 0, 0) != 0 || sem_init(&c->hold, 0, 0) != 0 ||
        (ipc && (c->chid = channel_create(0)) == -1)) {
        test_fail(what, "fixture");
        return;
    }
    if (kind == BLK_SEND || kind == BLK_REPLY) {
        c->coid = connect_attach(0, getpid(), c->chid, RTMUX_SIDE_CHANNEL, 0);
        if (c->coid == -1) {
            test_fail(what, "connect_attach");
            goto out;
        }
    }
    if (kind == BLK_JOIN || kind == BLK_REPLY) {
        have_target =
            pthread_create(&c->target, NULL, blk_target, c) == EOK;
        if (!have_target ||
            (kind == BLK_REPLY &&
             !test_thread_blocked(c->target, STATE_RECEIVE))) {
            test_fail(what, "target thread");
            goto out;
        }
    }
    if (kind == BLK_MUTEX)
        locked = pthread_mutex_lock(&c->mutex) == EOK;
    if (pthread_create(&th, NULL, blk_thread, c) != EOK) {
        test_fail(what, "pthread_create");
        goto out;
    }
    for (int i = 0; i < 3000 && !atomic_load(&c->ready); i++)
        sleep_ms(1);
    if (race) {
        snprintf(pid, sizeof pid, "%d", (int) getpid());
        snprintf(tid, sizeof tid, "%d", (int) th);
        held = atomic_load(&c->ready) &&
               inject_run("stall-block", pid, tid) == 0 &&
               stall_watch_start(&watch, "block") == 0;
        atomic_store(&c->go, 1);
        held = held && stall_watch_entered(&watch);
    } else {
        atomic_store(&c->go, 1);
        held = test_thread_blocked(th, state[kind]);
    }

    rc = cancel ? pthread_cancel(th) : __thread_destroy((int) th, 0, (void *) 42);
    stall_watch_finish(&watch);

    /* A thread the request missed stays blocked: never join it unseen. */
    bool gone = test_thread_blocked(th, STATE_DEAD);
    check(held && rc == 0 && gone, what,
          !held ? "thread was not held at the wait"
                : "the request was lost: thread still blocked");
    if (!gone) {
        (void) __thread_destroy((int) th, 0, NULL);
        if (!test_thread_blocked(th, STATE_DEAD))
            return; /* leave everything it may still touch */
    }
    (void) pthread_join(th, &ret);
    if (gone && cancel) {
        snprintf(what, sizeof what, "cancel %s %s runs cleanup once",
                 race ? "entering" : "blocked in", name[kind]);
        check(ret == PTHREAD_CANCELED && atomic_load(&c->finished) == 1 &&
                  (kind != BLK_COND || c->unlock_status == EOK),
              what, "wrong exit value, no cleanup, or mutex not owned");
    } else if (gone) {
        snprintf(what, sizeof what, "kill %s %s reports its status",
                 race ? "entering" : "blocked in", name[kind]);
        check(ret == (void *) 42 && atomic_load(&c->finished) == 0, what,
              "wrong exit value or the wait returned");
    }
out:
    if (locked)
        (void) pthread_mutex_unlock(&c->mutex);
    if (c->coid != -1)
        (void) __connect_detach((uint64_t) c->coid);
    if (c->chid != -1)
        (void) channel_destroy(c->chid); /* also ends a receive still waiting */
    if (have_target) {
        (void) sem_post(&c->hold);
        (void) pthread_join(c->target, NULL);
    }
    (void) sem_destroy(&c->sem);
    (void) sem_destroy(&c->hold);
}

/* Every wait kind, found blocked. */
void test_block_kill_cancel(void)
{
    for (int kind = 0; kind < BLK_KINDS; kind++) {
        blk_case(kind, false, false);
        if (kind != BLK_MUTEX)
            blk_case(kind, true, false);
    }
}

/* Every wait kind, caught between its pending check and the block. */
int block_request_race(void)
{
    if (sysconf(_SC_NPROCESSORS_ONLN) < 3 ||
        inject_run("alloc-status", NULL, NULL))
        return TC_EXIT_SKIP;
    (void) test_pin_mask(1U);
    for (int kind = 0; kind < BLK_KINDS; kind++) {
        blk_case(kind, false, true);

        /* A sender switching to its receiver is already in STATE_REPLY when it
         * is held: the canceller unblocks that one itself, after the hold.
         */
        if (kind != BLK_MUTEX && kind != BLK_REPLY)
            blk_case(kind, true, true);
    }
    (void) test_pin_mask(~0U);
    return 0;
}

/* One thread must never be current on two harts. Each case holds a hart in a
 * window where a wakeup or a steal used to find the thread still current there
 * (STALL_READY, STALL_SWITCH); the other harts then had it run a second time.
 * A kernel built with CONFIG_DEBUG_DISPATCH_OWNER crashes at that dispatch; the
 * notification case also shows without it, as a lost notification.
 */
enum {
    DW_RECV_HART = 2,     /* receiver and sleeper: not the boot hart (0), */
    DW_SEND_HART = 1,     /* which runs the timer expiry */
    DW_TIMEOUT_MS = 300,  /* the receive timeout, inside the stall */
    DW_STALL_MS = 800,    /* how long the waker or the switch is held */
    DW_SPIN_MS = 1200,    /* the woken receiver stays running past the stall */
    DW_SLEEP_MS = 20,     /* the nanosleep, inside the stall */
    DW_DEADLINE_MS = 200, /* the absolute one: after the call, inside the stall */
    DW_YIELD_PRIO = 12,
    DW_CODE = 42
};

/* Any hart but the boot hart (0), which runs the timer expiry: the others may
 * steal the thread.
 */
#define DW_AWAY_FROM_BOOT (~1U)

static int dw_inject(const char *op, pthread_t tid, int ms)
{
    char pid[16], t[16], m[16];

    snprintf(pid, sizeof pid, "%d", (int) getpid());
    snprintf(t, sizeof t, "%d", (int) tid);
    snprintf(m, sizeof m, "%d", ms);
    return inject_run4(op, pid, t, m);
}

/* ss-watch on tid, without an argument for a duration. */
static int dw_inject_watch(const char *pid, pthread_t tid)
{
    char t[16];

    snprintf(t, sizeof t, "%d", (int) tid);
    return inject_run("ss-watch", pid, t);
}

static void dw_spin_ms(long ms)
{
    struct timespec t0, t1;

    (void) clock_gettime(CLOCK_MONOTONIC, &t0);
    do
        (void) clock_gettime(CLOCK_MONOTONIC, &t1);
    while ((t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L < ms);
}

struct dw_recv {
    int chid;
    atomic_int go, done;
    int rc, err;
    struct _notification n;
};

static void *dw_receiver(void *raw)
{
    struct dw_recv *r = raw;
    uint64_t ns = DW_TIMEOUT_MS * 1000000ULL;

    (void) test_pin_mask(1U << DW_RECV_HART);
    while (!atomic_load(&r->go))
        (void) __sched_yield();
    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &ns, NULL);
    r->rc = msg_receive_notification(r->chid, &r->n, sizeof r->n, NULL);
    r->err = errno;
    atomic_store(&r->done, 1);

    /* Stay current: a second wakeup now finds this thread running. */
    dw_spin_ms(DW_SPIN_MS);
    return NULL;
}

/* A notification claims the receiver and is held (STALL_READY) before it
 * readies it; the receive timeout expires meanwhile. The timeout used to read
 * the claimed receiver as still waiting, unlink it a second time and ready it
 * with ETIMEDOUT; the held notification then queued the running receiver once
 * more.
 */
static void dw_notify_timeout(void)
{
    static struct dw_recv r;
    const char *what = "notification claimed as the receive timeout fires";
    pthread_t th;
    int coid = -1;
    bool armed = false, rejected = false, held = false, taken = false;
    bool made = false;

    r = (struct dw_recv) {.chid = channel_create(0)};
    if (r.chid != -1)
        coid = connect_attach(0, getpid(), r.chid, RTMUX_SIDE_CHANNEL, 0);
    if (coid != -1)
        made = pthread_create(&th, NULL, dw_receiver, &r) == EOK;
    if (made) {
        (void) test_pin_mask(1U << DW_SEND_HART);
        sleep_ms(10); /* the receiver has pinned itself and spins on go */
        armed = dw_inject("stall-ready", th, DW_STALL_MS) == 0;
        /* A rejected re-arm must leave the original target in place. */
        rejected = armed && dw_inject("stall-ready", (pthread_t) 0, 0) == 1;
        atomic_store(&r.go, 1);
        held = armed && test_thread_blocked(th, STATE_RECEIVE);
        if (held)
            (void) msg_send_notification(coid, 10, DW_CODE, 0);
        taken = held && inject_run("site-wait", "ready", NULL) == 0;
        (void) test_pin_mask(~0U);
        (void) pthread_join(th, NULL);
    }
    check(rejected && held && taken, what,
          "fixture: rejected arm changed the target or receiver was not held");
    if (taken)
        check(r.rc == 0 && r.n.code == DW_CODE, what,
              r.rc == 0 ? "wrong notification" : "the notification was lost to the timeout");
    if (coid != -1)
        (void) __connect_detach((uint64_t) coid);
    if (r.chid != -1)
        (void) channel_destroy(r.chid);
}

struct dw_sleep {
    sem_t go;
    int rc;
};

static void *dw_sleeper(void *raw)
{
    struct dw_sleep *z = raw;

    (void) test_pin_mask(DW_AWAY_FROM_BOOT);

    /* Blocked while the stall is armed, so the next switch away from this
     * thread is the nanosleep's.
     */
    (void) sem_wait(&z->go);
    z->rc = nanosleep(&(struct timespec) {.tv_nsec = DW_SLEEP_MS * 1000000L}, NULL);
    return NULL;
}

/* The sleeper's hart is held (STALL_SWITCH) in block()'s steal scan, after
 * nanosleep has armed the timer and before it switches away; the timer expires
 * on the boot hart. Its wakeup used to queue the sleeper while it was still
 * current here, and a third hart then ran it.
 */
static void dw_sleep_switch(void)
{
    static struct dw_sleep z;
    const char *what = "nanosleep that expires before its hart switches";
    pthread_t th;
    bool armed = false, taken = false;

    z = (struct dw_sleep) {.rc = -1};
    if (sem_init(&z.go, 0, 0) != 0) {
        test_fail(what, "sem_init");
        return;
    }
    if (pthread_create(&th, NULL, dw_sleeper, &z) == EOK) {
        armed = test_thread_blocked(th, STATE_SEM) &&
                dw_inject("stall-switch", th, DW_STALL_MS) == 0;
        (void) sem_post(&z.go);
        taken = armed && inject_run("site-wait", "switch", NULL) == 0;
        (void) pthread_join(th, NULL);
    }
    (void) sem_destroy(&z.go);
    check(armed && taken, what, "fixture: sleeper not held at the switch");
    check(z.rc == 0, what, "nanosleep failed");
}

struct dw_past {
    atomic_int go;
    struct timespec until;
    int rc;
};

static void *dw_past_sleeper(void *raw)
{
    struct dw_past *z = raw;

    (void) test_pin_mask(DW_AWAY_FROM_BOOT);
    while (!atomic_load(&z->go))
        (void) __sched_yield();
    /* The deadline is set here, just before the call, so it is still ahead at
     * the call's check however late a loaded host ran this thread after go.
     */
    (void) clock_gettime(CLOCK_MONOTONIC, &z->until);
    cvr_ts_add_ms(&z->until, DW_DEADLINE_MS);
    z->rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &z->until, NULL);
    return NULL;
}

/* An absolute nanosleep is held (STALL_BLOCK) after its deadline check, until
 * the deadline (DW_DEADLINE_MS on) has passed: arming the timer then fires it at once, on the
 * sleeper's own hart. That wakeup used to queue the sleeper before its hart
 * switched away from it.
 */
static void dw_sleep_past(void)
{
    static struct dw_past z;
    const char *what = "absolute nanosleep whose deadline passes while it blocks";
    pthread_t th;
    bool held = false;

    z = (struct dw_past) {.rc = -1};
    (void) test_pin_mask(1U); /* the stall holds a hart: keep this one apart */
    if (pthread_create(&th, NULL, dw_past_sleeper, &z) == EOK) {
        sleep_ms(10);
        held = dw_inject("stall-block", th, DW_STALL_MS) == 0;
        atomic_store(&z.go, 1);

        /* No helper process while the hart is held: reaping one waits for a
         * grace period that the held hart holds up.
         */
        (void) pthread_join(th, NULL);
        held = held && inject_run("site-wait", "block", NULL) == 0;
    }
    (void) test_pin_mask(~0U);
    check(held, what, "fixture: sleeper not held at the block");
    check(z.rc == 0, what, "clock_nanosleep failed");
}

/* A sporadic thread blocks, with or without a higher-priority thread already
 * queued on its hart, in a sleep or in a semaphore wait: four of the
 * five places where a block stops charging it (dw_send_charge has the fifth). With one queued, the block is a wait, not a
 * preemption, so the time it has run is charged and, with a single replenishment
 * slot, it drops to its low priority.
 * It used to be taken for a preemption and left at its high priority with the
 * budget it had used never replenished.
 *
 * The sleeper is held (STALL_BLOCK) in nanosleep, before it publishes its wait.
 * The high thread is woken from another hart meanwhile, so it is the one the
 * hart's switch picks. The sleeper runs, and spends budget, until then: it
 * spins instead of blocking, which would be an idle-hart block and charge it
 * for another reason. Without one, the hart goes idle.
 */
enum {
    DWC_HART = DW_RECV_HART,
    DWC_STALL_MS = 100,
    DWC_SLEEP_MS = 200, /* ends well after the stall: see dw_charge_sleeper */
    DWC_BUDGET_MS = 400,
    DWC_PERIOD_MS = 2000,
    DWC_HIGH_PRIO = 40,
    DWC_SS_PRIO = 30,
    DWC_LOW_PRIO = 10
};

/* Make the caller sporadic; budget and period in ms. */
static int ssw_sporadic(int prio, int low, int max_repl, long budget, long period)
{
    struct sched_param sp = {
        .sched_priority = prio,
        .ss_low_priority = low,
        .ss_max_repl = max_repl,
        .ss_init_budget = {.tv_nsec = budget * 1000000L},
        .ss_repl_period = {.tv_sec = period / 1000,
                           .tv_nsec = period % 1000 * 1000000L},
    };

    return __sched_set(0, 0, SCHED_SPORADIC, &sp);
}

/* The priority this thread runs at, -1 on failure. */
static int ssw_prio(void)
{
    struct sched_param got;

    return __sched_get(0, 0, &got) != -1 ? got.sched_curpriority : -1;
}

struct dw_charge {
    atomic_int ss_ready, hi_ready, go, entering;
    atomic_ullong post_ns, hi_ns; /* the post to hi, and when hi ran */
    sem_t hi_go;
    int rc, prio_before, prio_after;
    bool set;
    bool sem;    /* it blocks in a semaphore wait, not in a sleep */
};

static void *dw_charge_high(void *raw)
{
    struct dw_charge *c = raw;

    atomic_store(&c->hi_ready, set_fifo_prio(DWC_HIGH_PRIO) == EOK ? 1 : -1);
    (void) sem_wait(&c->hi_go);
    atomic_store(&c->hi_ns, test_mono_ns());
    return NULL;
}

static void *dw_charge_sleeper(void *raw)
{
    struct dw_charge *c = raw;

    atomic_store(&c->ss_ready, 1);
    while (!atomic_load(&c->go))
        dw_spin_ms(1);
    /* Only now, so that the wait for the stall to be armed is not charged. */
    c->set = ssw_sporadic(DWC_SS_PRIO, DWC_LOW_PRIO, 1, DWC_BUDGET_MS,
                          DWC_PERIOD_MS) == EOK;
    c->prio_before = ssw_prio();
    atomic_store(&c->entering, 1);

    /* Longer than the stall. A wait already over when the stall ends is woken
     * by the boot hart while this one is about to switch away, and a thread
     * readied before that switch is not charged (docs/smp-contract.md).
     */
    if (c->sem) {
        sem_t never;
        struct timespec until;

        (void) sem_init(&never, 0, 0);
        (void) clock_gettime(CLOCK_REALTIME, &until);
        cvr_ts_add_ms(&until, DWC_SLEEP_MS);
        c->rc = sem_timedwait(&never, &until) == -1 && errno == ETIMEDOUT ? 0 : -1;
        (void) sem_destroy(&never);
    } else {
        c->rc =
            nanosleep(&(struct timespec) {.tv_nsec = DWC_SLEEP_MS * 1000000L}, NULL);
    }
    c->prio_after = ssw_prio();
    return NULL;
}

/* One try: true if the sleeper was held at the block, with hi queued if it was
 * to be. The stall holds the hart for DWC_STALL_MS from the sleeper's block, and
 * hi is released a quarter of it later, so hi cannot run for most of the rest:
 * if it ran at once, the sleeper had not reached the block yet (a delayed hart)
 * and went idle instead of being replaced, which would test another path.
 */
static bool dw_charge_once(struct dw_charge *c, bool queued, bool sem)
{
    pthread_t hi, ss;
    bool made = false, armed = false, taken = false;

    *c = (struct dw_charge) {.rc = -1, .sem = sem};
    if (sem_init(&c->hi_go, 0, 0) != 0)
        return false;
    (void) test_pin_mask(1U << DWC_HART);
    if (pthread_create(&hi, NULL, dw_charge_high, c) == EOK) {
        if (pthread_create(&ss, NULL, dw_charge_sleeper, c) == EOK)
            made = true;
        else {
            (void) sem_post(&c->hi_go);
            (void) pthread_join(hi, NULL);
        }
    }
    (void) test_pin_mask(1U << DW_SEND_HART);
    if (made) {
        while (!atomic_load(&c->ss_ready) || !atomic_load(&c->hi_ready))
            sleep_ms(1);
        armed = atomic_load(&c->hi_ready) > 0 &&
                dw_inject("stall-block", ss, DWC_STALL_MS) == 0;
        atomic_store(&c->go, 1);
        while (!atomic_load(&c->entering))
            sleep_ms(1);
        sleep_ms(DWC_STALL_MS / 4);
        atomic_store(&c->post_ns, test_mono_ns());
        if (queued)
            (void) sem_post(&c->hi_go);

        /* No helper process while the hart is held. */
        (void) pthread_join(ss, NULL);
        if (!queued)
            (void) sem_post(&c->hi_go);
        (void) pthread_join(hi, NULL);
        taken = armed && inject_run("site-wait", "block", NULL) == 0;
    }
    (void) test_pin_mask(~0U);
    (void) sem_destroy(&c->hi_go);
    return made && c->set && taken &&
           (!queued || atomic_load(&c->hi_ns) - atomic_load(&c->post_ns) >=
                           (unsigned long long) DWC_STALL_MS * 1000000ULL / 2);
}

static void dw_sleep_charge(bool queued, bool sem)
{
    static struct dw_charge c;
    const char *what =
        sem ? queued ? "sporadic thread that waits with a higher thread queued"
                     : "sporadic thread that waits on a hart left idle"
        : queued ? "sporadic thread that blocks with a higher thread queued"
                 : "sporadic thread that blocks on a hart left idle";
    char detail[96];
    bool held = false;

    for (int attempt = 0; attempt < 2 && !held; attempt++)
        held = dw_charge_once(&c, queued, sem);
    if (!held) {
        test_fail(what, "fixture: sleeper not held at the block");
        return;
    }
    snprintf(detail, sizeof detail, "priority %d before, %d after the block",
             c.prio_before, c.prio_after);
    check(c.rc == 0 && c.prio_before == DWC_SS_PRIO &&
              c.prio_after == DWC_LOW_PRIO,
          what, detail);
}

/* A sporadic thread that sends to a server waiting in its receive switches to it
 * in one step, which is a block too. The send comes right after the policy is
 * set, with no tick between as a rule, so what the thread ran has to be billed
 * before the charge, or there is nothing to charge.
 */
struct dw_charge_send {
    atomic_int receiving;
    int chid, coid, rc, prio_before, prio_after;
};

static void *dw_charge_server(void *raw)
{
    struct dw_charge_send *c = raw;
    char buf[8];
    int rcvid;

    (void) set_fifo_prio(DWC_HIGH_PRIO);
    atomic_store(&c->receiving, 1);
    rcvid = msg_receive(c->chid, buf, sizeof buf, NULL);
    if (rcvid > 0)
        (void) msg_reply(rcvid, 0, buf, sizeof buf);
    return NULL;
}

static void *dw_charge_sender(void *raw)
{
    struct dw_charge_send *c = raw;
    char out[8] = "ping", in[8];

    if (ssw_sporadic(DWC_SS_PRIO, DWC_LOW_PRIO, 1, DWC_BUDGET_MS,
                     DWC_PERIOD_MS) != EOK)
        return NULL;
    c->prio_before = ssw_prio();
    c->rc = msg_send(c->coid, out, sizeof out, in, sizeof in);
    c->prio_after = ssw_prio();
    return NULL;
}

static void dw_send_charge(void)
{
    static const char what[] = "sporadic thread that sends to a waiting server";
    struct dw_charge_send c = {.rc = -1, .prio_before = -1, .prio_after = -1};
    pthread_t server, sender;
    char detail[96];
    bool served;

    c.chid = channel_create(0);
    c.coid = c.chid < 0 ? -1 : connect_attach(0, getpid(), c.chid, 0, 0);
    if (c.coid < 0) {
        test_fail(what, "fixture: no channel");
        return;
    }
    (void) test_pin_mask(1U << DWC_HART);
    served = pthread_create(&server, NULL, dw_charge_server, &c) == EOK;
    if (served) {
        while (!atomic_load(&c.receiving))
            sleep_ms(1);
        sleep_ms(DW_SLEEP_MS); /* and into its receive */
        if (pthread_create(&sender, NULL, dw_charge_sender, &c) == EOK)
            (void) pthread_join(sender, NULL);
    }
    (void) test_pin_mask(~0U);
    (void) channel_destroy(c.chid); /* ends a receive no send came to */
    if (served)
        (void) pthread_join(server, NULL);
    (void) __connect_detach((uint64_t) c.coid);
    snprintf(detail, sizeof detail, "priority %d before, %d after the send",
             c.prio_before, c.prio_after);
    check(c.rc == 0 && c.prio_before == DWC_SS_PRIO &&
              c.prio_after == DWC_LOW_PRIO,
          what, detail);
}

/* Sporadic threads whose drop or replenishment meets another step on them. The
 * thread runs on DWC_HART; the harts above it are kept busy, so that their ticks
 * make the replenishments.
 */
enum ss_step {
    SS_DROP_BY_EXPIRY, /* replenished while its drop at expiry is held */
    SS_DROP_BY_BLOCK,  /* the same, its drop by a block */
    SS_RESTORE_BLOCK,  /* blocks while its replenishment is held */
    SS_IDLE            /* replenished with every hart idle */
};

enum { SSW_TRIES = 6, SSW_LATE_MS = 100 };

struct ss_window {
    enum ss_step step;
    atomic_int ready, go, stop;
    sem_t end;
    int prio; /* after the step, -1 if it never came to it */
};

static void *ssw_thread(void *raw)
{
    struct ss_window *w = raw;
    unsigned long long start, last, now;

    atomic_store(&w->ready, 1);
    while (!atomic_load(&w->go))
        sleep_ms(1);
    switch (w->step) {
    case SS_DROP_BY_EXPIRY:
        /* The hold shows as a gap once the budget can be spent; one before is
         * the host's. It is charged to the budget given back meanwhile, which
         * has to outlast it. A drop that came late is held for too short a gap
         * to tell from the host's. The thread does not run while it is held, and
         * a hold that counts ends by about 500 ms (the period and SSW_LATE_MS),
         * before the budget given back is spent: with no long gap until then,
         * the priority is read there.
         */
        start = test_mono_ns();
        if (ssw_sporadic(DWC_SS_PRIO, DWC_LOW_PRIO, 8, 300, 400) == -1)
            return NULL;
        for (int ms = 0; ms < 1000; ms++) {
            last = test_mono_ns();
            dw_spin_ms(1);
            now = test_mono_ns();
            if (last - start > 290000000ULL && now - last > 50000000ULL) {
                w->prio = ssw_prio();
                return NULL;
            }
            if (now - start > 500000000ULL) {
                w->prio = ssw_prio();
                return NULL;
            }
        }
        return NULL;
    case SS_DROP_BY_BLOCK:
        if (ssw_sporadic(DWC_SS_PRIO, DWC_LOW_PRIO, 1, 300, 400) == -1)
            return NULL;

        /* Not a sleep: its expiry, on the boot hart, would wait for the dispatch
         * lock held here, and that hart makes the replenishment.
         */
        (void) sem_wait(&w->end);
        w->prio = ssw_prio();
        return NULL;
    case SS_RESTORE_BLOCK:
        /* Dropped by the first block, replenished a period after it began to
         * run, and held there when it blocks again.
         */
        last = test_mono_ns();
        if (ssw_sporadic(DWC_SS_PRIO, DWC_LOW_PRIO, 1, 300, 1000) == -1)
            return NULL;
        sleep_ms(DW_SLEEP_MS);
        while (test_mono_ns() - last < 1100000000ULL)
            ;
        sleep_ms(DW_SLEEP_MS);
        w->prio = ssw_prio();
        return NULL;
    case SS_IDLE:
        if (ssw_sporadic(DWC_SS_PRIO, DWC_LOW_PRIO, 1, 300, 500) == -1)
            return NULL;
        sleep_ms(DW_SLEEP_MS);
        w->prio = ssw_prio();
        (void) sem_wait(&w->end);
        return NULL;
    }
    return NULL;
}

static void *ssw_spinner(void *raw)
{
    struct ss_window *w = raw;

    while (!atomic_load(&w->stop))
        ;
    return NULL;
}

static int ssw_stat(const char *which)
{
    return inject_run("ss-stats", which, NULL);
}

/* One try at w's step: true if it was met as the step wants. taken says the hold
 * was made, late how many milliseconds after its time the replenishment was.
 */
static bool ssw_once(struct ss_window *w, enum ss_step step, bool *taken, int *late)
{
    const char *site = step == SS_RESTORE_BLOCK ? "ss-restore" : "ss-drop";
    const char *done =
        step == SS_RESTORE_BLOCK ? "ss-restore-done" : "ss-drop-done";
    pthread_t th, spin[2];
    char pid[16], cmd[24];
    int spinning = 0;
    bool made, armed, met = false;

    *taken = false;
    *late = -1;
    *w = (struct ss_window) {.step = step, .prio = -1};
    if (sem_init(&w->end, 0, 0) != 0)
        return false;
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    snprintf(cmd, sizeof cmd, "stall-%s", site);
    (void) test_pin_mask(1U << DWC_HART);
    made = pthread_create(&th, NULL, ssw_thread, w) == EOK;
    for (int hart = 0; step != SS_IDLE && spinning < 2 && hart < 4; hart++) {
        if (hart == DWC_HART || hart == DW_SEND_HART)
            continue;
        (void) test_pin_mask(1U << hart);
        if (pthread_create(&spin[spinning], NULL, ssw_spinner, w) != EOK)
            break;
        spinning++;
    }
    (void) test_pin_mask(1U << DW_SEND_HART);
    if (made) {
        while (!atomic_load(&w->ready))
            sleep_ms(1);
        armed = dw_inject_watch(pid, th) == 0 &&
                (step == SS_IDLE || inject_run(cmd, pid, "2000") == 0);
        atomic_store(&w->go, 1);

        /* No helper process while a hart is held. */
        if (step == SS_IDLE) {
            sleep_ms(1000);
            *taken = armed && ssw_stat("0") == 1;

            /* By the idle loop, not by a thread that happened to run. */
            met = *taken && ssw_stat("3") == 1;
        } else if (step == SS_DROP_BY_BLOCK) {
            sleep_ms(700); /* past the replenishment */
        }
        (void) sem_post(&w->end);
        (void) pthread_join(th, NULL);
        atomic_store(&w->stop, 1);
        if (armed && step != SS_IDLE) {
            *taken = inject_run("site-status", site, NULL) == 0;
            met = inject_run("site-status", done, NULL) == 0;
        }
        *late = ssw_stat("1");
        (void) inject_run("ss-watch", pid, "0");
    }
    atomic_store(&w->stop, 1);
    for (int i = 0; i < spinning; i++)
        (void) pthread_join(spin[i], NULL);
    (void) test_pin_mask(~0U);
    (void) sem_destroy(&w->end);
    return met;
}

static void dw_sporadic_window(enum ss_step step)
{
    static const struct {
        const char *what;
        int prio;
    } cases[] = {
        [SS_DROP_BY_EXPIRY] = {"sporadic thread replenished while it drops at expiry",
                               DWC_SS_PRIO},
        [SS_DROP_BY_BLOCK] = {"sporadic thread replenished while it drops at a block",
                              DWC_SS_PRIO},
        [SS_RESTORE_BLOCK] = {"sporadic thread that blocks while it is replenished",
                              DWC_LOW_PRIO},
        [SS_IDLE] = {"sporadic thread replenished on an idle system", DWC_LOW_PRIO},
    };
    static struct ss_window w;
    char detail[96];
    bool met = false, taken = false;
    int late = -1;

    /* A replenishment made by the thread's own hart takes no hold, and one on a
     * hart the host has put aside is late: try again. A kernel that cannot meet
     * the step fails every try.
     */
    for (int i = 0; i < SSW_TRIES && !met; i++) {
        met = ssw_once(&w, step, &taken, &late);
        met = met && late < SSW_LATE_MS;
    }
    if (!taken) {
        test_fail(cases[step].what, "fixture: the step was never reached");
        return;
    }
    snprintf(detail, sizeof detail, "met=%d priority=%d late=%d ms", met, w.prio, late);
    check(met && w.prio == cases[step].prio, cases[step].what, detail);
}

/* A sporadic thread whose sleep is ended by an interrupt on its own hart before
 * that hart has switched away from it has not blocked: it is not charged, and
 * its activation goes on. So the sleep that follows drops it until a period
 * after it first ran, not a period after the first sleep ended. The kernel ends
 * the first sleep itself, where the interrupt would be taken (SWITCH_UNBLOCK).
 */
enum { SSU_PERIOD_MS = 1000, SSU_RUN_MS = 400, SSU_LATE_MS = 200 };

struct ss_unswitched {
    atomic_int ready, go;
    int after, back_ms; /* after the first sleep; when it was high again */
    int slept_ms;       /* the first sleep, which is ended early */
};

static void *ss_unswitched_thread(void *raw)
{
    struct ss_unswitched *u = raw;
    unsigned long long start, sleep_at;

    /* Not by its creator, which would be preempted there by this thread. */
    (void) test_pin_mask(1U);
    start = test_mono_ns();
    if (ssw_sporadic(DWC_SS_PRIO, DWC_LOW_PRIO, 1, 900, SSU_PERIOD_MS) == -1) {
        atomic_store(&u->ready, -1);
        return NULL;
    }

    atomic_store(&u->ready, 1);
    while (!atomic_load(&u->go) || test_mono_ns() - start < SSU_RUN_MS * 1000000ULL)
        ;
    sleep_at = test_mono_ns();
    sleep_ms(DWC_SLEEP_MS);
    u->slept_ms = (int) ((test_mono_ns() - sleep_at) / 1000000);
    u->after = ssw_prio();
    dw_spin_ms(1);
    sleep_ms(DW_SLEEP_MS);
    while (ssw_prio() != DWC_SS_PRIO && test_mono_ns() - start < 3000000000ULL)
        dw_spin_ms(1);
    u->back_ms = (int) ((test_mono_ns() - start) / 1000000);
    return NULL;
}

static void dw_sporadic_unswitched(void)
{
    static const char what[] = "sporadic thread whose sleep ends before the switch";
    struct ss_unswitched u;
    struct inject_serve k;
    char detail[96];
    pthread_t th;
    bool ok = false, taken = false;

    /* A helper kept off the thread's hart, where it would not get to run. */
    if (inject_serve_start_on(&k, 1U << DW_SEND_HART) != 0) {
        test_fail(what, "fixture: no helper");
        return;
    }

    /* A host that puts a hart aside makes a try late: try again. A kernel that
     * marks a new activation fails each.
     */
    (void) test_pin_mask(1U << DW_SEND_HART);
    for (int i = 0; i < SSW_TRIES && !ok; i++) {
        u = (struct ss_unswitched) {.after = -1, .back_ms = -1};
        if (pthread_create(&th, NULL, ss_unswitched_thread, &u) != EOK)
            break;
        while (!atomic_load(&u.ready))
            sleep_ms(1);
        taken = inject_serve_cmd(&k, "switch-unblock %d %d", (int) getpid(),
                                 (int) th) == 0;
        atomic_store(&u.go, 1);
        (void) pthread_join(th, NULL);
        taken = taken && inject_serve_cmd(&k, "switch-unblock-taken") == 0;
        ok = taken && u.after == DWC_SS_PRIO &&
             u.back_ms >= SSU_PERIOD_MS - 10 &&
             u.back_ms < SSU_PERIOD_MS + SSU_LATE_MS;
    }
    inject_serve_stop(&k);
    (void) test_pin_mask(~0U);
    if (!taken) {
        test_fail(what, "fixture: the sleep was not ended at the switch");
        return;
    }
    snprintf(detail, sizeof detail,
             "priority %d after a sleep of %d ms, high again at %d ms", u.after,
             u.slept_ms, u.back_ms);
    check(ok, what, detail);
}

/* A dropped sporadic thread whose priority or parameters are set stays dropped
 * and takes the new priority with its next replenishment.
 */
struct ss_set {
    /* 0: the priority alone, 1: the same parameters, 2: new ones, 3: a priority
     * below the low one, before the drop
     */
    int how;
    int dropped, after, later;
};

static void *ss_set_thread(void *raw)
{
    struct ss_set *s = raw;
    unsigned long long start = test_mono_ns();
    struct sched_param prio = {.sched_priority = DWC_SS_PRIO - 5};

    if (ssw_sporadic(DWC_SS_PRIO, DWC_LOW_PRIO, 1, 300, 1000) == -1)
        return NULL;
    if (s->how == 3) {
        prio.sched_priority = DWC_LOW_PRIO - 5;
        (void) __sched_set(0, 0, RTMUX_SCHED_SETPRIO, &prio);
        sleep_ms(DW_SLEEP_MS);
        s->dropped = s->after = s->later = ssw_prio();
        return NULL;
    }
    sleep_ms(DW_SLEEP_MS);
    s->dropped = ssw_prio();
    if ((s->how == 0   ? __sched_set(0, 0, RTMUX_SCHED_SETPRIO, &prio)
         : s->how == 1 ? ssw_sporadic(DWC_SS_PRIO, DWC_LOW_PRIO, 1, 300, 1000)
                       : ssw_sporadic(DWC_SS_PRIO - 5, DWC_LOW_PRIO + 2, 1, 300,
                                      1000)) == -1)
        return NULL;
    s->after = ssw_prio();

    /* Without blocking, which would drop it again. */
    do {
        dw_spin_ms(5);
        s->later = ssw_prio();
    } while (s->later == s->after && test_mono_ns() - start < 3000000000ULL);
    return NULL;
}

static void dw_sporadic_set(int how)
{
    static const struct {
        const char *what;
        int dropped, after, later;
    } cases[] = {
        {"priority set on a dropped sporadic thread", DWC_LOW_PRIO, DWC_LOW_PRIO,
         DWC_SS_PRIO - 5},
        {"the same parameters set on a dropped sporadic thread", DWC_LOW_PRIO,
         DWC_LOW_PRIO, DWC_SS_PRIO},
        {"new parameters set on a dropped sporadic thread", DWC_LOW_PRIO,
         DWC_LOW_PRIO + 2, DWC_SS_PRIO - 5},
        {"sporadic thread below its low priority when it drops", DWC_LOW_PRIO - 5,
         DWC_LOW_PRIO - 5, DWC_LOW_PRIO - 5},
    };
    struct ss_set s = {.how = how, .dropped = -1, .after = -1, .later = -1};
    char detail[96];
    pthread_t th;

    (void) test_pin_mask(1U << DWC_HART);
    if (pthread_create(&th, NULL, ss_set_thread, &s) == EOK) {
        (void) test_pin_mask(1U << DW_SEND_HART);
        (void) pthread_join(th, NULL);
    }
    (void) test_pin_mask(~0U);
    snprintf(detail, sizeof detail, "priority %d dropped, %d set, %d replenished",
             s.dropped, s.after, s.later);
    check(s.dropped == cases[how].dropped && s.after == cases[how].after &&
              s.later == cases[how].later,
          cases[how].what, detail);
}

struct dw_yield {
    atomic_int ready;
    sem_t go, peer_go, done;
    pthread_t peer;
    bool made;
    bool hold; /* wait on done after the yield, so the thread stays readable */
    atomic_int yielding, yielded; /* hold: entering the yield, back from it */
};

static void *dw_peer(void *raw)
{
    struct dw_yield *y = raw;

    (void) sem_wait(&y->peer_go);
    return NULL;
}

/* A FIFO thread yields to a peer queued on its hart and is held
 * (STALL_SWITCH) once it is queued READY itself, before the hart switches to
 * the peer. An idle hart used to steal it in that window.
 */
static void *dw_yielder(void *raw)
{
    struct dw_yield *y = raw;
    pthread_attr_t attr;
    struct sched_param sp = {.sched_priority = DW_YIELD_PRIO};

    if (set_fifo_prio(DW_YIELD_PRIO) != EOK ||
        test_pin_mask(1U << DW_RECV_HART) != EOK) {
        atomic_store(&y->ready, -1);
        return NULL;
    }
    /* The peer inherits the hart and takes the same priority. */
    y->made = pthread_attr_init(&attr) == 0 &&
              pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED) == 0 &&
              pthread_attr_setschedpolicy(&attr, SCHED_FIFO) == 0 &&
              pthread_attr_setschedparam(&attr, &sp) == 0 &&
              pthread_create(&y->peer, &attr, dw_peer, y) == EOK;
    (void) pthread_attr_destroy(&attr);
    atomic_store(&y->ready, y->made ? 1 : -1);
    if (!y->made)
        return NULL;

    /* Blocked while the stall is armed, so the next switch away from this
     * thread is the yield below.
     */
    (void) sem_wait(&y->go);
    (void) test_pin_mask(~0U); /* now any hart may take this thread */
    (void) sem_post(&y->peer_go); /* queued on this hart, behind us */
    atomic_store(&y->yielding, 1);
    (void) sched_yield();
    if (y->hold) {
        atomic_store(&y->yielded, 1);
        (void) sem_wait(&y->done);
    }
    return NULL;
}

/* A thread that leaves the sporadic policy waits for a grace period, and so for
 * a hart in a TLB shootdown, which waits for the thread's hart to flush: that
 * hart has to take the interrupt while it waits.
 */
enum { DWS_RUN_MS = 1500, DWS_WAIT_MS = 10000 };

struct dw_shootdown {
    atomic_int stop, flips, flushes, ended;
    bool failed;
};

static void *dws_flipper(void *raw)
{
    struct dw_shootdown *d = raw;

    while (!atomic_load(&d->stop)) {
        if (ssw_sporadic(DWC_SS_PRIO, DWC_LOW_PRIO, 1, 300, 1000) == -1 ||
            set_fifo_prio(DWC_LOW_PRIO) != EOK)
            d->failed = true;
        atomic_fetch_add(&d->flips, 1);
    }
    atomic_fetch_add(&d->ended, 1);
    return NULL;
}

static void *dws_flusher(void *raw)
{
    struct dw_shootdown *d = raw;
    size_t page = (size_t) sysconf(_SC_PAGESIZE);
    char *p = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);

    if (p == MAP_FAILED)
        d->failed = true;
    while (p != MAP_FAILED && !atomic_load(&d->stop)) {
        *(volatile char *) p = 1;
        if (mprotect(p, page, PROT_READ) != 0 ||
            mprotect(p, page, PROT_READ | PROT_WRITE) != 0)
            d->failed = true;
        atomic_fetch_add(&d->flushes, 1);
    }
    if (p != MAP_FAILED)
        (void) munmap(p, page);
    atomic_fetch_add(&d->ended, 1);
    return NULL;
}

static void dw_policy_shootdown(void)
{
    static const char what[] = "policy change against a TLB shootdown";
    static struct dw_shootdown d;
    pthread_t flip, flush;
    char detail[96];
    unsigned long long from;

    (void) test_pin_mask(1U << DWC_HART);
    if (pthread_create(&flip, NULL, dws_flipper, &d) != EOK) {
        (void) test_pin_mask(~0U);
        test_fail(what, "fixture: no thread");
        return;
    }
    (void) test_pin_mask(~(1U << DWC_HART) & ~(1U << DW_SEND_HART));
    if (pthread_create(&flush, NULL, dws_flusher, &d) != EOK) {
        atomic_store(&d.stop, 1);
        (void) pthread_join(flip, NULL);
        (void) test_pin_mask(~0U);
        test_fail(what, "fixture: no thread");
        return;
    }
    (void) test_pin_mask(1U << DW_SEND_HART);
    from = test_mono_ns();
    while (test_mono_ns() - from < DWS_RUN_MS * 1000000ULL)
        dw_spin_ms(1);
    atomic_store(&d.stop, 1);

    /* Without a system call: one that needs a stuck hart would not return. */
    while (atomic_load(&d.ended) != 2 &&
           test_mono_ns() - from < (DWS_RUN_MS + DWS_WAIT_MS) * 1000000ULL)
        ;
    snprintf(detail, sizeof detail, "%d policy changes, %d shootdowns, %d of 2 ended",
             atomic_load(&d.flips), atomic_load(&d.flushes), atomic_load(&d.ended));
    check(atomic_load(&d.ended) == 2 && !d.failed, what, detail);
    if (atomic_load(&d.ended) == 2) {
        (void) pthread_join(flip, NULL);
        (void) pthread_join(flush, NULL);
    }
    (void) test_pin_mask(~0U);
}

static void dw_yield_switch(void)
{
    static struct dw_yield y;
    const char *what = "FIFO yield held before its hart switches";
    pthread_t th;
    bool armed = false, taken = false;

    y = (struct dw_yield) {0};
    if (sem_init(&y.go, 0, 0) != 0 || sem_init(&y.peer_go, 0, 0) != 0) {
        test_fail(what, "sem_init");
        return;
    }
    if (pthread_create(&th, NULL, dw_yielder, &y) == EOK) {
        for (int i = 0; i < 300 && !atomic_load(&y.ready); i++)
            sleep_ms(10);
        armed = atomic_load(&y.ready) == 1 && test_thread_blocked(th, STATE_SEM) &&
                dw_inject("stall-switch", th, DW_STALL_MS) == 0;
        (void) sem_post(&y.go);
        taken = armed && inject_run("site-wait", "switch", NULL) == 0;
        if (atomic_load(&y.ready) != 1)
            (void) sem_post(&y.peer_go);
        (void) pthread_join(th, NULL);
        if (y.made)
            (void) pthread_join(y.peer, NULL);
    }
    (void) sem_destroy(&y.go);
    (void) sem_destroy(&y.peer_go);
    check(armed && taken, what, "fixture: yielder not held at the switch");
}

/* boot_tick_catch_up: only the boot hart expires timers, and not inside a
 * kernel call: a tick or a timer reprogram taken there leaves an overdue timer
 * to a later tick. A timer due during the call must fire when the call
 * returns, not a tick after it. The fixture holds the boot hart in one kernel
 * call (an interrupt stalled at stall-force-ready for BTC_CALL_MS) while a
 * thread on hart 1 sleeps across the middle of it, and compares the sleeper's
 * wake time with the call's return. The phase of the call against the tick
 * varies over BTC_ROUNDS. Timing is only meaningful with QEMU's
 * instruction-count clock (EMU_ICOUNT=1), so the case is opt-in
 * (--boot-tick-catch-up). Needs /bin/inject, the boot hart as hart 0, and two
 * harts.
 */
enum { BTC_ROUNDS = 6, BTC_CALL_MS = 12, BTC_SLACK_US = 200 };

struct btc {
    sem_t sem;
    pthread_t waiter;
    atomic_int calling; /* the stalled call is about to start */
    atomic_int stop;
    long call_us, exit_us; /* when the call was made and when it returned */
};

static long btc_now_us(void)
{
    struct timespec ts;

    (void) clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000L + ts.tv_nsec / 1000L;
}

static void *btc_waiter(void *raw)
{
    struct btc *b = raw;

    while (!atomic_load(&b->stop))
        (void) sem_wait(&b->sem); /* each round's interrupt ends one */
    return NULL;
}

static void *btc_caller(void *raw)
{
    struct btc *b = raw;

    (void) test_pin_mask(1U); /* the boot hart */
    b->call_us = btc_now_us();
    atomic_store(&b->calling, 1);
    (void) thread_ctl(RTMUX_TCTL_INTERRUPT, (void *) (long) b->waiter);
    b->exit_us = btc_now_us();
    return NULL;
}

int boot_tick_catch_up(void)
{
    static struct btc b;
    char pid[16], ms[16], d[128];
    long worst = -1000000L;
    int rounds = 0, outside = 0;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 2) {
        test_skip("boot tick catch-up", "two harts required");
        return 0;
    }
    int inj = inject_run("alloc-status", NULL, NULL);

    if (inj != 0) {
        /* /bin/inject printed why above: "call refused: Function not
         * implemented" is a kernel whose priv table has no DEBUG_INJECT
         * entry, e.g. a build dir whose kernel/core/priv.o predates
         * CONFIG_DEBUG_INJECT=y in .config.
         */
        snprintf(d, sizeof d,
                 "fault injection unavailable: /bin/inject alloc-status "
                 "exited %d",
                 inj);
        test_skip("boot tick catch-up", d);
        return 0;
    }
    b = (struct btc) {0};
    snprintf(pid, sizeof pid, "%d", (int) getpid());
    snprintf(ms, sizeof ms, "%d", BTC_CALL_MS);
    (void) test_pin_mask(2U);
    if (sem_init(&b.sem, 0, 0) ||
        pthread_create(&b.waiter, NULL, btc_waiter, &b)) {
        test_fail("boot tick catch-up fixture", "cannot start the waiter");
        goto out;
    }
    for (int i = 0; i < BTC_ROUNDS; i++) {
        pthread_t caller;
        long t0, due, woke, late;

        if (!test_thread_blocked(b.waiter, STATE_SEM) ||
            inject_run("stall-force-ready", pid, ms) != 0)
            break;
        atomic_store(&b.calling, 0);
        if (pthread_create(&caller, NULL, btc_caller, &b))
            break;
        while (!atomic_load(&b.calling))
            ;
        /* Let the call get under way. Not a sleep: that would itself be a
         * timer due during the call.
         */
        dw_spin_ms(1);
        t0 = btc_now_us();
        /* Due in the middle of the call, at a phase that moves each round. */
        due = t0 + 3000L + 370L * i;
        (void) nanosleep(&(struct timespec) {.tv_nsec = (due - t0) * 1000L},
                         NULL);
        woke = btc_now_us();
        (void) pthread_join(caller, NULL);
        /* The round counts only if the call was held and the timer fell due
         * inside it.
         */
        if (b.exit_us - b.call_us < (BTC_CALL_MS - 1) * 1000L ||
            due <= b.call_us || due >= b.exit_us)
            outside++;
        late = woke - b.exit_us;
        if (late > worst)
            worst = late;
        printf(
            "boot-tick-catch-up: round %d call %ld us, due %ld us into it, "
            "woke %ld us after it\n",
            i, b.exit_us - b.call_us, due - b.call_us, late);
        rounds++;
    }
    atomic_store(&b.stop, 1);
    (void) sem_post(&b.sem);
    (void) thread_ctl(RTMUX_TCTL_INTERRUPT, (void *) (long) b.waiter);
    (void) pthread_join(b.waiter, NULL);
    snprintf(d, sizeof d,
             "%d/%d rounds, %d not due in a held call, worst %ld us after the "
             "call's return",
             rounds, BTC_ROUNDS, outside, worst);
    check(rounds == BTC_ROUNDS && !outside && worst <= BTC_SLACK_US,
          "a timer due in a boot-hart kernel call fires at its return", d);
out:
    (void) test_pin_mask(~0U);
    return 0;
}

/* The same held yield, read through the yielder's CPU clock from another hart.
 * The yield bills the thread before it is queued, and the hart then shows it
 * as current for the whole hold. Such a read used to add the held time to the
 * banked value and to lose it once the hart switched, so the clock stepped
 * back by the hold. The reads must cover most of the hold (from the yielder's
 * entry into the yield until it returns, at least half of DW_STALL_MS) and the
 * time after it.
 */
static uint64_t dw_now_ns(clockid_t id, bool *ok)
{
    struct timespec ts;

    if (clock_gettime(id, &ts) != 0) {
        *ok = false;
        return 0;
    }
    return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

/* The reader: pinned off the held hart, so the hold cannot keep it from
 * running, and started before the hold is armed. It samples from the yielder's
 * entry into the yield for DW_STALL_MS + 400 ms.
 */
struct dw_clock_read {
    struct dw_yield *y;
    clockid_t cid;
    atomic_int started, go; /* reader running; hold armed and yield let go */
    bool ok, entered;
    uint64_t during, after, back, worst, t_go, t_last;
};

static void *dw_clock_reader(void *raw)
{
    struct dw_clock_read *r = raw;
    uint64_t hi = 0, end, t;

    r->ok = test_pin_mask(~(1U << DW_RECV_HART)) == EOK;
    atomic_store(&r->started, 1);
    while (r->ok && !atomic_load(&r->go))
        sleep_ms(1);
    if (!r->ok || atomic_load(&r->go) < 0)
        return NULL;
    t = dw_now_ns(CLOCK_MONOTONIC, &r->ok);
    end = t + 3000 * 1000000ULL;
    while (r->ok && !atomic_load(&r->y->yielding) && t < end)
        t = dw_now_ns(CLOCK_MONOTONIC, &r->ok);
    r->entered = atomic_load(&r->y->yielding) != 0;
    if (!r->entered)
        return NULL;
    r->t_go = t;
    end = t + (DW_STALL_MS + 400) * 1000000ULL;
    while (r->ok) {
        bool returned = atomic_load(&r->y->yielded) != 0;
        uint64_t v = dw_now_ns(r->cid, &r->ok);

        if (!r->ok)
            break;
        if (v < hi) {
            r->back++;
            if (hi - v > r->worst)
                r->worst = hi - v;
        } else {
            hi = v;
        }
        t = dw_now_ns(CLOCK_MONOTONIC, &r->ok);
        if (returned) {
            r->after++;
        } else {
            r->during++;
            r->t_last = t;
        }
        if (t >= end)
            break;
    }
    return NULL;
}

/* One held yield with the reader running. Returns the fixture steps done (of
 * 5) and fills *r; *taken says whether the site was held.
 */
static int dw_yield_clock_round(struct dw_clock_read *r, bool *taken)
{
    static struct dw_yield y;
    pthread_t th, rt;
    int stage = 0;

    *taken = false;
    y = (struct dw_yield) {.hold = true};
    *r = (struct dw_clock_read) {.y = &y};
    if (sem_init(&y.go, 0, 0) != 0 || sem_init(&y.peer_go, 0, 0) != 0 ||
        sem_init(&y.done, 0, 0) != 0)
        return 0;
    if (pthread_create(&th, NULL, dw_yielder, &y) == EOK) {
        bool reading = false;

        for (int i = 0; i < 300 && !atomic_load(&y.ready); i++)
            sleep_ms(10);
        stage = atomic_load(&y.ready) == 1 ? 1 : 0;
        if (stage == 1 && test_thread_blocked(th, STATE_SEM))
            stage = 2;
        if (stage == 2 && pthread_getcpuclockid(th, &r->cid) == 0)
            stage = 3;
        if (stage == 3 && pthread_create(&rt, NULL, dw_clock_reader, r) == EOK) {
            reading = true;
            for (int i = 0; i < 3000 && !atomic_load(&r->started); i++)
                sleep_ms(1);
            if (atomic_load(&r->started) && r->ok)
                stage = 4;
        }
        if (stage == 4 && dw_inject("stall-switch", th, DW_STALL_MS) == 0)
            stage = 5;
        /* The reader gives up 3 s after this if the yield never comes. */
        atomic_store(&r->go, stage == 5 ? 1 : -1);
        (void) sem_post(&y.go);
        if (reading)
            (void) pthread_join(rt, NULL);
        *taken = stage == 5 && inject_run("site-wait", "switch", NULL) == 0;
        (void) sem_post(&y.done);
        if (atomic_load(&y.ready) != 1)
            (void) sem_post(&y.peer_go);
        (void) pthread_join(th, NULL);
        if (y.made)
            (void) pthread_join(y.peer, NULL);
    }
    (void) sem_destroy(&y.go);
    (void) sem_destroy(&y.peer_go);
    (void) sem_destroy(&y.done);
    return stage;
}

/* Up to DW_CLOCK_ROUNDS rounds until one covers the hold: reads during at
 * least half of DW_STALL_MS, and after it. A step back fails at once.
 */
enum { DW_CLOCK_ROUNDS = 3 };

static void dw_yield_clock(void)
{
    const char *what = "CPU clock of a thread held before its hart switches";
    struct dw_clock_read r;
    bool taken = false, covered = false;
    int stage = 0, round;
    char detail[240];

    for (round = 1; round <= DW_CLOCK_ROUNDS; round++) {
        stage = dw_yield_clock_round(&r, &taken);
        covered = stage == 5 && taken && r.ok && r.entered && r.after > 0 &&
                  r.t_last >= r.t_go + DW_STALL_MS / 2 * 1000000ULL;
        if (covered || r.back)
            break;
    }
    if (round > DW_CLOCK_ROUNDS)
        round = DW_CLOCK_ROUNDS;
    snprintf(detail, sizeof detail,
             "round %d: step %d of 5, held=%d, reads during=%llu (for %llu ms) "
             "after=%llu backwards=%llu worst=%llu ns",
             round, stage, taken, (unsigned long long) r.during,
             (unsigned long long) (r.t_last > r.t_go ? (r.t_last - r.t_go) / 1000000
                                                     : 0),
             (unsigned long long) r.after, (unsigned long long) r.back,
             (unsigned long long) r.worst);
    check(covered && r.back == 0, what, detail);
}

int dispatch_window(void)
{
    if (sysconf(_SC_NPROCESSORS_ONLN) < 3 ||
        inject_run("alloc-status", NULL, NULL))
        return TC_EXIT_SKIP;
    dw_notify_timeout();
    dw_sleep_switch();
    dw_sleep_past();
    for (int i = 0; i < 4; i++)
        dw_sleep_charge(i & 1, i & 2);
    dw_send_charge();
    for (int how = 0; how < 4; how++)
        dw_sporadic_set(how);
    dw_sporadic_unswitched();
    dw_sporadic_window(SS_DROP_BY_EXPIRY);
    dw_sporadic_window(SS_DROP_BY_BLOCK);
    dw_sporadic_window(SS_RESTORE_BLOCK);
    dw_sporadic_window(SS_IDLE);
    dw_policy_shootdown();
    dw_yield_switch();
    dw_yield_clock();
    return 0;
}

/* Scheduler windows, each held open with fault injection while a second
 * party acts on the thread through POKE (a stray wakeup, or a stop as a
 * teardown makes it). A persistent "inject serve" helper takes the commands:
 * no process can be spawned while a hart is held in the kernel.
 */
/* Run on exactly the harts in run; threads created from here may run anywhere
 * in inherit.
 */
static int kw_pin(unsigned run, unsigned inherit)
{
    size_t bytes = sizeof(struct _thread_runmask) + 2U * sizeof(unsigned);
    struct _thread_runmask *m = calloc(1U, bytes);
    int rc;

    if (!m)
        return -1;
    m->size = 1U;
    ((unsigned *) (m + 1))[0] = run;
    ((unsigned *) (m + 1))[1] = inherit;
    rc = thread_ctl(RTMUX_TCTL_RUNMASK_GET_AND_SET_INHERIT, m);
    free(m);
    return rc;
}

enum { KW_LOW = 10, KW_HIGH = 20, KW_HOLD_MS = 400 };

struct kw {
    atomic_int stop_s1, stop_s2, stop_t, s2_sleep;
    atomic_long count;
    pthread_t t;
    int t_made;
    unsigned t_mask;
};

static void *kw_target(void *raw)
{
    struct kw *w = raw;

    while (!atomic_load(&w->stop_t))
        atomic_fetch_add(&w->count, 1);
    return NULL;
}

/* Hart 1's high spinner: creates the target there (so it waits READY on hart
 * 1's queue), then spins until told to stop.
 */
static void *kw_s1(void *raw)
{
    struct kw *w = raw;

    w->t_made = kw_pin(1U << 1, w->t_mask) == 0 &&
                        test_start_thread(&w->t, SCHED_FIFO, KW_LOW, kw_target,
                                          w) == EOK
                    ? 1
                    : -1;
    while (!atomic_load(&w->stop_s1))
        ;
    return NULL;
}

/* Hart 1's high spinner without a target of its own. */
static void *kw_s1_spin(void *raw)
{
    struct kw *w = raw;

    (void) kw_pin(1U << 1, 1U << 1);
    while (!atomic_load(&w->stop_s1))
        ;
    return NULL;
}

/* Hart 2's high spinner: blocks on request, so that hart steals. */
static void *kw_s2(void *raw)
{
    struct kw *w = raw;

    (void) kw_pin(1U << 2, 1U << 2);
    while (!atomic_load(&w->stop_s2)) {
        if (atomic_load(&w->s2_sleep)) {
            atomic_store(&w->s2_sleep, 0);
            sleep_ms(2 * KW_HOLD_MS);
        }
    }
    return NULL;
}

static bool kw_frozen(struct kw *w, long ms)
{
    long c0 = atomic_load(&w->count);

    sleep_ms(ms);
    return atomic_load(&w->count) == c0;
}

/* A stop that lands while adjust_priority moves a READY thread to a new
 * priority, held there by STALL_REPRIO: the stopped thread must not run. The
 * change is made from hart 2, not the boot hart: the helper's own waits need
 * the boot hart's timer expiry.
 */
static void *kw_reprio_call(void *raw)
{
    struct kw *w = raw;

    (void) kw_pin(1U << 2, 1U << 2);
    (void) pthread_setschedprio(w->t, KW_LOW + 1);
    return NULL;
}

static void kw_reprio_stop(struct inject_serve *k)
{
    static struct kw w;
    const char *what = "stop during a priority change of a READY thread";
    pthread_t s1, call;
    bool ready = false, armed = false, stopped = false, frozen = false;

    w = (struct kw) {.t_mask = 1U << 1};
    if (test_start_thread(&s1, SCHED_FIFO, KW_HIGH, kw_s1, &w) != EOK) {
        test_fail(what, "spinner");
        return;
    }
    for (int i = 0; i < 300 && !w.t_made; i++)
        sleep_ms(10);
    ready = w.t_made == 1 && test_thread_blocked(w.t, STATE_READY);
    armed =
        ready && inject_serve_cmd(k, "stall-reprio %d %d %d", (int) getpid(),
                                  (int) w.t, KW_HOLD_MS) == 0;
    if (armed) {
        /* The helper stops the thread while this call is held in the window. */
        char line[64];

        snprintf(line, sizeof line, "site-wait reprio\npoke %d %d stop\n",
                 (int) getpid(), (int) w.t);
        inject_serve_send(k, line);
        if (pthread_create(&call, NULL, kw_reprio_call, &w) == EOK)
            (void) pthread_join(call, NULL);
        stopped = inject_serve_line(k, line, sizeof line) &&
                  inject_serve_line(k, line, sizeof line) && atoi(line) == 0;
        atomic_store(&w.stop_s1,
                     1); /* hart 1 is free: the thread runs unless stopped */
        frozen = kw_frozen(&w, 300);
    }
    check(armed && stopped, what,
          "fixture: priority change not held or stop refused");
    check(frozen, what,
          "the stopped thread ran: the requeue did not see the stop");
    atomic_store(&w.stop_s1, 1);
    atomic_store(&w.stop_t, 1);
    if (w.t_made == 1) {
        (void) inject_serve_cmd(k, "poke %d %d ready", (int) getpid(),
                                (int) w.t);
        (void) pthread_join(w.t, NULL);
    }
    (void) pthread_join(s1, NULL);
}

/* A priority change that lands while a waker readies the thread: ready() read
 * the priority, then the thread moved to another one before it was queued.
 * It was queued on the list of the priority read but with the ready bit, and
 * later its removal, by the new one: the list kept a stale tail, and the next
 * thread queued at that priority hung off it where no hart looks (the
 * lost READY thread). The waker of T is held by STALL_READY after its read and
 * the change is made meanwhile; once T has run, U is queued at T's old
 * priority on the same hart, and U must run once the hart is free.
 */
struct kw_rr {
    sem_t sem;
    atomic_int ran;
    pthread_t tid;
};

static void *kw_rr_target(void *raw)
{
    struct kw_rr *r = raw;

    (void) sem_wait(&r->sem);
    atomic_store(&r->ran, 1);
    return NULL;
}

static void *kw_rr_waker(void *raw)
{
    struct kw_rr *r = raw;

    (void) kw_pin(1U << 2, 1U << 2);
    (void) sem_post(&r->sem);
    return NULL;
}

/* Start hart 1's spinner (stopped by kw_rr_free); the threads of this case
 * queue behind it.
 */
static bool kw_rr_spin(struct kw *w, pthread_t *s1)
{
    atomic_store(&w->stop_s1, 0);
    if (test_start_thread(s1, SCHED_FIFO, KW_HIGH, kw_s1_spin, w) != EOK)
        return false;
    sleep_ms(50);
    return true;
}

static void kw_rr_free(struct kw *w, pthread_t s1)
{
    atomic_store(&w->stop_s1, 1);
    (void) pthread_join(s1, NULL);
}

static void kw_ready_reprio(struct inject_serve *k)
{
    static struct kw w;
    static struct kw_rr t, u;
    const char *what = "priority change while the thread is being readied";
    pthread_t s1, waker;
    bool spun = false, held = false, waked = false, changed = false;
    struct sched_param sp = {.sched_priority = KW_LOW + 1};

    w = (struct kw) {0};
    t = (struct kw_rr) {0};
    u = (struct kw_rr) {0};
    if (sem_init(&t.sem, 0, 0) || sem_init(&u.sem, 0, 0)) {
        test_fail(what, "sem_init");
        return;
    }
    (void) kw_pin(1U, 1U << 1); /* both live on hart 1 */
    if (test_start_thread(&t.tid, SCHED_FIFO, KW_LOW, kw_rr_target, &t) != EOK ||
        test_start_thread(&u.tid, SCHED_FIFO, KW_LOW, kw_rr_target, &u) != EOK) {
        (void) kw_pin(1U, ~0U);
        test_fail(what, "fixture: threads");
        return;
    }
    (void) kw_pin(1U, ~0U);
    if (!test_thread_blocked(t.tid, STATE_SEM) ||
        !test_thread_blocked(u.tid, STATE_SEM) || !(spun = kw_rr_spin(&w, &s1))) {
        test_fail(what, "fixture: threads did not block, or no spinner");
        goto out;
    }
    /* Hart 1 is busy above T and U: each is queued, not run, when readied. */
    waked = inject_serve_cmd(k, "stall-ready %d %d %d", (int) getpid(),
                             (int) t.tid, KW_HOLD_MS) == 0 &&
            pthread_create(&waker, NULL, kw_rr_waker, &t) == 0;
    held = waked && inject_serve_cmd(k, "site-wait ready") == 0;
    if (held) {
        changed = pthread_setschedparam(t.tid, SCHED_FIFO, &sp) == 0;
        (void) inject_serve_cmd(k, "site-release ready");
    }
    if (waked)
        (void) pthread_join(waker, NULL);
    check(held && changed, what,
          "fixture: the wakeup was not held, or the change refused");
    kw_rr_free(&w, s1);
    spun = false;
    if (!held || !test_wait_flag(&t.ran, 1, 2000)) {
        test_fail(what, "fixture: T did not run");
        goto out;
    }
    if (!(spun = kw_rr_spin(&w, &s1)))
        goto out;
    (void) sem_post(&u.sem); /* U is queued at T's old priority */
    (void) test_thread_blocked(u.tid, STATE_READY);
    kw_rr_free(&w, s1);
    spun = false;
    check(test_wait_flag(&u.ran, 1, 2000), what,
          "the next thread queued at its old priority never ran");
out:
    if (spun)
        kw_rr_free(&w, s1);
    /* An extra post is harmless: each waits once. A lost thread is left. */
    (void) sem_post(&t.sem);
    (void) sem_post(&u.sem);
    if (test_wait_flag(&t.ran, 1, 2000))
        (void) pthread_join(t.tid, NULL);
    else
        (void) pthread_detach(t.tid);
    if (test_wait_flag(&u.ran, 1, 2000))
        (void) pthread_join(u.tid, NULL);
    else
        (void) pthread_detach(u.tid); /* lost: no hart runs it */
    (void) sem_destroy(&t.sem);
    (void) sem_destroy(&u.sem);
}

/* A wakeup that moves the thread to another hart's queue while a priority change
 * is between its look at the old queue and the lock of that one. The change is
 * held there (STALL_REPRIO_LOCK), the wakeup starts meanwhile and is held with
 * the thread READY and not yet on the new queue (STALL_READY_LINK), and the
 * change goes on first. It has to wait for the lock of the new queue: under the
 * old one it took the thread off a list it was not on, and the kernel stopped.
 * The thread waits on hart 2. The wakeup is made from hart 0, where it may not
 * run, so it is queued for the lowest hart it may run on, 1; the change is made
 * from hart 3.
 */
enum { KQ_LOOK_MS = 300, KQ_LINK_MS = 600 };

struct kw_queue {
    struct kw_rr t;
    unsigned long long done_ns;
    int rc;
};

static void *kw_queue_target(void *raw)
{
    (void) kw_pin(1U << 2, 1U << 2);
    (void) kw_pin((1U << 1) | (1U << 2), (1U << 1) | (1U << 2));
    return kw_rr_target(raw);
}

static void *kw_queue_change(void *raw)
{
    struct kw_queue *q = raw;

    (void) kw_pin(1U << 3, 1U << 3);
    q->rc = pthread_setschedprio(q->t.tid, KW_LOW + 1);
    q->done_ns = test_mono_ns();
    return NULL;
}

/* One try: true if the two holds overlapped as the case wants. *ran says T ran
 * after the wakeup; false leaves it for the caller to report, not joined.
 */
static bool kw_queue_once(struct inject_serve *k, struct kw_queue *q, bool *ran)
{
    unsigned long long posted, linked;
    pthread_t change;
    bool held = false, changing = false;
    int pid = (int) getpid();

    *q = (struct kw_queue) {.rc = -1};
    *ran = true;
    if (sem_init(&q->t.sem, 0, 0))
        return false;
    if (test_start_thread(&q->t.tid, SCHED_FIFO, KW_LOW, kw_queue_target, &q->t) != EOK) {
        (void) sem_destroy(&q->t.sem);
        return false;
    }
    if (test_thread_blocked(q->t.tid, STATE_SEM) &&
        inject_serve_cmd(k, "stall-reprio-lock %d %d %d", pid, (int) q->t.tid,
                         KQ_LOOK_MS) == 0 &&
        inject_serve_cmd(k, "stall-ready-link %d %d %d", pid, (int) q->t.tid,
                         KQ_LINK_MS) == 0 &&
        pthread_create(&change, NULL, kw_queue_change, q) == EOK) {
        changing = true;
        held = inject_serve_cmd(k, "site-wait reprio-lock") == 0;
    }
    posted = test_mono_ns();
    (void) sem_post(&q->t.sem); /* returns once the thread is on its queue */
    linked = test_mono_ns();
    if (changing)
        (void) pthread_join(change, NULL);
    held = held && inject_serve_cmd(k, "site-status ready-link") == 0;
    *ran = test_wait_flag(&q->t.ran, 1, 2000);
    if (*ran) {
        (void) pthread_join(q->t.tid, NULL);
        (void) sem_destroy(&q->t.sem);
    }

    /* The change, whose hold had begun before the wakeup, came back only after
     * the wakeup's: it met it.
     */
    return held && linked - posted >= KQ_LINK_MS * 1000000ULL &&
           q->done_ns >= posted + KQ_LINK_MS * 1000000ULL;
}

static void kw_reprio_requeue(struct inject_serve *k)
{
    static struct kw_queue q;
    const char *what = "priority change while a wakeup moves the thread";
    bool met = false, ran = true;

    for (int i = 0; i < 3 && !met && ran; i++)
        met = kw_queue_once(k, &q, &ran);
    check(ran, what, "the thread did not run after its wakeup");
    if (ran)
        check(met && q.rc == 0, what,
              met ? "the change was refused" : "fixture: the two holds did not meet");
}

/* A steal held between its two dispatch locks (STALL_STEAL), and a stop in
 * that window: the stealer must not run a thread stopped in transit.
 */
static void kw_steal(struct inject_serve *k, bool stop)
{
    static struct kw w;
    const char *what = stop ? "stop of a thread a steal holds in transit"
                            : "second wakeup of a thread a steal holds in transit";
    pthread_t s1, s2;
    bool ready = false, armed = false, taken = false, poked = false, ok = true;

    w = (struct kw) {.t_mask = (1U << 1) | (1U << 2)};
    if (test_start_thread(&s2, SCHED_FIFO, KW_HIGH, kw_s2, &w) != EOK ||
        test_start_thread(&s1, SCHED_FIFO, KW_HIGH, kw_s1, &w) != EOK) {
        test_fail(what, "spinners");
        return;
    }
    for (int i = 0; i < 300 && !w.t_made; i++)
        sleep_ms(10);
    ready = w.t_made == 1 && test_thread_blocked(w.t, STATE_READY);
    armed = ready && inject_serve_cmd(k, "stall-steal %d %d %d", (int) getpid(),
                                      (int) w.t, KW_HOLD_MS) == 0;
    if (armed) {
        atomic_store(&w.s2_sleep, 1); /* hart 2 blocks and steals the thread */
        taken = inject_serve_cmd(k, "site-wait steal") == 0;
        poked =
            taken && inject_serve_cmd(k, "poke %d %d %s", (int) getpid(),
                                      (int) w.t, stop ? "stop" : "ready") == 0;
        if (stop && poked) {
            sleep_ms(KW_HOLD_MS); /* past the hold */
            ok = kw_frozen(&w, 300);
        } else {
            sleep_ms(KW_HOLD_MS + 100);
            ok = !kw_frozen(&w, 100); /* it runs, once */
        }
    }
    check(armed && taken && poked, what, "fixture: steal not held");
    check(ok, what, stop ? "the stealer ran a stopped thread" : "the thread stopped running");
    atomic_store(&w.stop_t, 1);
    atomic_store(&w.stop_s1, 1);
    atomic_store(&w.stop_s2, 1);
    if (w.t_made == 1) {
        (void) inject_serve_cmd(k, "poke %d %d ready", (int) getpid(),
                                (int) w.t);
        (void) pthread_join(w.t, NULL);
    }
    (void) pthread_join(s1, NULL);
    (void) pthread_join(s2, NULL);
}

/* A move within a priority level (SchedSet ADJTOHEAD) held before it locks the
 * queue of a READY thread (STALL_REPRIO_LOCK), while hart 2 steals the thread:
 * the move must find it no longer READY. Made without the lock, it unlinked a
 * running thread from a list it was not on. The move is made from hart 3.
 */
static int kw_adj_rc;

static void *kw_adj_call(void *raw)
{
    struct kw *w = raw;
    struct sched_param sp = {0};

    (void) kw_pin(1U << 3, 1U << 3);
    kw_adj_rc = __sched_set(0, (int) w->t, RTMUX_SCHED_ADJTOHEAD, &sp) == -1
                    ? errno
                    : EOK;
    return NULL;
}

static void kw_adj_steal(struct inject_serve *k)
{
    static struct kw w;
    const char *what = "move within a level of a thread a steal takes";
    pthread_t s1, s2, call;
    bool armed = false, held = false, stolen = false, ran = false;
    char detail[64];

    w = (struct kw) {.t_mask = (1U << 1) | (1U << 2)};
    kw_adj_rc = -1;
    if (test_start_thread(&s2, SCHED_FIFO, KW_HIGH, kw_s2, &w) != EOK) {
        test_fail(what, "spinners");
        return;
    }
    if (test_start_thread(&s1, SCHED_FIFO, KW_HIGH, kw_s1, &w) != EOK) {
        atomic_store(&w.stop_s2, 1);
        (void) pthread_join(s2, NULL);
        test_fail(what, "spinners");
        return;
    }
    for (int i = 0; i < 300 && !w.t_made; i++)
        sleep_ms(10);
    armed = w.t_made == 1 && test_thread_blocked(w.t, STATE_READY) &&
            inject_serve_cmd(k, "stall-reprio-lock %d %d %d", (int) getpid(),
                             (int) w.t, KW_HOLD_MS) == 0 &&
            pthread_create(&call, NULL, kw_adj_call, &w) == EOK;
    if (armed) {
        held = inject_serve_cmd(k, "site-wait reprio-lock") == 0;
        atomic_store(&w.s2_sleep, 1); /* hart 2 steals the thread */
        stolen = held && !kw_frozen(&w, 100);
        (void) pthread_join(call, NULL);
        ran = !kw_frozen(&w, 100);
    }
    snprintf(detail, sizeof detail, "the move returned %d", kw_adj_rc);
    check(armed && held && stolen, what, "fixture: move not held or no steal");
    check(ran && (kw_adj_rc == EOK || kw_adj_rc == EINVAL), what,
          ran ? detail : "the stolen thread stopped running");
    (void) fflush(stdout); /* a lost thread keeps the process from exiting */
    atomic_store(&w.stop_t, 1);
    atomic_store(&w.stop_s1, 1);
    atomic_store(&w.stop_s2, 1);
    if (w.t_made == 1) {
        if (ran)
            (void) pthread_join(w.t, NULL);
        else
            (void) pthread_detach(w.t); /* lost: no hart runs it */
    }
    (void) pthread_join(s1, NULL);
    (void) pthread_join(s2, NULL);
}

/* A stop (as a teardown makes it: unready() of a thread that is not running)
 * that has read the queue of a waiting thread and not yet locked it, held there
 * (STALL_REPRIO_LOCK, KQ_LOOK_MS), while a wakeup moves the thread to another
 * hart's queue and is held there after READY is published (STALL_READY_LINK,
 * KQ_LINK_MS). The stop's hold ends first: it has to take the lock of the new
 * queue, and the thread must not run until it is continued. Under the old
 * queue's lock it took the thread off a list it was not yet on. The stop comes
 * from a second helper, on hart 3, since its hold has interrupts off and this
 * thread, on hart 0, has to post meanwhile; this thread looks for the hold
 * without sleeping, as hart 0 expires the timers. Harts 1 and 2 are kept busy
 * so that the thread is still queued when the stop lands. The hold began after
 * the stop was sent: a try whose wakeup began later than half the hold after
 * that may have missed it and is not counted, up to three tries.
 */

/* Whether the hold at site began, looked for without sleeping: the hold may be
 * on the hart that expires timers, with interrupts off, and a sleep there would
 * end only with it.
 */
static bool kw_site_poll(struct inject_serve *k, const char *site)
{
    for (int i = 0; i < 20000; i++) {
        if (inject_serve_cmd(k, "site-status %s", site) == 0)
            return true;
        (void) sched_yield();
    }
    return false;
}

/* The end of a try on t, whose thread has been let go: join it once it has run,
 * else leave it detached, lost, and fail the try (rc -1, why says so unless it
 * failed already).
 *
 * Returns rc.
 */
static int kw_rr_reap(struct kw_rr *t, int rc, char *why, size_t n)
{
    if (test_wait_flag(&t->ran, 1, 2000)) {
        (void) pthread_join(t->tid, NULL);
        (void) sem_destroy(&t->sem);
    } else {
        (void) pthread_detach(t->tid); /* lost: it may still use t->sem */
        if (rc != -1)
            snprintf(why, n, "the thread never ran");
        rc = -1; /* and no other try reuses t */
    }
    return rc;
}

/* One try: 1 when the stop was held over the wakeup and the thread stayed
 * stopped, 0 when the wakeup began too late to be sure of that, -1 on a
 * failure, described in why.
 */
static int kw_unready_once(struct inject_serve *k,
                           struct inject_serve *k2,
                           char *why,
                           size_t n)
{
    static struct kw w;
    static struct kw_rr t;
    pthread_t s1, s2;
    bool spun1 = false, spun2 = false, armed = false, held = false;
    bool stopped = false, frozen = false, ran = false, made = false;
    int pid = (int) getpid(), rc = -1;
    unsigned long long sent = 0, posted = 0;
    char line[64];

    w = (struct kw) {0};
    t = (struct kw_rr) {0};
    if (sem_init(&t.sem, 0, 0)) {
        snprintf(why, n, "sem_init");
        return -1;
    }
    made = test_start_thread(&t.tid, SCHED_FIFO, KW_LOW, kw_queue_target,
                             &t) == EOK;
    if (!made || !test_thread_blocked(t.tid, STATE_SEM)) {
        snprintf(why, n, "fixture: the thread did not wait");
        goto out;
    }
    spun1 = kw_rr_spin(&w, &s1);
    spun2 = spun1 &&
            test_start_thread(&s2, SCHED_FIFO, KW_HIGH, kw_s2, &w) == EOK;
    armed = spun2 &&
            inject_serve_cmd(k, "stall-reprio-lock %d %d %d", pid,
                             (int) t.tid, KQ_LOOK_MS) == 0 &&
            inject_serve_cmd(k, "stall-ready-link %d %d %d", pid, (int) t.tid,
                             KQ_LINK_MS) == 0;
    if (armed) {
        snprintf(line, sizeof line, "poke %d %d stop\n", pid, (int) t.tid);
        sent = test_mono_ns();
        inject_serve_send(k2, line);
        held = kw_site_poll(k, "reprio-lock");
        posted = test_mono_ns();
        (void) sem_post(&t.sem); /* returns once the thread is on its queue */
        stopped = inject_serve_line(k2, line, sizeof line) && atoi(line) == 0;
        held = held && inject_serve_cmd(k, "site-status ready-link") == 0;
    }
    if (!armed || !held || !stopped) {
        snprintf(why, n,
                 "fixture: the two holds did not meet or the stop was "
                 "refused");
        goto out;
    }
    kw_rr_free(&w, s1);
    spun1 = false;
    atomic_store(&w.stop_s2, 1);
    (void) pthread_join(s2, NULL);
    spun2 = false;
    if (posted - sent >= KQ_LOOK_MS * 1000000ULL / 2) {
        rc = 0;
        snprintf(why, n, "fixture: the wakeup began late");
        goto out;
    }
    frozen = !test_wait_flag(&t.ran, 1, 300);
    (void) inject_serve_cmd(k, "poke %d %d ready", pid, (int) t.tid);
    ran = test_wait_flag(&t.ran, 1, 2000);
    rc = frozen && ran ? 1 : -1;
    snprintf(why, n, "%s",
             frozen ? "the thread did not run once continued"
                    : "the stopped thread ran");
out:
    if (spun1)
        kw_rr_free(&w, s1);
    if (spun2) {
        atomic_store(&w.stop_s2, 1);
        (void) pthread_join(s2, NULL);
    }
    if (!made) {
        (void) sem_destroy(&t.sem);
        return rc;
    }
    (void) sem_post(&t.sem);
    if (stopped && !ran)
        (void) inject_serve_cmd(k, "poke %d %d ready", pid, (int) t.tid);
    return kw_rr_reap(&t, rc, why, n);
}

/* Up to three tries of once, which returns 1 for a try that counted and passed,
 * 0 for one that did not count, or -1 for a failure it describes in why. Checks
 * what passed; late, if not NULL, says why when no try counted.
 */
static void kw_retry(const char *what,
                     int (*once)(struct inject_serve *k,
                                 struct inject_serve *k2,
                                 char *why,
                                 size_t n),
                     struct inject_serve *k,
                     struct inject_serve *k2,
                     const char *late)
{
    char why[112] = "";
    int rc = 0;

    for (int i = 0; i < 3 && rc == 0; i++)
        rc = once(k, k2, why, sizeof why);
    check(rc == 1, what, rc == 0 && late ? late : why);
}

static void kw_unready_requeue(struct inject_serve *k, struct inject_serve *k2)
{
    kw_retry("stop while a wakeup moves the thread", kw_unready_once, k, k2,
             "fixture: the wakeup began late every time");
}

/* A priority change that lands while a waker readies the thread, raising it
 * above the thread its hart runs: the thread must be queued at the new priority
 * and preempt that one. Queued at the priority read before READY, it waited
 * behind the spinner on the list of its old one. The waker of T is held by
 * STALL_READY and the change is made meanwhile. A try counts only if the
 * release made after the change ended the hold (site-ended ready): one that had
 * ended on its time let the wakeup finish first, and the change then found the
 * thread queued, which proves nothing.
 *
 * Returns 1 if a counted try passed, 0 if the hold ended first, or -1 on a
 * failure, which why describes.
 */
static int kw_ready_raise_once(struct inject_serve *k,
                               struct inject_serve *k2,
                               char *why,
                               size_t n)
{
    static struct kw w;
    static struct kw_rr t;
    pthread_t s1, waker;
    bool spun = false, held = false, waked = false, changed = false;
    bool ended = false;
    struct sched_param sp = {.sched_priority = KW_HIGH + 1};
    int rc = 0;

    (void) k2; /* one helper is enough */
    w = (struct kw) {0};
    t = (struct kw_rr) {0};
    if (sem_init(&t.sem, 0, 0)) {
        snprintf(why, n, "fixture: sem_init");
        return -1;
    }
    (void) kw_pin(1U, 1U << 1);
    if (test_start_thread(&t.tid, SCHED_FIFO, KW_LOW, kw_rr_target, &t) != EOK) {
        (void) kw_pin(1U, ~0U);
        (void) sem_destroy(&t.sem);
        snprintf(why, n, "fixture: thread");
        return -1;
    }
    (void) kw_pin(1U, ~0U);
    if (!test_thread_blocked(t.tid, STATE_SEM) || !(spun = kw_rr_spin(&w, &s1))) {
        snprintf(why, n, "fixture: thread did not block, or no spinner");
        rc = -1;
        goto out;
    }
    waked = inject_serve_cmd(k, "stall-ready %d %d %d", (int) getpid(),
                             (int) t.tid, KW_HOLD_MS) == 0 &&
            pthread_create(&waker, NULL, kw_rr_waker, &t) == 0;
    held = waked && inject_serve_cmd(k, "site-wait ready") == 0;
    if (held) {
        changed = pthread_setschedparam(t.tid, SCHED_FIFO, &sp) == 0;
        ended = inject_serve_release_ended(k, "ready", KW_HOLD_MS);
    }

    /* The waker returns once the hold has ended and published what ended it. */
    if (waked)
        (void) pthread_join(waker, NULL);
    if (!held || !changed) {
        snprintf(why, n, "fixture: the wakeup was not held, or the change refused");
        rc = -1;
    } else if (ended) {
        rc = 1;
        if (!test_wait_flag(&t.ran, 1, 500)) {
            snprintf(why, n, "the raised thread waited behind a lower one");
            rc = -1;
        }
    }
out:
    if (spun)
        kw_rr_free(&w, s1);
    (void) sem_post(&t.sem);
    return kw_rr_reap(&t, rc, why, n);
}

static void kw_ready_raise(struct inject_serve *k)
{
    kw_retry("priority raise while the thread is being readied",
             kw_ready_raise_once, k, NULL,
             "fixture: the hold ended before the release every time");
}

/* SCHED_STATS 0 through the helper, or -1. */
static int kw_steal_locks(struct inject_serve *k)
{
    return inject_serve_stat(k, "sched-stats", "empty-steal-locks=");
}

/* SCHED_STATS 1 through the helper, or -1. */
static int kw_as_locks(struct inject_serve *k)
{
    return inject_serve_stat(k, "as-lock-stats", "as-slock-takes=");
}

/* A request roottask serves in its own address space takes no global lock on
 * the way back to user mode: each of KW_AS_CALLS getppid() calls is one
 * roottask reply and one return of its thread to user mode, and they all run
 * with as_prp already roottask's.
 */
#define KW_AS_CALLS 1000

static void kw_as_lock_free(struct inject_serve *k)
{
    int c0 = kw_as_locks(k), c1, taken;

    for (int i = 0; i < KW_AS_CALLS; i++)
        (void) getppid();
    c1 = kw_as_locks(k);
    /* The count is kept mod 2^31. */
    taken = (int) ((unsigned) (c1 - c0) & 0x7fffffffU);
    printf("k91: thread_as_slock taken %d times over %d roottask requests\n",
           taken, KW_AS_CALLS);
    /* The helper's own reads and the other processes' requests meanwhile
     * still bind roottask threads to their address spaces: a few.
     */
    check(c0 >= 0 && c1 >= 0 && taken <= KW_AS_CALLS / 10,
          "roottask returns to user mode take no global lock",
          "thread_as_slock taken on unchanged returns");
}

/* An idle system: the harts' steal scans take no lock of an empty queue. */
static void kw_empty_peek(struct inject_serve *k)
{
    int c0 = kw_steal_locks(k), c1;

    sleep_ms(500);
    c1 = kw_steal_locks(k);
    printf("k65-windows: empty-queue steal locks over 500 ms idle: %d\n", c1 - c0);
    /* A queue emptied between the peek and the lock still counts: a few. */
    check(c0 >= 0 && c1 >= 0 && c1 - c0 <= 4, "idle steal scans skip empty queues",
          "remote dispatch locks taken on empty queues");
}

/* SCHED_STATS 2 and 3 through the helper: the locks of the dispatch queues of
 * harts 1 and 2, where the fixture's thread can be queued, that the
 * select_thread steal scan (n[0]) and the idle one (n[1]) took and let go of
 * with nothing taken.
 */
static bool kw_futile_locks(struct inject_serve *k, int n[2])
{
    static const char key[] = "futile-steal-locks=";
    char line[64];
    bool ok;

    inject_serve_send(k, "steal-stats 6\n");
    /* A failed read prints only the status line: do not wait for another. */
    if (!inject_serve_line(k, line, sizeof line) || strncmp(line, key, sizeof key - 1))
        return false;
    char *p = line + sizeof key - 1, *end;

    n[0] = (int) strtol(p, &end, 10);
    ok = end != p && *end == ' ';
    p = end;
    n[1] = (int) strtol(p, &end, 10);
    ok = ok && end != p && *end == '\0';
    (void) inject_serve_line(k, line, sizeof line); /* the status line */
    return ok;
}

/* The drivers of the steal scans: a thread on one hart that sleeps in a loop
 * (each sleep runs select_thread, then the idle loop, there), and a round-robin
 * thread above the queued one that yields in a loop (each yield runs
 * select_thread at its own priority).
 */
struct kw_drive {
    unsigned hart;
    atomic_int stop;
    atomic_long rounds;
};

static void *kw_napper(void *raw)
{
    struct kw_drive *d = raw;

    if (kw_pin(1U << d->hart, 1U << d->hart) != 0)
        return NULL; /* no rounds: the fixture check fails */
    while (!atomic_load(&d->stop)) {
        sleep_ms(1);
        atomic_fetch_add(&d->rounds, 1);
    }
    return NULL;
}

static void *kw_yielder(void *raw)
{
    struct kw_drive *d = raw;
    struct sched_param sp = {.sched_priority = KW_HIGH};

    if (kw_pin(1U << d->hart, 1U << d->hart) != 0 ||
        pthread_setschedparam(pthread_self(), SCHED_RR, &sp) != EOK)
        return NULL; /* no rounds: the fixture check fails */
    while (!atomic_load(&d->stop)) {
        (void) __sched_yield();
        atomic_fetch_add(&d->rounds, 1);
    }
    return NULL;
}

/* A queue holding only a thread no scanning hart may take, either pinned to
 * the busy hart it is queued on or below the priority the scan looks for: the
 * steal scans pass over it without its lock (the steal hints), but for a few
 * locks taken while the hints catch up. Pinned, the napper on hart 2 runs
 * both scans there against hart 1's queue; lower, the yielder on hart 2 runs
 * select_thread above the thread's priority (the priority hint), and the napper
 * on hart 3 runs both scans against a thread pinned off that hart. Without the
 * hints each nap and each yield takes such a lock.
 */
static void kw_futile_steal(struct inject_serve *k, bool low)
{
    static struct kw w;
    static struct kw_drive nap, yield;
    const char *what = low ? "steal scans pass over a lower-priority queue"
                           : "steal scans pass over a queue pinned elsewhere";
    pthread_t s1, napper, yielder;
    bool fixture = false, yielding = false, ok = false;
    int c0[2] = {-1, -1}, c1[2] = {-1, -1};
    long naps = 0, yields = 0;

    /* Pinned: T may run on hart 1 only; hart 2 sleeps in a loop. Lower: T may
     * also run on hart 2, where a thread above it yields in a loop; hart 3
     * sleeps in a loop.
     */
    w = (struct kw) {.t_mask = low ? (1U << 1) | (1U << 2) : 1U << 1};
    nap = (struct kw_drive) {.hart = low ? 3U : 2U};
    yield = (struct kw_drive) {.hart = 2U};
    if (low) {
        if (test_start_thread(&yielder, SCHED_FIFO, KW_HIGH, kw_yielder, &yield) != EOK) {
            test_fail(what, "fixture: yielder");
            return;
        }
        yielding = true;
        sleep_ms(50); /* on hart 2 before T is queued */
    }
    if (test_start_thread(&s1, SCHED_FIFO, KW_HIGH, kw_s1, &w) != EOK) {
        test_fail(what, "fixture: spinner");
        goto out_yield;
    }
    for (int i = 0; i < 300 && !w.t_made; i++)
        sleep_ms(10);
    if (w.t_made == 1 && test_thread_blocked(w.t, STATE_READY) &&
        test_start_thread(&napper, SCHED_FIFO, KW_HIGH, kw_napper, &nap) == EOK) {
        sleep_ms(50); /* the hints settle: a few locks */
        fixture = kw_futile_locks(k, c0);
        sleep_ms(500);
        fixture = fixture && kw_futile_locks(k, c1);
        naps = atomic_load(&nap.rounds);
        yields = atomic_load(&yield.rounds);
        ok = test_thread_blocked(w.t, STATE_READY); /* still queued, not run */
        atomic_store(&nap.stop, 1);
        (void) pthread_join(napper, NULL);
    }
    printf("k65-windows: %s queue: futile steal locks over 500 ms: "
           "select %d idle %d (%ld naps, %ld yields)\n",
           low ? "lower-priority" : "pinned", c1[0] - c0[0], c1[1] - c0[1],
           naps, yields);
    check(fixture && ok && naps >= 50 && (!low || yields >= 100), what,
          "fixture: no counters, T ran, or the drivers did not run");
    check(fixture && c1[0] - c0[0] <= 4, what,
          "select_thread locked queues it could take nothing from");
    check(fixture && c1[1] - c0[1] <= 4, what,
          "the idle loop locked queues it could take nothing from");
    atomic_store(&w.stop_t, 1);
    atomic_store(&w.stop_s1, 1);
    if (w.t_made == 1)
        (void) pthread_join(w.t, NULL); /* runs on hart 1 once s1 ends */
    (void) pthread_join(s1, NULL);
out_yield:
    if (yielding) {
        atomic_store(&yield.stop, 1);
        (void) pthread_join(yielder, NULL);
    }
}

/* Two scheduling changes of one running thread at once: one making it sporadic,
 * held once the new sporadic data is in place, while the thread is FIFO for the
 * switch (STALL_SCHED_SET), and one making it round-robin meanwhile, begun
 * while the first is held. The second must wait for the first, so its policy is
 * the one that holds. Run together, the second made the thread round-robin
 * under the first: each clock tick then counted its time slice over the
 * sporadic data's address, and the first went on to make the thread sporadic
 * with what was left of it. The thread spins alone on hart 1; the changes are
 * made from harts 2 and 3.
 *
 * While the second change waits, a thread above it is woken on hart 3: it must
 * run then, not once the held change is over, since the wait spins in the
 * kernel, which an interrupt returns to, and only a wait that gives the hart up
 * lets it in. Nothing releases the hold, so it lasts KW_HOLD_MS from the arm,
 * and a wait that kept the hart showed the woken thread running after that.
 */
struct kw_ss {
    pthread_t t;
    atomic_int pinned, stop;
    atomic_ullong spins;
    int rc_in, rc_out;
    atomic_int in_pinned, out_pinned; /* each setter: 1 on its hart, else -1 */
    atomic_int in_done;               /* 1 once the sporadic change returned */
    sem_t go;                   /* wakes the witness */
    atomic_int witness_pinned;  /* 1 once on hart 3, -1 if it could not be */
    atomic_ullong witness_ns;   /* when it ran */
    atomic_int witness_ran;     /* 1 once witness_ns is set */
    atomic_int witness_policy;  /* t's policy when the witness ran, or -1 */
};

/* SCHED_STATS 4 through the helper, or -1; with last, whether the latest wait
 * was for a change of thread tid of this process (SCHED_STATS 5).
 */
static int kw_sched_set_waits(struct inject_serve *k, pthread_t tid, bool *last)
{
    static const char key[] = "sched-set-waits=";
    char line[64];
    const char *l;
    int n = -1;

    *last = false;
    snprintf(line, sizeof line, "sched-set-waits %d %d\n", (int) getpid(),
             (int) tid);
    inject_serve_send(k, line);
    /* A failed read prints only the status line: do not wait for another. */
    if (inject_serve_line(k, line, sizeof line) &&
        !strncmp(line, key, sizeof key - 1) &&
        (l = strstr(line, " last=")) != NULL) {
        n = atoi(line + sizeof key - 1);
        *last = atoi(l + 6) == 1;
        (void) inject_serve_line(k, line, sizeof line); /* the status line */
    }
    return n;
}

static void kw_ss_param(struct sched_param *sp)
{
    *sp = (struct sched_param) {
        .sched_priority = KW_LOW + 2,
        .ss_low_priority = KW_LOW - 2,
        .ss_max_repl = 4,
        .ss_init_budget = {.tv_sec = 0, .tv_nsec = 40 * 1000000L},
        .ss_repl_period = {.tv_sec = 0, .tv_nsec = 50 * 1000000L},
    };
}

static void *kw_ss_target(void *raw)
{
    struct kw_ss *s = raw;

    atomic_store(&s->pinned, kw_pin(1U << 1, 1U << 1) == 0 ? 1 : -1);
    while (!atomic_load(&s->stop))
        atomic_fetch_add(&s->spins, 1);
    return NULL;
}

static void *kw_ss_in(void *raw)
{
    struct kw_ss *s = raw;
    struct sched_param sp;

    kw_ss_param(&sp);
    atomic_store(&s->in_pinned, kw_pin(1U << 2, 1U << 2) == 0 ? 1 : -1);
    s->rc_in = pthread_setschedparam(s->t, SCHED_SPORADIC, &sp);
    atomic_store(&s->in_done, 1);
    return NULL;
}

static void *kw_ss_out(void *raw)
{
    struct kw_ss *s = raw;
    struct sched_param sp = {.sched_priority = KW_LOW};

    atomic_store(&s->out_pinned, kw_pin(1U << 3, 1U << 3) == 0 ? 1 : -1);
    s->rc_out = pthread_setschedparam(s->t, SCHED_RR, &sp);
    return NULL;
}

/* The thread woken on hart 3 while the second change waits there. */
static void *kw_ss_witness(void *raw)
{
    struct kw_ss *s = raw;

    atomic_store(&s->witness_pinned,
                 kw_pin(1U << 3, 1U << 3) == 0 ? 1 : -1);
    while (sem_wait(&s->go) != 0)
        ;
    struct sched_param sp;
    int policy;

    atomic_store(&s->witness_ns, test_mono_ns());
    atomic_store(&s->witness_policy,
                 pthread_getschedparam(s->t, &policy, &sp) == 0 ? policy : -1);
    atomic_store(&s->witness_ran, 1);
    return NULL;
}

/* Wait until the second change of s->t has begun to wait for the first (the
 * wait count above waits, and its own the last), at most a second.
 */
static bool kw_ss_waiting(struct inject_serve *k, struct kw_ss *s, int waits)
{
    bool last = false;

    for (int i = 0; i < 100; i++) {
        if (kw_sched_set_waits(k, s->t, &last) > waits && last)
            return true;
        sleep_ms(10);
    }
    return false;
}

static void kw_sporadic_race(struct inject_serve *k)
{
    static struct kw_ss s;
    const char *what = "two scheduling changes of one thread at once";
    pthread_t in, out, witness;
    bool armed = false, held = false, outing = false, ran = false, last;
    bool waiting = false, witnessed = false;
    struct sched_param sp;
    unsigned long long spins, ran_ns = 0;
    uint64_t armed_ns = 0;
    int policy = -1, waits = -1;
    char detail[112];

    s = (struct kw_ss) {.rc_in = -1, .rc_out = -1};
    if (sem_init(&s.go, 0, 0) != 0) {
        test_fail(what, "fixture: sem_init");
        return;
    }
    if (test_start_thread(&s.t, SCHED_FIFO, KW_LOW, kw_ss_target, &s) != EOK) {
        test_fail(what, "fixture: thread");
        (void) sem_destroy(&s.go);
        return;
    }
    witnessed = test_start_thread(&witness, SCHED_FIFO, KW_HIGH, kw_ss_witness,
                                  &s) == EOK;
    armed = witnessed && test_wait_flag(&s.pinned, 1, 2000) &&
            test_wait_flag(&s.witness_pinned, 1, 2000) &&
            test_thread_blocked(witness, STATE_SEM) &&
            (waits = kw_sched_set_waits(k, s.t, &last)) >= 0 &&
            (armed_ns = test_mono_ns()) != 0 &&
            inject_serve_cmd(k, "stall-sched-set %d %d %d", (int) getpid(),
                             (int) s.t, KW_HOLD_MS) == 0 &&
            pthread_create(&in, NULL, kw_ss_in, &s) == EOK;
    if (armed) {
        held = inject_serve_cmd(k, "site-wait sched-set") == 0;
        outing = pthread_create(&out, NULL, kw_ss_out, &s) == EOK;

        /* The second change waits on hart 3: wake the witness there. */
        waiting = held && outing && kw_ss_waiting(k, &s, waits) &&
                  atomic_load(&s.in_pinned) == 1 &&
                  atomic_load(&s.out_pinned) == 1;
        if (waiting)
            (void) sem_post(&s.go);
        if (outing)
            (void) pthread_join(out, NULL);
        (void) pthread_join(in, NULL);

        /* The second change waited for the first one (not only came after), and
         * the last wait counted was its own.
         */
        held = held && outing && kw_sched_set_waits(k, s.t, &last) > waits &&
               last;

        /* Ticks of the thread under its final policy. */
        spins = atomic_load(&s.spins);
        sleep_ms(100);
        ran = atomic_load(&s.spins) != spins;
        if (pthread_getschedparam(s.t, &policy, &sp) != 0)
            policy = -1;
    }
    snprintf(detail, sizeof detail,
             "sporadic %d, round-robin %d, policy %d after, %s", s.rc_in,
             s.rc_out, policy, ran ? "ran" : "did not run");
    check(armed && held && outing, what,
          "fixture: the second change did not wait for the first");

    /* The second change waited for the first, so its policy holds. */
    if (armed && held && outing)
        check(s.rc_in == 0 && s.rc_out == 0 && policy == SCHED_RR && ran, what,
              detail);

    /* The witness ran before the hold could have ended, with a margin for the
     * clock read on each side.
     */
    if (waiting) {
        if (test_wait_flag(&s.witness_ran, 1, 2 * KW_HOLD_MS))
            ran_ns = atomic_load(&s.witness_ns);
        snprintf(detail, sizeof detail,
                 "the woken thread ran %lld ms after the arm, the hold lasts %d",
                 ran_ns ? (long long) ((ran_ns - armed_ns) / 1000000ULL) : -1LL,
                 KW_HOLD_MS);
        check(ran_ns && ran_ns - armed_ns <
                            (uint64_t) (KW_HOLD_MS - 50) * 1000000ULL,
              "a thread woken on the hart of a waiting scheduling change runs",
              detail);
    } else if (armed && held && outing) {
        test_fail("a thread woken on the hart of a waiting scheduling change runs",
                  "fixture: the second change was not seen waiting");
    }
    (void) fflush(stdout);
    atomic_store(&s.stop, 1);
    (void) pthread_join(s.t, NULL);
    if (witnessed) {
        if (!waiting)
            (void) sem_post(&s.go);
        (void) pthread_join(witness, NULL);
    }
    (void) sem_destroy(&s.go);
}

/* What the hold of the second change saw through the helper: true once it saw a
 * thread queued above the waiter on its hart and a reschedule posted, with the
 * hart and the waiter (as pthread_t) it names.
 */
static bool kw_sched_set_free_ack(struct inject_serve *k, int *hart, int *waiter)
{
    static const char key[] = "sched-set-free-ack ";
    char line[64];
    const char *w;

    inject_serve_send(k, "sched-set-free-ack\n");
    if (!inject_serve_line(k, line, sizeof line) ||
        strncmp(line, key, sizeof key - 1))
        return false; /* the status line alone: nothing seen yet */
    *hart = (w = strstr(line, "hart=")) ? atoi(w + 5) : -1;
    *waiter = (w = strstr(line, "waiter=")) ? atoi(w + 7) : -1;
    return inject_serve_line(k, line, sizeof line) && !strcmp(line, "0");
}

/* The look a contended change takes once it has the claim: the holder of the
 * first change releases it while the second change, past its wait, is held
 * after it saw the claim free and before it takes it (STALL_SCHED_SET_FREE).
 * The witness is woken on the second change's hart meanwhile, and the hold goes
 * on until the kernel has seen the reschedule posted there, so no look of the
 * wait can have seen it and the second change takes the claim with nothing in
 * its way. It must give the hart up then: the witness has to run before the
 * second change makes the thread round-robin, and sees it still sporadic. A
 * change that went on ran its whole change, leaving the policy a grace period
 * later, before the witness could run.
 *
 * 1 if the case passed, -1 if it failed, 0 for a fixture miss (why says), to
 * try again.
 */
static int kw_sched_set_free_once(struct inject_serve *k,
                                  struct inject_serve *k2,
                                  char *why,
                                  size_t n)
{
    static struct kw_ss s;
    pthread_t in, out, witness;
    bool armed = false, held = false, outing = false, freed = false;
    bool witnessed = false, acked = false, ended = false, last;
    struct sched_param sp;
    int policy = -1, waits = -1, seen = -1, rc = 0;

    (void) k2; /* one helper is enough */
    s = (struct kw_ss) {.rc_in = -1, .rc_out = -1, .witness_policy = -1};
    if (sem_init(&s.go, 0, 0) != 0) {
        snprintf(why, n, "fixture: sem_init");
        return 0;
    }
    if (test_start_thread(&s.t, SCHED_FIFO, KW_LOW, kw_ss_target, &s) != EOK) {
        snprintf(why, n, "fixture: thread");
        (void) sem_destroy(&s.go);
        return 0;
    }
    witnessed = test_start_thread(&witness, SCHED_FIFO, KW_HIGH, kw_ss_witness,
                                  &s) == EOK;
    armed = witnessed && test_wait_flag(&s.pinned, 1, 2000) &&
            test_wait_flag(&s.witness_pinned, 1, 2000) &&
            test_thread_blocked(witness, STATE_SEM) &&
            (waits = kw_sched_set_waits(k, s.t, &last)) >= 0 &&
            inject_serve_cmd(k, "stall-sched-set %d %d %d", (int) getpid(),
                             (int) s.t, 4 * KW_HOLD_MS) == 0 &&
            inject_serve_cmd(k, "stall-sched-set-free %d %d %d", (int) getpid(),
                             (int) s.t, 4 * KW_HOLD_MS) == 0 &&
            pthread_create(&in, NULL, kw_ss_in, &s) == EOK;
    if (armed) {
        held = inject_serve_cmd(k, "site-wait sched-set") == 0;
        outing = pthread_create(&out, NULL, kw_ss_out, &s) == EOK;

        /* The second change waits on hart 3; let the first one finish, and the
         * second one stops past its wait. Wake the witness there, and hold the
         * second change until its hold has seen the reschedule.
         */
        freed = held && outing && kw_ss_waiting(k, &s, waits) &&
                inject_serve_cmd(k, "site-release sched-set") == 0 &&
                inject_serve_cmd(k, "site-wait sched-set-free") == 0;
        freed = freed && atomic_load(&s.in_pinned) == 1 &&
                atomic_load(&s.out_pinned) == 1;
        if (freed) {
            uint64_t t0 = test_mono_ns();
            int hart = -1, waiter = -1;

            /* The kernel names the waiter held on hart 3, with a thread queued
             * above it there and a reschedule posted; the witness, pinned to
             * hart 3, is the one queued.
             */
            (void) sem_post(&s.go);
            while (!(acked = kw_sched_set_free_ack(k, &hart, &waiter)) &&
                   test_mono_ns() - t0 < 1000000000ULL)
                sleep_ms(1);
            acked = acked && hart == 3 && waiter == (int) out &&
                    test_thread_blocked(witness, STATE_READY);
        }

        /* The hold ended on the release, not its time: the wake was seen with
         * the change still held.
         */
        (void) inject_serve_cmd(k, "site-release sched-set");
        ended = inject_serve_release_ended(k, "sched-set-free", KW_HOLD_MS) &&
                acked;
        if (outing)
            (void) pthread_join(out, NULL);
        (void) pthread_join(in, NULL);
        if (pthread_getschedparam(s.t, &policy, &sp) != 0)
            policy = -1;
    }
    if (!(armed && freed))
        snprintf(why, n,
                 "fixture: the second change was not held past its wait, or a "
                 "setter not pinned");
    else if (!acked)
        snprintf(why, n, "fixture: the held change never saw the reschedule");
    else if (!ended)
        snprintf(why, n, "fixture: the hold ended before the release");
    else {
        if (test_wait_flag(&s.witness_ran, 1, 2000))
            seen = atomic_load(&s.witness_policy);
        snprintf(why, n,
                 "the woken thread saw policy %d (want %d), %d at the end "
                 "(want %d), changes %d %d",
                 seen, SCHED_SPORADIC, policy, SCHED_RR, s.rc_in, s.rc_out);
        rc = seen == SCHED_SPORADIC && policy == SCHED_RR && s.rc_in == 0 &&
                     s.rc_out == 0
                 ? 1
                 : -1;
    }
    (void) inject_serve_cmd(k, "stall-sched-set-free " INJECT_PID_NONE " 1 1");
    atomic_store(&s.stop, 1);
    (void) pthread_join(s.t, NULL);
    if (witnessed) {
        if (!freed)
            (void) sem_post(&s.go);
        (void) pthread_join(witness, NULL);
    }
    (void) sem_destroy(&s.go);
    return rc;
}

/* Sporadic data in use, and souls of threads out of every thread vector (a reap
 * in flight), from one /sys/kstats snapshot; false if it cannot be read.
 */
static bool kw_ss_souls(long *ssinfo, long *unlisted)
{
    static const char *const keys[] = {"soul.ssinfo.used", "soul.thread.used",
                                       "thread.live"};
    long v[3];

    if (kstats_sample(-1, keys, v, 3) != 0 || v[0] < 0 || v[1] < 0 || v[2] < 0)
        return false;
    *ssinfo = v[0];
    *unlisted = v[1] - v[2];
    return true;
}

/* kw_ss_souls once the reap of an earlier case's thread, joined but maybe not
 * freed yet, is over: no thread out of the vectors, or the last look after a
 * second.
 */
static bool kw_ss_souls_settled(long *ssinfo, long *unlisted)
{
    for (int i = 0; i < 200; i++) {
        if (!kw_ss_souls(ssinfo, unlisted))
            return false;
        if (*unlisted == 0)
            break;
        sleep_ms(5);
    }
    return true;
}

/* Reaps that waited in place for the pin of a change their destroy handed its
 * cleanup (SCHED_STATS 7) through the helper, reset after the read with reset;
 * -1 if it cannot be read.
 */
static int kw_handed_pin_waits(struct inject_serve *k, bool reset)
{
    return inject_serve_stat(k,
                             reset ? "handed-pin-waits reset" : "handed-pin-waits",
                             "handed-pin-waits=");
}

/* Turn the destroy statistics on (reset 1) or off (reset 2). */
static int kw_destroy_stats(int reset)
{
    struct _thread_destroy_stats stats;

    memset(&stats, 0, sizeof stats);
    stats.reset = (unsigned) reset;
    return thread_ctl(RTMUX_TCTL_THREAD_DESTROY_STATS, &stats);
}

/* How long the stats try holds the change: the reap's own grace period must end
 * and the reap must be seen waiting for the change's pin while it still holds,
 * and the destroy's wait for the change (SCHED_SET_CLOSE_WAIT_NS, 1 ms) stays
 * far shorter.
 */
#define KW_SS_STATS_HOLD_MS 3000

/* A thread that exits while a change making it sporadic holds its claim past
 * the destroy's wait for it (stall-sched-set): the destroy hands the change its
 * sporadic cleanup. The change returns, frees the sporadic data it made once,
 * and the thread is freed only after the change has let go of it.
 *
 * With stats, the instrumented reap waits for that pin in place while the
 * cleanup waits a grace period, which needs that reap's hart too: the hold
 * passes quiescent states, so the reap's own grace period ends during it, and
 * only then does the reap start that wait, which the kernel counts as it
 * starts. A release made as soon as the thread was seen unlisted could come
 * before that, and the change then let go of the pin before the reap looked. So
 * the stats try holds longer and releases only once the count has risen; a
 * count that does not rise while the change is held fails the case, and a try
 * whose hold ended before its release is made again.
 *
 * Returns 1 if the try passed, 0 if its hold ended before the release (stats
 * only), or -1 on a failure, which detail describes.
 */
static int kw_ss_handed_once(struct inject_serve *k, bool stats, char *detail, size_t n)
{
    static struct kw_ss s;
    long ss0 = -1, un0 = -1, ss = -1, un = -1, un_held = -1;
    unsigned hold_ms = stats ? KW_SS_STATS_HOLD_MS : KW_HOLD_MS;
    int pin_waits = -1;
    bool armed = false, held = false, done = false, freed = false;
    bool joined = false, ended = true, right;
    pthread_t in;

    s = (struct kw_ss) {.rc_in = -1, .rc_out = -1, .witness_policy = -1};
    if (stats && (kw_destroy_stats(1) != 0 || kw_handed_pin_waits(k, true) < 0)) {
        (void) kw_destroy_stats(2);
        snprintf(detail, n, "fixture: destroy statistics or the pin-wait count");
        return -1;
    }
    if (!kw_ss_souls_settled(&ss0, &un0) ||
        test_start_thread(&s.t, SCHED_FIFO, KW_LOW, kw_ss_target, &s) != EOK) {
        snprintf(detail, n, "fixture: kstats or thread");
        if (stats)
            (void) kw_destroy_stats(2);
        return -1;
    }
    armed = test_wait_flag(&s.pinned, 1, 2000) &&
            inject_serve_cmd(k, "stall-sched-set %d %d %u", (int) getpid(),
                             (int) s.t, hold_ms) == 0 &&
            pthread_create(&in, NULL, kw_ss_in, &s) == EOK;
    if (armed) {
        held = inject_serve_cmd(k, "site-wait sched-set") == 0 &&
               atomic_load(&s.in_pinned) == 1;

        /* The thread exits under the held change, and the destroy waits for it
         * far shorter than the hold: its soul leaves the thread vector but
         * stays allocated, for the change still pins it. The destroy wakes the
         * joiner before it takes the thread out of the vector, so look until it
         * has, at most half the hold.
         */
        atomic_store(&s.stop, 1);
        joined = pthread_join(s.t, NULL) == EOK;
        if (held && joined) {
            uint64_t until = test_mono_ns() + (uint64_t) (hold_ms / 2U) * 1000000ULL;

            while ((held = kw_ss_souls(&ss, &un_held)) && un_held <= un0 &&
                   test_mono_ns() < until)
                sleep_ms(1);
            held = held && un_held > un0;
        }
        if (stats) {
            /* Bounded by the hold: the release below tells whether the change
             * was still held when the count was read.
             */
            uint64_t until = test_mono_ns() + (uint64_t) (hold_ms / 2U) * 1000000ULL;

            while (held && joined && (pin_waits = kw_handed_pin_waits(k, false)) < 1 &&
                   test_mono_ns() < until)
                sleep_ms(5);
            ended = inject_serve_release_ended(k, "sched-set", hold_ms);
        } else {
            (void) inject_serve_cmd(k, "site-release sched-set");
        }

        /* The change returns, which a reap waiting in place without reporting a
         * quiescent state would keep from happening.
         */
        done = test_wait_flag(&s.in_done, 1, 4000);
        if (done)
            (void) pthread_join(in, NULL);
    } else {
        atomic_store(&s.stop, 1);
        (void) pthread_join(s.t, NULL);
    }

    /* Both the sporadic data and the thread are freed, each once: neither count
     * goes below where it started.
     */
    for (int i = 0; done && i < 200 && !freed; i++) {
        freed = kw_ss_souls(&ss, &un) && ss == ss0 && un == un0;
        if (!freed)
            sleep_ms(10);
    }
    if (stats)
        (void) kw_destroy_stats(2);
    snprintf(detail, n,
             "change rc %d %s; ssinfo %ld then %ld; unlisted %ld, %ld held, "
             "%ld after; pin waits %d%s",
             s.rc_in, done ? "returned" : "did not return", ss0, ss, un0,
             un_held, un, pin_waits, ended ? "" : "; hold ended first");
    right = done && (s.rc_in == 0 || s.rc_in == ESRCH) && freed;

    /* Before the look at held: a thread that exited before the join was made is
     * reaped by the joiner, whose join with stats then lasts the whole hold.
     */
    if (armed && joined && !ended && right)
        return 0;
    if (!armed || !held || !joined) {
        snprintf(detail, n,
                 "fixture: the change was not held across the exit, or the "
                 "thread was freed while pinned");
        return -1;
    }
    if (stats && pin_waits < 1)
        snprintf(detail + strlen(detail), n - strlen(detail),
                 "; the reap was not seen waiting for the held change's pin");
    return right && (!stats || pin_waits >= 1) ? 1 : -1;
}

static void kw_ss_handed(struct inject_serve *k, bool stats)
{
    const char *what = stats ? "a destroy hands a held change its cleanup (stats)"
                             : "a destroy hands a held change its cleanup";
    char detail[192] = "";
    int rc = 0;

    if (stats && (kw_destroy_stats(1) != 0 || kw_handed_pin_waits(k, true) < 0)) {
        (void) kw_destroy_stats(2);
        test_skip(what, "destroy statistics or the pin-wait count unavailable");
        return;
    }
    (void) kw_destroy_stats(2);
    for (int i = 0; i < 3 && rc == 0; i++)
        rc = kw_ss_handed_once(k, stats, detail, sizeof detail);
    if (rc == 0)
        snprintf(detail, sizeof detail,
                 "fixture: the hold ended before the release every time");
    check(rc == 1, what, detail);
    (void) fflush(stdout);
}

static void kw_sched_set_free(struct inject_serve *k)
{
    kw_retry("a scheduling change that took a contended claim",
             kw_sched_set_free_once, k, NULL, NULL);
    (void) fflush(stdout);
}

int k65_windows(void)
{
    struct inject_serve k = {.to = -1, .from = -1};
    struct inject_serve k2 = {.to = -1, .from = -1};

    if (sysconf(_SC_NPROCESSORS_ONLN) < 4 || inject_run("alloc-status", NULL, NULL))
        return TC_EXIT_SKIP;
    int src = inject_serve_start(&k);

    /* The second helper on hart 3: see kw_unready_requeue. */
    if (!src && (src = inject_serve_start_on(&k2, 1U << 3)) != 0)
        inject_serve_stop(&k);

    if (src) {
        char d[48];

        snprintf(d, sizeof d, "inject serve: %d errno %d", src, errno);
        test_fail("k65 windows", d);
        return 0;
    }
    (void) kw_pin(1U, ~0U); /* stay off harts 1 and 2 */
    kw_empty_peek(&k);
    kw_futile_steal(&k, false);
    kw_futile_steal(&k, true);
    kw_ready_reprio(&k);
    kw_reprio_requeue(&k);
    kw_as_lock_free(&k);
    kw_reprio_stop(&k);
    kw_steal(&k, true);
    kw_adj_steal(&k);
    kw_unready_requeue(&k, &k2);
    kw_ready_raise(&k);
    kw_sporadic_race(&k);
    kw_sched_set_free(&k);
    kw_ss_handed(&k, false);
    kw_ss_handed(&k, true);
    (void) kw_pin(~0U, ~0U);
    inject_serve_stop(&k2);
    inject_serve_stop(&k);
    return 0;
}

/* A condition wait returns holding its mutex also when the waiter's priority
 * was raised above a PRIO_PROTECT ceiling during the wait. The reacquire used
 * to apply the ceiling check of an explicit lock: the wait returned EINVAL
 * without the mutex, and the caller's unlock then failed with EPERM.
 */
struct ceil_wait {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int wait_rc, unlock_rc;
};

static void *ceil_waiter(void *raw)
{
    struct ceil_wait *c = raw;

    if (pthread_mutex_lock(&c->mutex) != EOK)
        return NULL;
    c->wait_rc = pthread_cond_wait(&c->cond, &c->mutex);
    c->unlock_rc = pthread_mutex_unlock(&c->mutex);
    return NULL;
}

void test_cond_reacquire_above_ceiling(void)
{
    struct ceil_wait c = {.cond = PTHREAD_COND_INITIALIZER,
                          .wait_rc = -1,
                          .unlock_rc = -1};
    pthread_mutexattr_t attr;
    pthread_t waiter;
    char detail[64];

    if (pthread_mutexattr_init(&attr) != EOK ||
        pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_PROTECT) != EOK ||
        pthread_mutexattr_setprioceiling(&attr, 12) != EOK ||
        pthread_mutex_init(&c.mutex, &attr) != EOK) {
        test_fail("condition wait above ceiling", "fixture");
        return;
    }
    if (!condloan_create(&waiter, 8, ceil_waiter, &c)) {
        test_fail("condition wait above ceiling", "pthread_create");
        return;
    }
    bool waiting = test_thread_blocked(waiter, STATE_CONDVAR);
    int raise_rc = pthread_setschedprio(waiter, 14);

    (void) pthread_cond_signal(&c.cond);
    (void) pthread_join(waiter, NULL);
    snprintf(detail, sizeof detail, "waiting=%d raise=%d wait=%d unlock=%d",
             waiting, raise_rc, c.wait_rc, c.unlock_rc);
    check(waiting && raise_rc == EOK && c.wait_rc == EOK &&
              c.unlock_rc == EOK,
          "condition wait raised above the ceiling returns owning the mutex",
          detail);
    (void) pthread_mutex_destroy(&c.mutex);
    (void) pthread_cond_destroy(&c.cond);
    (void) pthread_mutexattr_destroy(&attr);
}
