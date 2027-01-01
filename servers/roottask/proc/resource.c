/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "externs.h"
#include "private.h"
#include "root-process.h"
#include <private/root-proc-info.h>

#ifdef CONFIG_DEBUG_INJECT
/* PGRP_DEBUG_RLIMIT_ENTRY_GATE: the armed pid's first getrlimit request since
 * the arm stops before it takes its process's lock.
 */
struct proc_gate proc_rlimit_entry_gate = {.gates = 1};
#define rlimit_entry_gate(subtype, pid)                         \
    ((subtype) == _PROC_RESOURCE_GETLIMIT                       \
         ? (void) proc_gate_first(&proc_rlimit_entry_gate, pid) \
         : (void) 0)
#else
#define rlimit_entry_gate(subtype, pid) ((void) 0)
#endif

/* proc_msg_resource — handle a _PROC_RESOURCE message.
 *
 * Implements getrusage (RUSAGE_SELF / RUSAGE_CHILDREN, sourced from the debug
 * process-info), getrlimit (single resource), and setrlimit (RLIMIT_CPU,
 * RLIMIT_DATA, RLIMIT_AS and RLIMIT_NTHR on the caller only; other resources
 * return ENOSYS).
 *
 * Parameters:
 *   ctp  : I/O service context (ctp->info.pid = calling process)
 *   vmsg : the resource request (subtype selects the operation)
 * Return value: a IOSERV_* status code, or an errno on failure.
 */

int proc_msg_resource(ioserv_context_t *ctp, void *vmsg)
{
    process_t *prp;
    pid_t locked_pid;
    union {
        struct _proc_resource_hdr hdr;
        proc_resource_usage_t usage;
        proc_resource_getlimit_t getlimit;
        proc_resource_setlimit_t setlimit;
    } *msg = vmsg;
    /* The dispatcher checked the header; each subtype is longer. */
    static const uint8_t need[] = {
        [_PROC_RESOURCE_USAGE] = sizeof(struct _proc_resource_usage),
        [_PROC_RESOURCE_GETLIMIT] = sizeof(struct _proc_resource_getlimit),
        [_PROC_RESOURCE_SETLIMIT] = sizeof(struct _proc_resource_setlimit),
    };

    if (msg->hdr.subtype < sizeof need &&
        ctp->info.msglen < need[msg->hdr.subtype])
        return EBADMSG;

    locked_pid = msg->hdr.pid ? (pid_t) msg->hdr.pid : ctp->info.pid;
    rlimit_entry_gate(msg->hdr.subtype, ctp->info.pid);
    if (!(prp = root_proc_lock(locked_pid))) {
        return ESRCH;
    }

    switch (msg->hdr.subtype) {
    case _PROC_RESOURCE_USAGE:
        switch ((int) msg->usage.i.who) {
        case RUSAGE_SELF:
        case RUSAGE_CHILDREN: {
            debug_process_t info;
            uint64_t utimel, stime;
            uint32_t who;

            if (debug_process_call(RTMUX_DEBUG_PROCESS_INFO, locked_pid, 0,
                                   (union rtmux_debug_data *) &info) == -1) {
                return proc_error(errno, locked_pid);
            }
            who = msg->usage.i.who;
            memset(&msg->usage.o, 0x00, sizeof msg->usage.o);

            if (who == RUSAGE_SELF) {
                utimel = info.utime;
                stime = info.stime;
            } else {
                utimel = info.cutime;
                stime = info.cstime;
            }
            utimel /= 1000;
            stime /= 1000;
            msg->usage.o.ru_utime.tv_sec = (time_t) (utimel / 1000000);
            msg->usage.o.ru_utime.tv_usec = (suseconds_t) (utimel % 1000000);
            msg->usage.o.ru_stime.tv_sec = (time_t) (stime / 1000000);
            msg->usage.o.ru_stime.tv_usec = (suseconds_t) (stime % 1000000);
            return proc_error(
                IOSERV_PTR(ctp, &msg->usage.o, sizeof msg->usage.o),
                locked_pid);
        }
        default:
            return proc_error(EINVAL, locked_pid);
        }

    case _PROC_RESOURCE_SETLIMIT:
        /* Only RLIMIT_CPU, RLIMIT_DATA, RLIMIT_AS and RLIMIT_NTHR are settable,
         * and only on the caller itself: the rlimit arrays live kernel-side
         * (heap is PTE_U=0), so the pair goes through ProcessSetRlimit, which
         * checks it against the hard limit under the lock that guards it
         * (EINVAL for cur > max, EPERM for a raised hard limit: no privilege
         * override yet). RLIMIT_DATA and RLIMIT_AS take effect at the next
         * mapping (rlimit_blown), RLIMIT_NTHR at the next thread creation
         * (EAGAIN); lowering one below the current usage leaves existing
         * mappings and threads alone, but a thread limit of zero is EINVAL.
         */
        if (msg->hdr.pid) {
            return proc_error(EPERM, locked_pid);
        }
        if (msg->setlimit.i.count != 1 ||
            msg->setlimit.i.entry[0].resource >= RLIM_NLIMITS) {
            return proc_error(EINVAL, locked_pid);
        }
        {
            int res = (int) msg->setlimit.i.entry[0].resource;
            struct rlimit nl = msg->setlimit.i.entry[0].limit;

            if (!rlimit_settable(res)) {
                return proc_error(ENOSYS, locked_pid);
            }
            return proc_error(
                ProcessSetRlimit(locked_pid, res, nl.rlim_cur, nl.rlim_max),
                locked_pid);
        }

    case _PROC_RESOURCE_GETLIMIT:
        /* Every resource is read from the kernel's arrays. Those the kernel
         * does not enforce (RLIMIT_FSIZE, RLIMIT_MEMLOCK) start at
         * RLIM_INFINITY and are not settable, so they read as unlimited.
         */
        if (msg->getlimit.i.count != 1) {
            return proc_error(ENOTSUP, locked_pid);
        }
        {
            uint32_t res = msg->getlimit.i.resource[0];
            root_proc_info_t qinfo_rl;

            if (res >= RLIM_NLIMITS) {
                return proc_error(EINVAL, locked_pid);
            }
            if (process_query_info(locked_pid, &qinfo_rl) != EOK) {
                return proc_error(ESRCH, locked_pid);
            }
            msg->getlimit.o[0].rlim_cur = qinfo_rl.rlimit_vals_soft[res];
            msg->getlimit.o[0].rlim_max = qinfo_rl.rlimit_vals_hard[res];
        }
        return proc_error(
            IOSERV_PTR(ctp, &msg->getlimit.o, sizeof msg->getlimit.o),
            locked_pid);

    default:
        return proc_error(ENOSYS, locked_pid);
    }

    return proc_error(EOK, locked_pid);
}
