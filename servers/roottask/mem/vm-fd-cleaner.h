/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Who owes the mapped-file cleaner its next call.
 *
 * Zombie mapped-file objects are freed by passes of a notification handler.
 * Three things call it: a notification a request sent, the stale timer, and a
 * notification a pass sent on to the next one. A pass that is running takes no
 * second call, so every request has to end with one owner of the call that will
 * serve it: the sender of a notification that was queued, the pass that armed
 * the timer, or the pass that is running and must look at the request before it
 * lets the cleaner go. This file holds that protocol, apart from the walk of
 * the zombie list (vm-fd.c), so a host test can drive the handler that roottask
 * runs through every failure of the calls it makes.
 */

#ifndef VM_FD_CLEANER_H
#define VM_FD_CLEANER_H

#include <time.h>

#define VM_FD_TALLY(c) ((void) __atomic_add_fetch(&(c), 1, __ATOMIC_RELAXED))
#define VM_FD_READ(c) __atomic_load_n(&(c), __ATOMIC_RELAXED)

/* State bits. */
#define VM_FD_WANTED 0x1u  /* a request no pass has started on */
#define VM_FD_RUNNING 0x2u /* a pass holds the cleaner */
#define VM_FD_OWED 0x4u    /* a call is on its way: queued, or a timer armed */
#define VM_FD_FLAGS 0x7u
#define VM_FD_OWE_GEN 0x8u /* added each time OWED is set: whose debt it is */

/* Seconds between a pass that could not do its work and the next try. */
#define VM_FD_RETRY_INTERVAL 1

/* What scan reports. */
#define VM_FD_SCAN_DUE 0x1u /* *due is when the next zombie left falls due */
/* The walk stopped early; work is left for another pass. */
#define VM_FD_SCAN_AGAIN 0x2u

struct vm_fd_cleaner_ops {
    int (*send)(void);       /* queue a handler call; 0 when queued */
    int (*arm)(time_t when); /* the one-shot stale timer, at second when */
    int (*reserve)(void);    /* 0 with a pool thread reserved for the pass */
    void (*reserve_done)(void);
    unsigned (*scan)(time_t *due); /* one walk of the zombie list */
    time_t (*now)(void);
    void (*window)(void); /* after the scan, before the release; may be NULL */
};

struct vm_fd_cleaner {
    unsigned state;
    /* Diagnostics, updated atomically. */
    unsigned sent;     /* requests that queued a call */
    unsigned folded;   /* requests that an owed call or a running pass took */
    unsigned resent;   /* urgent requests that sent past an owed call */
    unsigned calls;    /* handler calls */
    unsigned busy;     /* calls that met a running pass and left it the work */
    unsigned passes;   /* passes run */
    unsigned handoffs; /* passes that sent on at release: a request came in,
                        * or the walk stopped early
                        */
    unsigned retries;  /* calls owed to the timer after a failure */
    unsigned stranded; /* requests left with no call owed; the next one sends */
};

/* A request: called once a zombie is on the list, or memory ran short. urgent
 * (the list is past its highwater mark) sends one more call when one is owed
 * and no pass runs, rather than wait for the owed one.
 */
void vm_fd_cleaner_request(struct vm_fd_cleaner *c,
                           const struct vm_fd_cleaner_ops *ops,
                           int urgent);

/* The handler: run one pass, or leave the work to the one running. */
void vm_fd_cleaner_run(struct vm_fd_cleaner *c,
                       const struct vm_fd_cleaner_ops *ops);

#endif
