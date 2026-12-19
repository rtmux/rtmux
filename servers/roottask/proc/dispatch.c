/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <sys/states.h>
#include "externs.h"
#include "private.h"
#include "root-process.h"

/* The requests of the process service, in the order of their types. Each row
 * gives the shortest message that holds the fields its handler reads before
 * checking a length of its own (a request with a subtype names its own longer
 * shapes), whether a sender of the other byte order is served, and the handler.
 * A shorter request is EBADMSG, as an I/O message too short for its header is
 * (lib/libc/ioserv/handler.c), so no handler reads bytes a previous request
 * left in the receive buffer.
 */
#define PROC_HDR (2 * sizeof(uint16_t)) /* type and subtype */

#define PROC_REQUESTS(X)                                                       \
    X(_PROC_SPAWN, PROC_HDR, 1, proc_spawn)                                    \
    X(_PROC_WAIT, sizeof(struct _proc_wait), 1, proc_wait)                     \
    X(_PROC_GETSETID, sizeof(struct _proc_getsetid), 0, proc_getsetid)         \
    X(_PROC_SETPGID, sizeof(struct _proc_setpgid), 0, proc_setpgid)            \
    X(_PROC_UMASK, sizeof(struct _proc_umask), 1, proc_umask)                  \
    X(_PROC_SESSION, sizeof(struct _proc_session), 0, proc_msg_session)        \
    X(_PROC_EVENT, sizeof(struct _proc_event_del), 0, proc_event)              \
    X(_PROC_RESOURCE, sizeof(struct _proc_resource_hdr), 0, proc_msg_resource) \
    X(_PROC_POSIX_SPAWN, PROC_HDR, 1, proc_pspawn)                             \
    X(_PROC_SYSCHAN, sizeof(struct _proc_syschan), 1, proc_syschan)            \
    X(_PROC_DETACH, sizeof(struct _proc_detach), 1, proc_detach)               \
    X(_PROC_KILL, sizeof(struct _proc_kill), 1, proc_signal)                   \
    X(_PROC_EXIT, sizeof(struct _proc_exit), 1, proc_exit)                     \
    X(_PROC_PHYS_CONTAIN, sizeof(struct _proc_phys_contain), 1,                \
      proc_phys_contain)                                                       \
    X(_PROC_JOBCTL, sizeof(struct _proc_jobctl), 0, proc_msg_jobctl)           \
    X(_SYS_CONF, sizeof(struct _sys_conf), 1, roottask_sysconf_msg)            \
    X(_SYS_CMD, offsetof(struct _sys_cmd, flags), 1, roottask_command)         \
    X(_SYS_CONSOLE, sizeof(struct _sys_console), 1, roottask_console_msg)

/* proc_message_handler — dispatch an incoming _PROC_* / _SYS_* message to the
 * matching handler.
 *
 * Decodes the message type (byte-swapping the header first on a cross-endian
 * client), checks the request against its row in PROC_REQUESTS and routes it to
 * the process or roottask service routine.
 *
 * Parameters:
 *   mctp   : message context (cast to a I/O service context)
 *   code   : message notification code (unused)
 *   flags  : dispatch flags (unused)
 *   handle : dispatch handle (unused)
 * Return value: I/O service status from proc_status().
 */
static int proc_message_handler(message_context_t *mctp,
                                int code,
                                unsigned flags,
                                void *handle)
{
    int n;
    ioserv_context_t *ctp = (ioserv_context_t *) mctp;
    uint16_t *msg = (uint16_t *) (void *) ctp->msg;
    bool swapped = (ctp->info.flags & RTMUX_MI_ENDIAN_DIFF) != 0;

    ctp->status = 0;
    if (swapped) {
        ENDIAN_SWAP16(msg);
    }
    switch (msg[0]) {
#define PROC_REQUEST_CASE(type, min, any_endian, handler) \
    case type:                                            \
        if (ctp->info.msglen < (min))                     \
            n = EBADMSG;                                  \
        else if (!(any_endian) && swapped)                \
            n = ENOTSUP;                                  \
        else                                              \
            n = handler(ctp, (void *) msg);               \
        break;
        PROC_REQUESTS(PROC_REQUEST_CASE)
#undef PROC_REQUEST_CASE

    default: {
        uint16_t subtype = 0;

        if (ctp->info.msglen >= PROC_HDR) {
            subtype = msg[1];
            if (swapped)
                ENDIAN_SWAP16(&subtype);
        }
        proc_reject_note(ctp, msg[0], subtype);
        n = ENOSYS;
        break;
    }
    }

    return proc_status(ctp, n);
}

/* Log, rate limited (a client can send these at will), a request the process
 * service refused with ENOSYS for its type or subtype: such a request from libc
 * means it arrived garbled, or that a reply went to the wrong request.
 * Parameters:
 *   ctp     : context of the request
 *   type    : its message type
 *   subtype : its subtype (the second 16-bit field), or 0 when too short
 */
void proc_reject_note(const ioserv_context_t *ctp,
                      unsigned type,
                      unsigned subtype)
{
    static atomic_uint seen;
    unsigned n = root_warn_due(&seen);

    if (n)
        root_warn(
            "proc: unknown request type %#x subtype %#x from pid %d "
            "rcvid %#x (refusal %u)\n",
            type, subtype, (int) ctp->info.pid, (unsigned) ctp->rcvid, n);
}

/* proc_dispatch_init — wire up the process service.
 *
 * Attaches the process notifications, imports the stack notification code into
 * the kernel, then routes _SYS and _PROC messages to proc_message_handler.
 */
void proc_dispatch_init(void)
{
    struct _server_info info;

    notification_attach(dpp, 0, PROC_CODE_TERM, proc_terminate, NULL);
    notification_attach(dpp, 0, PROC_CODE_STOP, proc_stop_or_continue, NULL);
    notification_attach(dpp, 0, PROC_CODE_CONT, proc_stop_or_continue, NULL);
    proc_exit_init();

    (void) notification_attach(dpp, MSG_FLAG_ALLOC_NOTIFICATION, 0,
                               proc_coredump, NULL);
    (void) connect_server_info(ROOTTASK_PID, ROOTTASK_COID, &info);
    proc_service_scoid = info.scoid;

    proc_hooks_t process_reg = {
        .proc_stack_code = notification_attach(dpp, MSG_FLAG_ALLOC_NOTIFICATION,
                                               0, proc_stack, 0),
    };
    {
        syscall_priv(__KSYS_PRIV_REGISTER_PROC_HOOKS, &process_reg);
    }

    /* Redirect _PROC_* messages to proc handler */
    message_attach(dpp, NULL, _SYS_BASE, _SYS_MAX, proc_message_handler, NULL);
    message_attach(dpp, NULL, _PROC_BASE, _PROC_MAX, proc_message_handler,
                   NULL);
}
