/*
 * Run roottask's mapped-file open holds under real threads.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The protocol is roottask's (servers/roottask/mem/vm-fd-hold.c); this file
 * plays the openers with a pthread mutex and condvar in place of fdmem's. Each
 * opener takes its hold first, as mem_map_fd does before it asks the server,
 * and the scenario starts only once every hold is in. A scenario that does not
 * finish within the watchdog's time is a deadlock: two failing openers once
 * waited for each other's hold that way, each waiting to be the only one.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "vm-fd-hold.h"

#define NFD 8
#define WATCHDOG_SEC 5

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static struct vm_fd_holds holds;
static void *objects[NFD]; /* the fd vector */
static int closed[NFD];
static int in;   /* holds taken, for the start barrier */
static int done; /* openers finished */
static int failures;
static const char *scenario;

#define CHECK(cond, what)                                                \
    do {                                                                 \
        if (!(cond)) {                                                   \
            printf("FAIL %s: %s (line %d)\n", scenario, what, __LINE__); \
            failures++;                                                  \
        }                                                                \
    } while (0)

static void o_lock(void)
{
    pthread_mutex_lock(&mutex);
}

static void o_unlock(void)
{
    pthread_mutex_unlock(&mutex);
}

static void o_wait(void)
{
    pthread_cond_wait(&cond, &mutex);
}

static void o_wake(void)
{
    pthread_cond_broadcast(&cond);
}

static void *o_lookup(int fd)
{
    return objects[fd];
}

static void o_close(int fd)
{
    __atomic_add_fetch(&closed[fd], 1, __ATOMIC_RELAXED);
}

static const struct vm_fd_hold_ops ops = {
    .lock = o_lock,
    .unlock = o_unlock,
    .wait = o_wait,
    .wake = o_wake,
    .lookup = o_lookup,
    .close = o_close,
};

enum role { FAIL, FAIL_FOUND, HOLD };

struct opener {
    enum role role;
    int fd;
    int expected; /* holds in before the scenario starts */
    void *got;
};

/* Take a hold, as mem_map_fd's entry does, and wait until all are in. */
static void take_hold(const struct opener *op)
{
    o_lock();
    holds.open++;
    in++;
    o_wake();
    while (in < op->expected)
        o_wait();
    o_unlock();
}

static void finish(void)
{
    o_lock();
    done++;
    o_wake();
    o_unlock();
}

static void *opener(void *arg)
{
    struct opener *op = arg;

    take_hold(op);
    switch (op->role) {
    case FAIL:
    case FAIL_FOUND:
        o_lock();
        op->got = vm_fd_hold_fail(&holds, &ops, op->fd);
        if (op->got) {
            /* mem_map_fd goes on with the object and drops the hold later. */
            o_unlock();
            vm_fd_hold_release(&holds, &ops);
        }
        break;
    case HOLD: {
        /* A live open still at the server while the failures start. */
        struct timespec ts = {0, 20 * 1000 * 1000};

        nanosleep(&ts, NULL);
        vm_fd_hold_release(&holds, &ops);
        break;
    }
    }
    finish();
    return NULL;
}

static void run(const char *name, struct opener *ops_list, int n)
{
    pthread_t tid[NFD];
    struct timespec deadline;

    scenario = name;
    in = done = 0;
    for (int i = 0; i < NFD; i++) {
        objects[i] = NULL;
        closed[i] = 0;
    }
    holds.open = holds.failing = holds.close = 0;
    for (int i = 0; i < n; i++) {
        ops_list[i].expected = n;
        ops_list[i].got = NULL;
        if (ops_list[i].role == FAIL_FOUND)
            objects[ops_list[i].fd] = &objects[ops_list[i].fd];
        if (pthread_create(&tid[i], NULL, opener, &ops_list[i]) != 0) {
            perror("pthread_create");
            exit(2);
        }
    }

    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += WATCHDOG_SEC;
    o_lock();
    while (done < n) {
        if (pthread_cond_timedwait(&cond, &mutex, &deadline) == ETIMEDOUT) {
            printf(
                "FAIL %s: openers deadlocked (%d of %d done, open %u "
                "failing %u)\n",
                name, done, n, holds.open, holds.failing);
            exit(1);
        }
    }
    o_unlock();
    for (int i = 0; i < n; i++)
        pthread_join(tid[i], NULL);

    CHECK(holds.open == 0, "a hold was left in");
    CHECK(holds.failing == 0, "a failing count was left");
    CHECK(holds.close == 0, "a close was left in flight");
    for (int i = 0; i < n; i++) {
        const struct opener *op = &ops_list[i];

        if (op->role == FAIL) {
            CHECK(op->got == NULL, "a failed open found an object");
            CHECK(closed[op->fd] == 1,
                  "a failed open's fd was not closed once");
        } else if (op->role == FAIL_FOUND) {
            CHECK(op->got == objects[op->fd],
                  "the object made meanwhile was lost");
            CHECK(closed[op->fd] == 0, "an fd an object holds was closed");
        }
    }
}

int main(void)
{
    struct opener two_fail[] = {{FAIL, 1, 0, NULL}, {FAIL, 2, 0, NULL}};
    struct opener four_fail[] = {{FAIL, 1, 0, NULL},
                                 {FAIL, 2, 0, NULL},
                                 {FAIL, 3, 0, NULL},
                                 {FAIL, 4, 0, NULL}};
    struct opener fail_and_live[] = {{FAIL, 1, 0, NULL}, {HOLD, 0, 0, NULL}};
    struct opener mixed[] = {{FAIL, 1, 0, NULL},
                             {FAIL_FOUND, 2, 0, NULL},
                             {HOLD, 0, 0, NULL},
                             {FAIL, 3, 0, NULL}};

    for (int round = 0; round < 50; round++) {
        run("two failing openers", two_fail, 2);
        run("four failing openers", four_fail, 4);
        run("a failing opener and a live one", fail_and_live, 2);
        run("failing, found and live openers", mixed, 4);
    }
    if (failures) {
        printf("vm-fd-hold: %d failure(s)\n", failures);
        return 1;
    }
    printf("vm-fd-hold: failing openers never wait on each other\n");
    return 0;
}
