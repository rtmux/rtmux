/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct vm_fd_precheck_stats {
    uint64_t hold_segments, hold_ticks, hold_max_ticks, hold_clock_backwards;
};
static struct vm_fd_precheck_stats fdmem_precheck_stats;
static unsigned fdmem_hold_seq;
static uint64_t fdmem_hold_start;
static int fdmem_hold_active;
static pthread_mutex_t fdmem_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fdmem_condvar = PTHREAD_COND_INITIALIZER;
static _Atomic uint64_t fake_ticks;
static int ready;
#define CHECK(condition) do { \
    if (!(condition)) { fputs("check: " #condition "\n", stderr); abort(); } \
} while (0)
#define CRASHCHECK(condition) do { \
    if (condition) { fputs("crashcheck: " #condition "\n", stderr); abort(); } \
} while (0)
static uint64_t fdmem_time_ticks(void)
{
    return atomic_load_explicit(&fake_ticks, memory_order_relaxed);
}
static int fake_close(int fd);
#define close fake_close
#define CONFIG_INSTRUMENTATION 1
#define __riscv 1
#include "fdmem-segments.inc"

static void *wake_waiter(void *arg)
{
    (void)arg;
    CHECK(pthread_mutex_lock(&fdmem_mutex) == 0);
    atomic_store_explicit(&fake_ticks, 1000, memory_order_relaxed);
    ready = 1;
    CHECK(pthread_cond_signal(&fdmem_condvar) == 0);
    CHECK(pthread_mutex_unlock(&fdmem_mutex) == 0);
    return NULL;
}

static void *probe_close(void *arg)
{
    int *result = arg;
    *result = pthread_mutex_trylock(&fdmem_mutex);
    if (*result == 0)
        CHECK(pthread_mutex_unlock(&fdmem_mutex) == 0);
    return NULL;
}

static int fake_close(int fd)
{
    pthread_t thread;
    int result = -1;
    CHECK(fd == 42);
    CHECK(fdmem_hold_active == 0);
    CHECK(pthread_create(&thread, NULL, probe_close, &result) == 0);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(result == 0);
    atomic_store_explicit(&fake_ticks, 1000, memory_order_relaxed);
    return 0;
}

static void check_segments(unsigned expected)
{
    CHECK(fdmem_precheck_stats.hold_ticks == 95);
    CHECK(fdmem_precheck_stats.hold_segments == expected);
    CHECK(fdmem_precheck_stats.hold_max_ticks == 50);
    CHECK(fdmem_precheck_stats.hold_clock_backwards == 0);
    CHECK(fdmem_hold_active == 0);
    CHECK(fdmem_hold_seq == expected * 2);
}

int main(int argc, char **argv)
{
    pthread_t worker;
    unsigned waits = 0;
    CHECK(argc == 2);
    atomic_store_explicit(&fake_ticks, 10, memory_order_relaxed);
    fdmem_lock();
    atomic_store_explicit(&fake_ticks, 40, memory_order_relaxed);
    if (strcmp(argv[1], "wait") == 0) {
        CHECK(pthread_create(&worker, NULL, wake_waiter, NULL) == 0);
        do {
            fdmem_wait();
            waits++;
        } while (!ready);
        CHECK(pthread_join(worker, NULL) == 0);
    } else if (strcmp(argv[1], "close") == 0) {
        fdmem_test_cleaner_close(42);
        waits = 1;
    } else {
        CHECK(strcmp(argv[1], "backwards") == 0);
        atomic_store_explicit(&fake_ticks, 5, memory_order_relaxed);
        fdmem_unlock();
        CHECK(fdmem_precheck_stats.hold_segments == 1);
        CHECK(fdmem_precheck_stats.hold_ticks == 0);
        CHECK(fdmem_precheck_stats.hold_clock_backwards == 1);
        CHECK(fdmem_precheck_stats.hold_max_ticks == 0);
        CHECK(fdmem_hold_seq == 2);
        CHECK(fdmem_hold_active == 0);
        puts("fdmem segment backwards clock: PASS");
        return 0;
    }
    atomic_store_explicit(&fake_ticks, 1010, memory_order_relaxed);
    fdmem_unlock();
    atomic_store_explicit(&fake_ticks, 1020, memory_order_relaxed);
    fdmem_lock();
    atomic_store_explicit(&fake_ticks, 1070, memory_order_relaxed);
    fdmem_unlock();
    atomic_store_explicit(&fake_ticks, 1080, memory_order_relaxed);
    fdmem_lock();
    atomic_store_explicit(&fake_ticks, 1085, memory_order_relaxed);
    fdmem_unlock();
    check_segments(waits + 3);
    printf("fdmem segment split %s: PASS\n", argv[1]);
    return 0;
}
