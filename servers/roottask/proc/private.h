/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef PROCESS_PRIVATE_H
#define PROCESS_PRIVATE_H

#define PROC_CODE_TERM (SI_MINAVAIL + 1)
#define PROC_CODE_STOP (SI_MINAVAIL + 2)
#define PROC_CODE_CONT (SI_MINAVAIL + 3)

struct wait_entry {
    struct wait_entry *next;
    int rcvid;
    id_t id;
    short idtype;
    short options;
};

extern soul_t wait_souls;

#include <process.h>

static inline int spawn_add_size(size_t *sum, size_t add)
{
    if (add > SIZE_MAX - *sum)
        return E2BIG;
    *sum += add;
    return EOK;
}

/* A copy of one process's group and session state, taken under its slot lock
 * (proc_snapshot, jobctl.c): what setpgid and the job control checks both read.
 * The slot lock makes the process's own fields (ppid, pgrp, sid, flags)
 * consistent with each other. fg and fd belong to the session that every member
 * shares and are changed under pgrp_mutex and another member's slot lock, so
 * they are only a reading at one moment: a caller that needs them to hold
 * across a decision takes pgrp_mutex, as setpgid does. A process that is ending
 * or has ended: it takes no signal and starts no second exit.
 */
#define PROC_DEAD_FLAGS                                  \
    (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_ZOMBIE |    \
     RTMUX_FLG_PROC_WAITINFO | RTMUX_FLG_PROC_WAITDONE | \
     RTMUX_FLG_PROC_DESTROYALL)

struct proc_snap {
    pid_t ppid;
    pid_t pgrp;
    pid_t sid; /* session leader pid; roottask's for the system session */
    pid_t fg;  /* foreground group of the session's terminal */
    int fd;    /* roottask's descriptor to the terminal, or -1 */
    unsigned flags;
    unsigned tty_hold; /* root_process_t.tty_hold, read with the rest */
    bool orphan_gone;  /* root_process_t.orphan_gone, read with the rest */
    bool jc_stopping;  /* root_process_t.jc_stopping, likewise */
};

int proc_snapshot(pid_t pid, struct proc_snap *s);

/* Log, rate limited, a process-service request refused with ENOSYS for its type
 * or subtype (dispatch.c).
 */
struct _ioserv_context;
void proc_reject_note(const struct _ioserv_context *ctp,
                      unsigned type,
                      unsigned subtype);

#endif
