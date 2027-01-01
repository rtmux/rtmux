/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * malloc-stats-test.c - the allocator counters read through
 * __rtmux_mallocstats: allocations, frees, bytes in use, peak and failures,
 * and the backing requests read by __rtmux_mallocstats_morecore.
 *
 * The sizes are exact for this allocator: a small block is a power-of-two
 * bucket less its 8-byte header, and a mapped block (128 KiB and up) is the
 * page-rounded mapping less 16 bytes. tests/host/test-malloc-stats.c runs the
 * same checks against malloc-core.c on the host, and adds threads.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <spawn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "test.h"
#include "test-util.h"

static struct __rtmux_mallocstats snap(void)
{
    struct __rtmux_mallocstats s;

    __rtmux_mallocstats(&s);
    return s;
}

/* Usable size of a small request. */
static unsigned long long bucket(size_t n)
{
    size_t amt = 8;

    while (n > amt - 8)
        amt <<= 1;
    return amt - 8;
}

/* A program with its own allocator (own-malloc.c gives the exit codes). */
static void test_own_malloc(void)
{
    static const char name[] = "a program's allocator serves libc too";
    char *argv[] = {"own-malloc", NULL};
    char detail[64];
    int status = -1, rc;
    pid_t pid;

    rc = posix_spawn(&pid, "/bin/own-malloc", NULL, NULL, argv, test_initial_envp);
    if (rc != 0) {
        test_fail(name, strerror(rc));
        return;
    }
    (void) test_waitpid(pid, &status);
    snprintf(detail, sizeof detail, "probe status %#x", status);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, name, detail);
}

void test_malloc_stats(void)
{
    struct __rtmux_mallocstats a, b, c;
    void *p, *q, *v[32];
    unsigned long long hold = 0;

    check(__rtmux_mallocstats(NULL) == -1 && errno == EINVAL,
          "__rtmux_mallocstats(NULL) fails with EINVAL", "no error for NULL");

    a = snap();
    p = malloc(24);
    b = snap();
    check(b.allocs == a.allocs + 1 && b.frees == a.frees &&
              b.bytes_in_use == a.bytes_in_use + bucket(24) && b.failed == a.failed,
          "malloc(24) counts one allocation of its bucket", "wrong counters after malloc");
    free(p);
    c = snap();
    check(c.frees == b.frees + 1 && c.bytes_in_use == a.bytes_in_use &&
              c.bytes_peak >= b.bytes_in_use,
          "free returns the bytes and keeps the peak", "wrong counters after free");

    a = snap();
    p = calloc(10, 10);
    q = realloc(p, 1000);
    b = snap();
    check(p && q && b.allocs == a.allocs + 2 && b.frees == a.frees + 1 &&
              b.bytes_in_use == a.bytes_in_use + bucket(1000),
          "calloc then a moving realloc: two allocations and one free", "wrong counters");
    free(q);

    a = snap();
    for (int i = 0; i < 32; i++) {
        v[i] = malloc(100);
        hold += bucket(100);
    }
    b = snap();
    for (int i = 0; i < 32; i++)
        free(v[i]);
    c = snap();
    check(b.bytes_peak >= a.bytes_in_use + hold && c.bytes_in_use == a.bytes_in_use &&
              c.bytes_peak == b.bytes_peak && c.allocs - a.allocs == 32 &&
              c.frees - a.frees == 32,
          "32 blocks held then freed: peak stays, use returns", "wrong counters");

    a = snap();
    p = malloc(300 * 1024);
    b = snap();
    free(p);
    c = snap();
    check(p && b.allocs == a.allocs + 1 && b.bytes_in_use >= a.bytes_in_use + 300 * 1024 &&
              c.bytes_in_use == a.bytes_in_use && c.frees == a.frees + 1,
          "a mapped block is counted and returned", "wrong counters for a large block");

    {
        unsigned long long m0 = __rtmux_mallocstats_morecore(), m1;

        int got;

        p = malloc(300 * 1024);
        got = p != NULL; /* p is indeterminate once freed */
        m1 = __rtmux_mallocstats_morecore();
        free(p);
        check(got && m1 == m0 + 1 && __rtmux_mallocstats_morecore() == m1,
              "a mapped block is one backing request and its free none",
              "wrong backing request count for a large block");
        p = malloc(24);
        free(p);
        m0 = __rtmux_mallocstats_morecore();
        for (int i = 0; i < 32; i++)
            v[i] = malloc(24);
        m1 = __rtmux_mallocstats_morecore();
        for (int i = 0; i < 32; i++)
            free(v[i]);
        check(m1 - m0 <= 1, "32 small blocks take at most one chunk",
              "small blocks asked for backing more than once");
    }

    a = snap();
    errno = 0;
    p = malloc(SIZE_MAX);
    b = snap();
    check(p == NULL && errno == ENOMEM && b.failed == a.failed + 1 && b.allocs == a.allocs &&
              b.bytes_in_use == a.bytes_in_use,
          "a failed malloc sets ENOMEM, is counted and changes nothing else",
          "wrong counters or errno after failure");

    errno = 0;
    p = calloc(SIZE_MAX / 2, 4);
    check(p == NULL && errno == ENOMEM, "a calloc whose size overflows sets ENOMEM",
          "no ENOMEM from calloc");
    q = malloc(16);
    errno = 0;
    p = realloc(q, SIZE_MAX);
    check(p == NULL && errno == ENOMEM, "a failed realloc sets ENOMEM", "no ENOMEM from realloc");
    free(q);

    /* A pointer malloc never returned is a caller error: EINVAL, counted as a
     * failed request, and nothing else moves.
     */
    {
        static char junk[128];

        a = snap();
        errno = 0;
        p = realloc(junk + 64, 100);
        b = snap();
        check(p == NULL && errno == EINVAL && b.failed == a.failed + 1 && b.allocs == a.allocs &&
                  b.frees == a.frees && b.bytes_in_use == a.bytes_in_use,
              "realloc of an invalid pointer sets EINVAL and is counted",
              "wrong errno or counters for an invalid pointer");
    }

    a = snap();
    free(NULL);
    b = snap();
    check(!memcmp(&a, &b, sizeof a), "free(NULL) counts nothing", "counters moved");

    test_own_malloc();
}
