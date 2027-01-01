/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * RTMux libc — malloc/free/calloc/realloc wrappers
 *
 * Thin wrappers around the FreeBSD-derived __crt_* allocator. This keeps the
 * POSIX namespace separate from the allocator internals. They are weak so that
 * a program's own set serves libc's calls too: memory that libc allocates for
 * its caller, as strdup does, is the program's to free.
 */

#include <stddef.h>
#include <errno.h>
#include "malloc-core.h"

/* POSIX.1-2024: a request that cannot be satisfied sets errno to ENOMEM. A
 * zero-size request may return NULL without being a failure.
 */
static void *nomem(void *p, int failed_request)
{
    if (!p && failed_request)
        errno = ENOMEM;
    return p;
}

__attribute__((weak)) void *malloc(size_t size)
{
    return nomem(__crt_malloc(size), size != 0);
}

__attribute__((weak)) void free(void *ptr)
{
    __crt_free(ptr);
}

__attribute__((weak)) void *calloc(size_t nmemb, size_t size)
{
    return nomem(__crt_calloc(nmemb, size), nmemb != 0 && size != 0);
}

/* A pointer that malloc did not return is a caller error, not a shortage. It is
 * recognized by the block header in front of it not being the allocator's, so
 * the diagnosis is best effort: POSIX leaves such a pointer undefined, and one
 * that is unmapped, or whose header happens to look valid, is not caught.
 */
__attribute__((weak)) void *realloc(void *ptr, size_t size)
{
    int bad;
    void *p = __crt_realloc(ptr, size, &bad);

    if (bad)
        errno = EINVAL;
    else
        p = nomem(p, size != 0);
    return p;
}

int __rtmux_mallocstats(struct __rtmux_mallocstats *st)
{
    if (!st) {
        errno = EINVAL;
        return -1;
    }
    __crt_mallocstats(st);
    return 0;
}

unsigned long long __rtmux_mallocstats_morecore(void)
{
    return __crt_mallocstats_morecore();
}

__attribute__((weak)) int posix_memalign(void **memptr,
                                         size_t alignment,
                                         size_t size)
{
    void *p;

    if (!memptr)
        return EINVAL;

    /* alignment must be a power of two and a multiple of sizeof(void *) */
    if (alignment == 0 || (alignment & (alignment - 1)) != 0 ||
        (alignment % sizeof(void *)) != 0)
        return EINVAL;
    p = __crt_aligned_alloc_offset(alignment, size, 0);
    /* size == 0 may legitimately return NULL; that's success, not ENOMEM. */
    if (!p && size != 0)
        return ENOMEM;
    *memptr = p;
    return 0;
}
