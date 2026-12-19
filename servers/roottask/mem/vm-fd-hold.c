/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The mapped-file open holds; see vm-fd-hold.h.
 *
 * Waiters for a quiet count (failing openers, and the cleaner, which waits for
 * no hold at all) are woken whenever the count becomes quiet: when a hold is
 * dropped and when an opener starts failing. A failing opener that waited for
 * exactly one hold, its own, never woke while another failing opener held one,
 * and two of them waited on each other for good.
 */

#include <stddef.h>
#include "vm-fd-hold.h"

static void hold_sub(unsigned *count)
{
    (void) __atomic_sub_fetch(count, 1, __ATOMIC_RELAXED);
}

static void hold_add(unsigned *count)
{
    (void) __atomic_add_fetch(count, 1, __ATOMIC_RELAXED);
}

/* With the lock held. */
static void hold_drop(struct vm_fd_holds *h, const struct vm_fd_hold_ops *ops)
{
    hold_sub(&h->open);
    if (vm_fd_holds_quiet(h))
        ops->wake();
}

void vm_fd_hold_release(struct vm_fd_holds *h, const struct vm_fd_hold_ops *ops)
{
    ops->lock();
    hold_drop(h, ops);
    ops->unlock();
}

void *vm_fd_hold_fail(struct vm_fd_holds *h,
                      const struct vm_fd_hold_ops *ops,
                      int fd)
{
    void *obj;

    h->failing++;
    if (vm_fd_holds_quiet(h))
        ops->wake();
    while (!vm_fd_holds_quiet(h))
        ops->wait();
    h->failing--;

    obj = ops->lookup(fd);
    if (obj)
        return obj; /* an opener again, still holding */

    /* Keep new opens out until fd is gone: the server may hand it out. */
    hold_add(&h->close);
    hold_drop(h, ops);
    ops->unlock();
    ops->close(fd);
    ops->lock();
    hold_sub(&h->close);
    if (__atomic_load_n(&h->close, __ATOMIC_RELAXED) == 0)
        ops->wake();
    ops->unlock();
    return NULL;
}
