/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The holds a mapped-file open takes against the cleaner.
 *
 * An opener (mem_map_fd, vm-fd.c) holds one from before it asks the file's
 * server for a connection until the object it found or made is cloned: the
 * cleaner frees and closes nothing while any hold is in. An opener whose object
 * could not be made closes the connection the server bound, but only once no
 * other opener can be using it, and another opener can be handed that same
 * connection by the server. Each failing opener keeps its hold through that
 * wait (the cleaner stays off the connection) and counts itself failing; the
 * wait ends when every hold left is a failing one, so failing openers never
 * wait for each other. This file holds that protocol, apart from the object
 * lookup and the close, so a host test can run it under real threads.
 */

#ifndef VM_FD_HOLD_H
#define VM_FD_HOLD_H

/* All three change under the caller's mutex; open and close also atomically,
 * for the readers that take no lock.
 */
struct vm_fd_holds {
    unsigned open;    /* openers holding the cleaner off */
    unsigned failing; /* of those, the ones closing a connection they bound */
    unsigned close;   /* closes in flight, keeping new opens out */
};

struct vm_fd_hold_ops {
    void (*lock)(void);
    void (*unlock)(void);
    void (*wait)(void); /* condvar wait, with the lock held */
    void (*wake)(void); /* condvar broadcast, with the lock held */
    /* The object that holds connection fd now, or NULL; with the lock held. */
    void *(*lookup)(int fd);
    void (*close)(int fd); /* the lock not held */
};

/* Every hold in is a failing one: a failing opener and the cleaner can go. */
static inline int vm_fd_holds_quiet(const struct vm_fd_holds *h)
{
    return __atomic_load_n(&h->open, __ATOMIC_RELAXED) == h->failing;
}

/* Drop an opener's hold. The lock is taken and released here. */
void vm_fd_hold_release(struct vm_fd_holds *h,
                        const struct vm_fd_hold_ops *ops);

/* An opener holding a hold and the lock could not make the object for its new
 * connection fd. Wait until every other hold is a failing one, then: if an
 * object holds fd by now (another opener was handed it and made one), return it
 * with the hold and the lock still held; otherwise drop the hold, close fd and
 * return NULL with the lock released.
 */
void *vm_fd_hold_fail(struct vm_fd_holds *h,
                      const struct vm_fd_hold_ops *ops,
                      int fd);

#endif
