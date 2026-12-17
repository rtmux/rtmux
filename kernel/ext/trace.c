/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <unistd.h>

struct kcall_args_trace_args {
    int ev_class;
    int ev_code;
    int iov_cnt;
    iov_t *iovs;
};

#if defined(CONFIG_INSTRUMENTATION)

/* Whether the trace masks let a proc-service event be emitted; in non-wide mode
 * *iovadjustedcount may be capped.
 */
static int can_emit_event(uint32_t header, iov_t *iov, int *iovadjustedcount)
{
    int event_class = RTMUX_TRACE_GETEVENT_C(header);
    int event_code = RTMUX_TRACE_GETEVENT(header);

    switch (event_class) {
    case _TRACE_SYSTEM_C:
        switch (event_code) {
        case RTMUX_TRACE_SYS_PATH:
        case RTMUX_TRACE_SYS_MMAP:
        case RTMUX_TRACE_SYS_MUNMAP:
        case RTMUX_TRACE_SYS_MAPNAME:
        case RTMUX_TRACE_SYS_SLOG:
            if (!(trace_masks.system_mask[event_code] & _TRACE_ENTER_SYSTEM)) {
                return 0;
            }
            if (!(trace_masks.system_mask[event_code] &
                  _TRACE_SYSTEM_ARG_WIDE)) {
                switch (event_code) {
                case RTMUX_TRACE_SYS_MMAP:
                    if ((*iovadjustedcount) > 3) {
                        *iovadjustedcount = 3;
                    }
                    break;
                default:
                    break;
                }
            }
            return 1;

        default:
            break;
        }
        break;

    default:
        break;
    }

    return 0;
}

/* Emit a proc-service trace event; trace_slock guards the ring write. */
void kext_trace(void *data)
{
    struct kcall_args_trace_args *kap = data;

    if (kap->iov_cnt > 0) {
        uint32_t header;
        int iovcnt;

        iovcnt = kap->iov_cnt;
        header = _TRACE_MAKE_CODE(get_cpunum(), _TRACE_STRUCT_S, kap->ev_class,
                                  kap->ev_code);

        kspinlock_lock(&trace_slock);
        if (can_emit_event(header, kap->iovs, &iovcnt)) {
            add_trace_iovs(header, kap->iovs, (unsigned) iovcnt);
        }
        kspinlock_unlock(&trace_slock);
    }

    SETKSTATUS(get_active_thread(get_cpunum()), 0);
}

#endif
