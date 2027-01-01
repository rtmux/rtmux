/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * own-malloc: a program that defines functions libc.so also defines
 * (docs/porting.md). Its allocator is weak in libc, so it serves libc's calls
 * as well and can free what strdup returns. Its strtol is not weak in libc, so
 * it serves the program's calls and not atoi's. Exit status: 0 for that, 1 when
 * the program's own call did not reach its malloc, 2 when strdup's did not, 3
 * when strdup's memory was wrong or its free did not reach the program's free,
 * 4 when the program's call did not reach its strtol, 5 when atoi's did.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define ALIGN 16

static _Alignas(ALIGN) char arena[64 * 1024];
static size_t arena_used;
static void *last_freed;

/* Blocks are never reused; the header before each holds its size. */
static void *take(size_t align, size_t n)
{
    uintptr_t at = (uintptr_t) arena + arena_used + ALIGN;

    at = (at + align - 1) & ~(uintptr_t) (align - 1);
    if (at - (uintptr_t) arena > sizeof arena ||
        n > sizeof arena - (at - (uintptr_t) arena))
        return NULL;
    arena_used = at - (uintptr_t) arena + ((n + ALIGN - 1) & ~(size_t) (ALIGN - 1));
    ((size_t *) at)[-1] = n;
    return (void *) at;
}

static bool in_arena(const void *p)
{
    return (uintptr_t) p - (uintptr_t) arena < sizeof arena;
}

void *malloc(size_t n)
{
    return take(ALIGN, n);
}

void free(void *p)
{
    last_freed = p;
}

void *calloc(size_t count, size_t n)
{
    if (n && count > SIZE_MAX / n)
        return NULL;
    return malloc(count * n); /* the arena starts zeroed */
}

void *realloc(void *p, size_t n)
{
    void *q = malloc(n);

    if (p && q) {
        size_t had = ((size_t *) p)[-1];

        memcpy(q, p, had < n ? had : n);
        free(p);
    }
    return q;
}

int posix_memalign(void **out, size_t align, size_t n)
{
    void *p = take(align < ALIGN ? ALIGN : align, n);

    if (!p)
        return ENOMEM;
    *out = p;
    return 0;
}

long strtol(const char *s, char **end, int base)
{
    (void) s;
    (void) end;
    (void) base;
    return -1;
}

int main(void)
{
    char *own = malloc(32), *copy;

    if (!in_arena(own))
        return 1;
    copy = strdup("copy");
    if (!in_arena(copy))
        return 2;
    if (strcmp(copy, "copy") != 0)
        return 3;
    last_freed = NULL;
    free(copy);
    if (!in_arena(last_freed))
        return 3;
    if (strtol("7", NULL, 10) != -1)
        return 4;
    return atoi("7") == 7 ? 0 : 5;
}
