/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <rtmux-version.h>
#if defined(CONFIG_INSTRUMENTATION)
#include <trace/events.h>
#include <user-slice.h>
#include "pa.h"

#define PAA_FLAG_CONTIG 0x01

/* Ceiling on RTMUX_TRACE_ALLOCBUFFER's count: 16 MiB of contiguous RAM, and the
 * header's `i << 13` buffer number stays inside 32 bits (see
 * docs/assumptions.md).
 */
#define _TRACE_MAX_BUFFERS 1024

extern struct pa_quantum *pa_alloc(paddr_t size,
                                   paddr_t align,
                                   unsigned color,
                                   unsigned flags,
                                   unsigned *status_p,
                                   struct pa_restrict *restriction,
                                   paddr_t resv_size);
extern void pa_free(struct pa_quantum *paq, size_t num, paddr_t resv_size);
extern paddr_t pa_quantum_to_paddr(struct pa_quantum *pq);
extern struct pa_restrict *restrict_user;

static struct pa_quantum *tracebuf_pq;

/* EOK for a known class, else ENOTSUP. */
static int check_class(unsigned class)
{
    switch (class) {
    case RTMUX_TRACE_EMPTY:
    case RTMUX_TRACE_CONTROL:
    case RTMUX_TRACE_KCALL:
    case RTMUX_TRACE_KCALLENTER:
    case RTMUX_TRACE_KCALLEXIT:
    case RTMUX_TRACE_KCALLINT:
    case RTMUX_TRACE_INT:
    case RTMUX_TRACE_INTENTER:
    case RTMUX_TRACE_INTEXIT:
    case RTMUX_TRACE_INT_HANDLER_ENTER:
    case RTMUX_TRACE_INT_HANDLER_EXIT:
    case RTMUX_TRACE_PROCESS:
    case RTMUX_TRACE_THREAD:
    case RTMUX_TRACE_VTHREAD:
    case RTMUX_TRACE_SYSTEM:
    case RTMUX_TRACE_COMM:
        return EOK;
    default:
        return ENOTSUP;
    }
}

/* INTFIRST is 0, INTLAST the total vector count, else get_interrupt_level(). */
static int get_int_level(unsigned v)
{
    switch (v) {
    case RTMUX_TRACE_INTFIRST:
        return 0;
    case RTMUX_TRACE_INTLAST: {
        unsigned i;
        unsigned l = 0;
        struct intrinfo_entry *iip = intrinfoptr;

        for (i = 0; i < intrinfo_num; ++i, ++iip)
            l += iip->num_vectors;
        return (int) l;
    }
    default:
        return get_interrupt_level(NULL, v);
    }
}

/* Words each opcode's command array holds, from the RTMUX_TRACE_* constants.
 * Indexed by the low bits the switch dispatches on, never by the caller's top
 * nibble: a forged nibble could pair a long opcode with a short copy. Zero is
 * an opcode this kcall refuses. ALLOCBUFFER is hand-corrected: its ABI count of
 * 3 predates its LP64 pointer in words 2..3.
 */
#define _TRACE_CMD_LEN(op) \
    [_TRACE_GET_FLAG(op)] = (uint8_t) _TRACE_GET_WORDS(op)

static const uint8_t trace_cmd_len[] = {
    _TRACE_CMD_LEN(RTMUX_TRACE_ADDALLCLASSES),
    _TRACE_CMD_LEN(RTMUX_TRACE_DELALLCLASSES),
    _TRACE_CMD_LEN(RTMUX_TRACE_ADDCLASS),
    _TRACE_CMD_LEN(RTMUX_TRACE_DELCLASS),
    _TRACE_CMD_LEN(RTMUX_TRACE_ADDEVENT),
    _TRACE_CMD_LEN(RTMUX_TRACE_DELEVENT),
    _TRACE_CMD_LEN(RTMUX_TRACE_ADDEVENTHANDLER),
    _TRACE_CMD_LEN(RTMUX_TRACE_DELEVENTHANDLER),
    _TRACE_CMD_LEN(RTMUX_TRACE_INSERTEVENT),
    _TRACE_CMD_LEN(RTMUX_TRACE_START),
    _TRACE_CMD_LEN(RTMUX_TRACE_STOP),
    [_TRACE_GET_FLAG(RTMUX_TRACE_ALLOCBUFFER)] = 4, /* LP64 pointer in 2..3 */
    _TRACE_CMD_LEN(RTMUX_TRACE_DEALLOCBUFFER),
    _TRACE_CMD_LEN(RTMUX_TRACE_FLUSHBUFFER),
    _TRACE_CMD_LEN(RTMUX_TRACE_QUERYEVENTS),
    _TRACE_CMD_LEN(RTMUX_TRACE_SETALLCLASSESFAST),
    _TRACE_CMD_LEN(RTMUX_TRACE_SETALLCLASSESWIDE),
    _TRACE_CMD_LEN(RTMUX_TRACE_SETCLASSFAST),
    _TRACE_CMD_LEN(RTMUX_TRACE_SETCLASSWIDE),
    _TRACE_CMD_LEN(RTMUX_TRACE_SETEVENTFAST),
    _TRACE_CMD_LEN(RTMUX_TRACE_SETEVENTWIDE),
    _TRACE_CMD_LEN(RTMUX_TRACE_SETCLASSPID),
    _TRACE_CMD_LEN(RTMUX_TRACE_SETCLASSTID),
    _TRACE_CMD_LEN(RTMUX_TRACE_SETEVENTPID),
    _TRACE_CMD_LEN(RTMUX_TRACE_SETEVENTTID),
    _TRACE_CMD_LEN(RTMUX_TRACE_CLRCLASSPID),
    _TRACE_CMD_LEN(RTMUX_TRACE_CLRCLASSTID),
    _TRACE_CMD_LEN(RTMUX_TRACE_CLREVENTPID),
    _TRACE_CMD_LEN(RTMUX_TRACE_CLREVENTTID),
    _TRACE_CMD_LEN(RTMUX_TRACE_INSERTSUSEREVENT),
    _TRACE_CMD_LEN(RTMUX_TRACE_INSERTCUSEREVENT),
    _TRACE_CMD_LEN(RTMUX_TRACE_INSERTUSRSTREVENT),
    _TRACE_CMD_LEN(RTMUX_TRACE_STARTNOSTATE),
    _TRACE_CMD_LEN(RTMUX_TRACE_SETRINGMODE),
    _TRACE_CMD_LEN(RTMUX_TRACE_SETLINEARMODE),
    _TRACE_CMD_LEN(RTMUX_TRACE_ADDCLASSEVHANDLER),
    _TRACE_CMD_LEN(RTMUX_TRACE_DELCLASSEVHANDLER),
    _TRACE_CMD_LEN(RTMUX_TRACE_SKIPBUFFER),
    _TRACE_CMD_LEN(RTMUX_TRACE_OVERWRITEBUFFER),
    _TRACE_CMD_LEN(RTMUX_TRACE_QUERYVERSION),
    _TRACE_CMD_LEN(RTMUX_TRACE_QUERYSUPPORT),
    _TRACE_CMD_LEN(RTMUX_TRACE_INSERTSCLASSEVENT),
    _TRACE_CMD_LEN(RTMUX_TRACE_INSERTCCLASSEVENT),
};

#undef _TRACE_CMD_LEN

/* Words to copy, or 0 for an unknown opcode or one longer than max. */
static unsigned trace_cmd_words(uint32_t opcode, unsigned max)
{
    unsigned flag = _TRACE_GET_FLAG(opcode);
    unsigned words = flag < NUM_ELTS(trace_cmd_len) ? trace_cmd_len[flag] : 0;

    return words > max ? 0 : words;
}

/* The first and last byte of the trace ring, for its owner to map; neither is
 * written while there is no ring.
 */
void trace_ring_span(uint64_t *first, uint64_t *last)
{
    interrupt_lock(&trace_masks.state_spin);
    if (trace_masks.buff_0_ptr && tracebuf_pq) {
        *first = pa_quantum_to_paddr(tracebuf_pq);
        *last = *first + (uint64_t) trace_masks.buff_num * _TRACEBUFSIZE - 1;
    }
    interrupt_unlock(&trace_masks.state_spin);
}

/* Copy the payload the pointer pair at ptr[0..1] names into out (nwords + 2
 * words), then point the pair at out; zero words leaves it alone.
 * Return value: EOK, EINVAL for an oversize count, EFAULT for a bad payload.
 */
static int trace_copy_words(thread_t *act,
                            uint32_t *ptr,
                            uint32_t nwords,
                            uint32_t *out)
{
    int rc;

    if (nwords > TRACE_USRSTR_MAX / sizeof(uint32_t))
        return EINVAL;
    if (!nwords)
        return EOK;
    rc = trace_read_user(act, TRACE_UNPACK_PTR(const void *, ptr[0], ptr[1]),
                         out, nwords * sizeof(uint32_t));
    if (rc != EOK)
        return rc;
    ptr[0] = TRACE_PTR_LO(out);
    ptr[1] = TRACE_PTR_HI(out);

    return EOK;
}

/* Set (on) or clear bits in each of the n masks at m. */
static void trace_bits(uint32_t *m, unsigned n, uint32_t bits, bool on)
{
    /* Only kcall masks pair with the recheck in append_trace_event.
     * trace_bits_at can pass a single slot inside the array.
     */
    bool kcall = (uintptr_t) m - (uintptr_t) trace_masks.ksys_call_masks <
                 sizeof(trace_masks.ksys_call_masks);
    unsigned long sie;

    if (kcall) {
        sie = interrupt_save();
        SPINLOCK(&trace_masks.state_spin);
    }
    for (unsigned i = 0; i < n; ++i)
        m[i] = on ? m[i] | bits : m[i] & ~bits;
    if (kcall)
        interrupt_unlock_restore(&trace_masks.state_spin, sie);
}

/* trace_bits on slot e; ENOTSUP past the end. */
static int trace_bits_at(uint32_t *m,
                         unsigned n,
                         unsigned e,
                         uint32_t bits,
                         bool on)
{
    if (e >= n)
        return ENOTSUP;
    trace_bits(&m[e], 1, bits, on);
    return EOK;
}

/* Whether act lacks the tracer's authority (RTMUX_PRIV_CAP_TRACE, loaded). */
static bool trace_denied(const thread_t *act)
{
    return (act->process->flags & RTMUX_FLG_PROC_LOADING) ||
           !(act->process->priv_caps & RTMUX_PRIV_CAP_TRACE);
}

struct trace_filter {
    uint32_t *pid;
    uint32_t *tid;
    unsigned n;
};

/* Point f at class's pid/tid filters; false for a class without them. */
static bool trace_filter_of(unsigned class, struct trace_filter *f)
{
    switch (class) {
    case RTMUX_TRACE_KCALL:
    case RTMUX_TRACE_KCALLENTER:
    case RTMUX_TRACE_KCALLEXIT:
        *f = (struct trace_filter) {trace_masks.ksys_call_pid,
                                    trace_masks.ksys_call_tid,
                                    (unsigned) ksys_call_entry_num};
        return true;
    case RTMUX_TRACE_THREAD:
        *f = (struct trace_filter) {trace_masks.thread_pid,
                                    trace_masks.thread_tid,
                                    _TRACE_MAX_TH_STATE_NUM};
        return true;
    case RTMUX_TRACE_VTHREAD:
        *f = (struct trace_filter) {trace_masks.vthread_pid,
                                    trace_masks.vthread_tid,
                                    _TRACE_MAX_TH_STATE_NUM};
        return true;
    case RTMUX_TRACE_SYSTEM:
        *f = (struct trace_filter) {trace_masks.system_pid,
                                    trace_masks.system_tid,
                                    _TRACE_MAX_SYSTEM_NUM};
        return true;
    case RTMUX_TRACE_COMM:
        *f = (struct trace_filter) {trace_masks.comm_pid, trace_masks.comm_tid,
                                    _TRACE_MAX_COMM_NUM};
        return true;
    default:
        return false;
    }
}

/* The filter slot an event word names: thread and vthread events are state bits
 * (slot = bit number), the others are indexes.
 */
static unsigned trace_filter_index(unsigned class, unsigned v)
{
    unsigned i = 0;

    if (class != RTMUX_TRACE_THREAD && class != RTMUX_TRACE_VTHREAD)
        return v;
    for (v >>= 1; v; v >>= 1)
        ++i;
    return i;
}

int kdecl ksys_trace_event(thread_t *act, struct kcall_args_trace_event *kap)
{
    unsigned *c_p;

    /* Zeroed, so a read past `words` sees 0. aligned(8): ALLOCBUFFER loads a
     * pointer from words 2..3, and a misaligned load is not recovered.
     */
    uint32_t cmd[8] __attribute__((aligned(8))) = {0};
    unsigned words, op, o;
    int rc;
    uint32_t payload[TRACE_USRSTR_MAX / sizeof(uint32_t) + 2] = {0};

    /* Copy the command fault-safely and dispatch on the kernel copy. The opcode
     * word is read exactly once (the tail copy starts at word 1), so a sibling
     * thread cannot swap a short opcode for a long one between the length check
     * and the dispatch.
     */
    if (trace_read_cmd(act, kap->data, cmd, 1) != EOK)
        return EFAULT;
    words = trace_cmd_words(cmd[0], (unsigned) NUM_ELTS(cmd));
    if (!words) {
        /* ENOTSUP, as the uninstrumented stub answers. */
        return ENOTSUP;
    }
    if (words > 1 &&
        trace_read_cmd(act, kap->data + 1, cmd + 1, words - 1) != EOK)
        return EFAULT;

    c_p = cmd;
    op = _TRACE_GET_FLAG(cmd[0]);

    /* Copy caller payloads now, with no lock held, and repoint the command at
     * the kernel copy, so trace_event() never touches user memory. Zero-filled:
     * add_trace_buffer reads whole pairs, one word past an odd count.
     */
    switch (op) {
    case _TRACE_GET_FLAG(RTMUX_TRACE_INSERTCUSEREVENT):
    case _TRACE_GET_FLAG(RTMUX_TRACE_INSERTCCLASSEVENT):
        o = op == _TRACE_GET_FLAG(RTMUX_TRACE_INSERTCCLASSEVENT);
        rc = trace_copy_words(act, &cmd[2 + o], cmd[4 + o], payload);
        if (rc != EOK)
            return rc;
        break;
    case _TRACE_GET_FLAG(RTMUX_TRACE_INSERTUSRSTREVENT): {
        const char *s = TRACE_UNPACK_PTR(const char *, cmd[2], cmd[3]);

        rc = trace_read_str(act, s, (char *) payload, TRACE_USRSTR_MAX);
        if (rc != EOK)
            return rc;
        cmd[2] = TRACE_PTR_LO(payload);
        cmd[3] = TRACE_PTR_HI(payload);
        break;
    }
    default:;
    }

    switch (op) {
    case _TRACE_GET_FLAG(RTMUX_TRACE_ADDALLCLASSES):
    case _TRACE_GET_FLAG(RTMUX_TRACE_DELALLCLASSES): {
        bool on = op == _TRACE_GET_FLAG(RTMUX_TRACE_ADDALLCLASSES);
        uint32_t all = on ? 0xffffffff : 0;

        trace_masks.control_mask = all;
        trace_masks.pr_mask = all;
        if (on)
            trace_masks.th_mask |= ~_TRACE_THREAD_ARG_WIDE;
        else
            trace_masks.th_mask &= _TRACE_THREAD_ARG_WIDE;
        trace_masks.vth_mask = all;
        trace_bits(trace_masks.user_mask, _TRACE_MAX_USER_NUM,
                   _TRACE_ENTER_USER, on);
        trace_bits(trace_masks.system_mask, _TRACE_MAX_SYSTEM_NUM,
                   _TRACE_ENTER_SYSTEM, on);
        trace_bits(trace_masks.comm_mask, _TRACE_MAX_COMM_NUM,
                   _TRACE_ENTER_COMM, on);
        trace_bits(trace_masks.int_masks, _TRACE_MAX_INT_NUM,
                   _TRACE_ENTER_INT | _TRACE_EXIT_INT, on);
        trace_bits(trace_masks.int_handler_masks, _TRACE_MAX_INT_NUM,
                   _TRACE_ENTER_INT | _TRACE_EXIT_INT, on);
        trace_bits(trace_masks.ksys_call_masks, (unsigned) ksys_call_entry_num,
                   _TRACE_ENTER_CALL | _TRACE_EXIT_CALL, on);
        return EOK;
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_SETCLASSPID):
    case _TRACE_GET_FLAG(RTMUX_TRACE_SETCLASSTID): {
        unsigned class = *(++c_p);
        uint32_t pid = *(++c_p);
        uint32_t tid =
            _TRACE_GET_FLAG(RTMUX_TRACE_SETCLASSTID) == op ? *(++c_p) : 0;
        struct trace_filter f;

        if (!trace_filter_of(class, &f))
            return ENOTSUP;
        for (unsigned i = 0; i < f.n; ++i) {
            f.pid[i] = pid;
            f.tid[i] = tid;
        }
        return EOK;
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_CLRCLASSPID):
    case _TRACE_GET_FLAG(RTMUX_TRACE_CLRCLASSTID): {
        unsigned class = *(++c_p);
        bool by_tid = _TRACE_GET_FLAG(RTMUX_TRACE_CLRCLASSTID) == op;
        struct trace_filter f;

        if (!trace_filter_of(class, &f))
            return check_class(class);
        /* A process filter has tid 0. */
        for (unsigned i = 0; i < f.n; ++i) {
            if ((f.tid[i] != 0) == by_tid) {
                f.pid[i] = 0;
                f.tid[i] = 0;
            }
        }
        return EOK;
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_SETEVENTPID):
    case _TRACE_GET_FLAG(RTMUX_TRACE_SETEVENTTID): {
        unsigned class = *(++c_p);
        struct trace_filter f;
        unsigned e;

        if (!trace_filter_of(class, &f))
            return ENOTSUP;
        e = trace_filter_index(class, *(++c_p));
        if (e >= f.n)
            return ENOTSUP;
        f.pid[e] = *(++c_p);
        f.tid[e] =
            _TRACE_GET_FLAG(RTMUX_TRACE_SETEVENTTID) == op ? *(++c_p) : 0;
        return EOK;
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_CLREVENTPID):
    case _TRACE_GET_FLAG(RTMUX_TRACE_CLREVENTTID): {
        unsigned class = *(++c_p);
        bool by_tid = _TRACE_GET_FLAG(RTMUX_TRACE_CLREVENTTID) == op;
        struct trace_filter f;
        unsigned e;

        if (!trace_filter_of(class, &f))
            return check_class(class);
        e = trace_filter_index(class, *(++c_p));
        if (e >= f.n)
            return ENOTSUP;
        if ((f.tid[e] != 0) == by_tid) {
            f.pid[e] = 0;
            f.tid[e] = 0;
        } else if (!by_tid) {
            return ENOTSUP; /* a thread filter is not a process filter */
        }
        return EOK;
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_SETALLCLASSESFAST):
    case _TRACE_GET_FLAG(RTMUX_TRACE_SETALLCLASSESWIDE): {
        bool on = op == _TRACE_GET_FLAG(RTMUX_TRACE_SETALLCLASSESWIDE);

        trace_bits(trace_masks.system_mask, _TRACE_MAX_SYSTEM_NUM,
                   _TRACE_SYSTEM_ARG_WIDE, on);
        trace_bits(trace_masks.comm_mask, _TRACE_MAX_COMM_NUM,
                   _TRACE_COMM_ARG_WIDE, on);
        trace_bits(trace_masks.ksys_call_masks, (unsigned) ksys_call_entry_num,
                   _TRACE_CALL_ARG_WIDE | _TRACE_CALL_RET_WIDE, on);
        trace_bits(&trace_masks.th_mask, 1, _TRACE_THREAD_ARG_WIDE, on);
        return EOK;
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_ADDCLASS):
    case _TRACE_GET_FLAG(RTMUX_TRACE_DELCLASS): {
        unsigned class = *(++c_p);
        bool on = op == _TRACE_GET_FLAG(RTMUX_TRACE_ADDCLASS);
        uint32_t all = on ? 0xffffffff : 0;
        unsigned ncalls = (unsigned) ksys_call_entry_num;

        switch (class) {
        case RTMUX_TRACE_USER:
            trace_bits(trace_masks.user_mask, _TRACE_MAX_USER_NUM,
                       _TRACE_ENTER_USER, on);
            return EOK;
        case RTMUX_TRACE_CONTROL:
            trace_masks.control_mask = all;
            return EOK;
        case RTMUX_TRACE_KCALL:
            trace_bits(trace_masks.ksys_call_masks, ncalls,
                       _TRACE_ENTER_CALL | _TRACE_EXIT_CALL, on);
            return EOK;
        case RTMUX_TRACE_KCALLENTER:
            trace_bits(trace_masks.ksys_call_masks, ncalls, _TRACE_ENTER_CALL,
                       on);
            return EOK;
        case RTMUX_TRACE_KCALLEXIT:
            trace_bits(trace_masks.ksys_call_masks, ncalls, _TRACE_EXIT_CALL,
                       on);
            return EOK;
        case RTMUX_TRACE_INT:
            trace_bits(trace_masks.int_masks, _TRACE_MAX_INT_NUM,
                       _TRACE_ENTER_INT | _TRACE_EXIT_INT, on);
            trace_bits(trace_masks.int_handler_masks, _TRACE_MAX_INT_NUM,
                       _TRACE_ENTER_INT | _TRACE_EXIT_INT, on);
            return EOK;
        case RTMUX_TRACE_INTENTER:
            trace_bits(trace_masks.int_masks, _TRACE_MAX_INT_NUM,
                       _TRACE_ENTER_INT, on);
            return EOK;
        case RTMUX_TRACE_INTEXIT:
            trace_bits(trace_masks.int_masks, _TRACE_MAX_INT_NUM,
                       _TRACE_EXIT_INT, on);
            return EOK;
        case RTMUX_TRACE_INT_HANDLER_ENTER:
            trace_bits(trace_masks.int_handler_masks, _TRACE_MAX_INT_NUM,
                       _TRACE_ENTER_INT, on);
            return EOK;
        case RTMUX_TRACE_INT_HANDLER_EXIT:
            trace_bits(trace_masks.int_handler_masks, _TRACE_MAX_INT_NUM,
                       _TRACE_EXIT_INT, on);
            return EOK;
        case RTMUX_TRACE_PROCESS:
            trace_masks.pr_mask = all;
            return EOK;
        case RTMUX_TRACE_THREAD:
            trace_masks.th_mask = all;
            return EOK;
        case RTMUX_TRACE_VTHREAD:
            trace_masks.vth_mask = all;
            return EOK;
        case RTMUX_TRACE_SYSTEM:
            trace_bits(trace_masks.system_mask, _TRACE_MAX_SYSTEM_NUM,
                       _TRACE_ENTER_SYSTEM, on);
            return EOK;
        case RTMUX_TRACE_COMM:
            trace_bits(trace_masks.comm_mask, _TRACE_MAX_COMM_NUM,
                       _TRACE_ENTER_COMM, on);
            return EOK;
        default:
            return check_class(class);
        }
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_SETCLASSFAST):
    case _TRACE_GET_FLAG(RTMUX_TRACE_SETCLASSWIDE): {
        unsigned class = *(++c_p);
        bool on = op == _TRACE_GET_FLAG(RTMUX_TRACE_SETCLASSWIDE);
        unsigned ncalls = (unsigned) ksys_call_entry_num;

        switch (class) {
        case RTMUX_TRACE_KCALL:
            trace_bits(trace_masks.ksys_call_masks, ncalls,
                       _TRACE_CALL_ARG_WIDE | _TRACE_CALL_RET_WIDE, on);
            return EOK;
        case RTMUX_TRACE_KCALLENTER:
            trace_bits(trace_masks.ksys_call_masks, ncalls,
                       _TRACE_CALL_ARG_WIDE, on);
            return EOK;
        case RTMUX_TRACE_KCALLEXIT:
            trace_bits(trace_masks.ksys_call_masks, ncalls,
                       _TRACE_CALL_RET_WIDE, on);
            return EOK;
        case RTMUX_TRACE_SYSTEM:
            trace_bits(trace_masks.system_mask, _TRACE_MAX_SYSTEM_NUM,
                       _TRACE_SYSTEM_ARG_WIDE, on);
            return EOK;
        case RTMUX_TRACE_COMM:
            trace_bits(trace_masks.comm_mask, _TRACE_MAX_COMM_NUM,
                       _TRACE_COMM_ARG_WIDE, on);
            return EOK;
        case RTMUX_TRACE_THREAD:
            trace_bits(&trace_masks.th_mask, 1, _TRACE_THREAD_ARG_WIDE, on);
            return EOK;
        default:
            return check_class(class);
        }
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_ADDEVENT):
    case _TRACE_GET_FLAG(RTMUX_TRACE_DELEVENT): {
        unsigned class = *(++c_p);
        bool on = op == _TRACE_GET_FLAG(RTMUX_TRACE_ADDEVENT);
        unsigned ncalls = (unsigned) ksys_call_entry_num;

        switch (class) {
        case RTMUX_TRACE_EMPTY:
            return EOK;
        case RTMUX_TRACE_USER: {
            uint32_t code = *(++c_p);

            if (code > RTMUX_TRACE_USERLAST)
                return EINVAL;
            trace_bits(&trace_masks.user_mask[code], 1, _TRACE_ENTER_USER, on);
            return EOK;
        }
        case RTMUX_TRACE_CONTROL:
            trace_bits(&trace_masks.control_mask, 1, *(++c_p), on);
            return EOK;
        case RTMUX_TRACE_PROCESS:
            trace_bits(&trace_masks.pr_mask, 1, *(++c_p), on);
            return EOK;
        case RTMUX_TRACE_THREAD:
            trace_bits(&trace_masks.th_mask, 1, *(++c_p), on);
            return EOK;
        case RTMUX_TRACE_VTHREAD:
            trace_bits(&trace_masks.vth_mask, 1, *(++c_p), on);
            return EOK;
        case RTMUX_TRACE_KCALL:
            return trace_bits_at(trace_masks.ksys_call_masks, ncalls, *(++c_p),
                                 _TRACE_ENTER_CALL | _TRACE_EXIT_CALL, on);
        case RTMUX_TRACE_KCALLENTER:
            return trace_bits_at(trace_masks.ksys_call_masks, ncalls, *(++c_p),
                                 _TRACE_ENTER_CALL, on);
        case RTMUX_TRACE_KCALLEXIT:
            return trace_bits_at(trace_masks.ksys_call_masks, ncalls, *(++c_p),
                                 _TRACE_EXIT_CALL, on);
        case RTMUX_TRACE_INT:
        case RTMUX_TRACE_INTENTER:
        case RTMUX_TRACE_INTEXIT:
        case RTMUX_TRACE_INT_HANDLER_ENTER:
        case RTMUX_TRACE_INT_HANDLER_EXIT: {
            int l = get_int_level(*(++c_p));
            bool handler = class == RTMUX_TRACE_INT_HANDLER_ENTER ||
                           class == RTMUX_TRACE_INT_HANDLER_EXIT;
            uint32_t bits = _TRACE_EXIT_INT;

            if (class == RTMUX_TRACE_INT)
                bits = _TRACE_ENTER_INT | _TRACE_EXIT_INT;
            else if (class == RTMUX_TRACE_INTENTER ||
                     class == RTMUX_TRACE_INT_HANDLER_ENTER)
                bits = _TRACE_ENTER_INT;
            if (l < 0)
                return ENOTSUP;
            return trace_bits_at(
                handler ? trace_masks.int_handler_masks : trace_masks.int_masks,
                _TRACE_MAX_INT_NUM, (unsigned) l, bits, on);
        }
        case RTMUX_TRACE_SYSTEM:
            return trace_bits_at(trace_masks.system_mask, _TRACE_MAX_SYSTEM_NUM,
                                 *(++c_p), _TRACE_ENTER_SYSTEM, on);
        case RTMUX_TRACE_COMM:
            return trace_bits_at(trace_masks.comm_mask, _TRACE_MAX_COMM_NUM,
                                 *(++c_p), _TRACE_ENTER_COMM, on);
        default:
            return ENOTSUP;
        }
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_SETEVENTFAST):
    case _TRACE_GET_FLAG(RTMUX_TRACE_SETEVENTWIDE): {
        unsigned class = *(++c_p);
        bool on = op == _TRACE_GET_FLAG(RTMUX_TRACE_SETEVENTWIDE);
        unsigned ncalls = (unsigned) ksys_call_entry_num;

        switch (class) {
        case RTMUX_TRACE_KCALL:
            return trace_bits_at(trace_masks.ksys_call_masks, ncalls, *(++c_p),
                                 _TRACE_CALL_ARG_WIDE | _TRACE_CALL_RET_WIDE,
                                 on);
        case RTMUX_TRACE_KCALLENTER:
            return trace_bits_at(trace_masks.ksys_call_masks, ncalls, *(++c_p),
                                 _TRACE_CALL_ARG_WIDE, on);
        case RTMUX_TRACE_KCALLEXIT:
            return trace_bits_at(trace_masks.ksys_call_masks, ncalls, *(++c_p),
                                 _TRACE_CALL_RET_WIDE, on);
        case RTMUX_TRACE_COMM:
            return trace_bits_at(trace_masks.comm_mask, _TRACE_MAX_COMM_NUM,
                                 *(++c_p), _TRACE_COMM_ARG_WIDE, on);
        case RTMUX_TRACE_SYSTEM:
            return trace_bits_at(trace_masks.system_mask, _TRACE_MAX_SYSTEM_NUM,
                                 *(++c_p), _TRACE_SYSTEM_ARG_WIDE, on);
        default:
            return check_class(class);
        }
    }

    /* Event handlers would run a caller address in S-mode: unsupported. */
    case _TRACE_GET_FLAG(RTMUX_TRACE_ADDEVENTHANDLER):
    case _TRACE_GET_FLAG(RTMUX_TRACE_ADDCLASSEVHANDLER):
        if (trace_denied(act) || !(act->flags & RTMUX_FLG_THR_IOPRIV))
            return EPERM;
        return ENOTSUP;
    case _TRACE_GET_FLAG(RTMUX_TRACE_DELEVENTHANDLER):
    case _TRACE_GET_FLAG(RTMUX_TRACE_DELCLASSEVHANDLER):
        return EOK;

    case _TRACE_GET_FLAG(RTMUX_TRACE_SETRINGMODE):
    case _TRACE_GET_FLAG(RTMUX_TRACE_SETLINEARMODE): {
        const uint32_t ring =
            (op == _TRACE_GET_FLAG(RTMUX_TRACE_SETRINGMODE)) ? 1u : 0u;
        tracebuf_t *l_b_p;
        tracebuf_t *b_p;

        /* The tracer's authority, as for ALLOCBUFFER: this resets the whole
         * ring, and the O(buff_num) interrupts-off walk below must not be open
         * to any caller (docs/rt-budgets.md latency).
         */
        if (trace_denied(act))
            return EPERM;

        /* state_spin across the walk, against DEALLOCBUFFER's NULL store;
         * ALLOCBUFFER publishes only a linked ring under it. interrupt_disable
         * + SPINLOCK, as in add_trace_event: the per-buffer lock nests inside,
         * and interrupt_unlock would enable interrupts with state_spin held.
         */
        interrupt_disable();
        SPINLOCK(&trace_masks.state_spin);
        l_b_p = privateptr->tracebuf;
        if (trace_masks.main_flags || !l_b_p) {
            SPINUNLOCK(&trace_masks.state_spin);
            interrupt_enable();
            return ECANCELED;
        }
        trace_masks.ring_mode = ring;
        b_p = l_b_p;
        do {
            SPINLOCK(&b_p->h.spin);
            b_p->h.tail_ptr = b_p->h.begin_ptr;
            b_p->h.num_events = 0;
            b_p->h.flags = ring ? _TRACE_FLAGS_RING : 0u;
            SPINUNLOCK(&b_p->h.spin);
            b_p = b_p->h.next;
        } while (l_b_p != b_p);
        SPINUNLOCK(&trace_masks.state_spin);
        interrupt_enable();

        return EOK;
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_INSERTSCLASSEVENT):
    case _TRACE_GET_FLAG(RTMUX_TRACE_INSERTCCLASSEVENT):
    case _TRACE_GET_FLAG(RTMUX_TRACE_INSERTSUSEREVENT):
    case _TRACE_GET_FLAG(RTMUX_TRACE_INSERTCUSEREVENT):
    case _TRACE_GET_FLAG(RTMUX_TRACE_INSERTUSRSTREVENT):
    case _TRACE_GET_FLAG(RTMUX_TRACE_INSERTEVENT):
    case _TRACE_GET_FLAG(RTMUX_TRACE_STARTNOSTATE):
    case _TRACE_GET_FLAG(RTMUX_TRACE_START):
    case _TRACE_GET_FLAG(RTMUX_TRACE_STOP):
        return trace_event(c_p);
    case _TRACE_GET_FLAG(RTMUX_TRACE_ALLOCBUFFER): {
        unsigned b_n = *++c_p;
        size_t buflen;
        size_t i;
        paddr_t paddr = 0;
        struct pa_quantum *pq;
        tracebuf_t *ptbuf;
        tracebuf_t *base;
        void *paddr_out, *nullp = NULL;
        struct user_slice paddr_slice;

        if (trace_denied(act))
            return EPERM;

        /* Bound b_n: a wrapped size or b_n == 0 would let the header loop write
         * outside the allocation.
         */
        if (b_n == 0 || b_n > _TRACE_MAX_BUFFERS)
            return EINVAL;
        buflen = (size_t) b_n * _TRACEBUFSIZE;

        /* Words 2..3: the paddr-out pointer, checked as a user slice. */
        paddr_out = *(void **) ++c_p;
        if (user_slice_init(act, paddr_out, sizeof paddr, sizeof paddr,
                            USER_SLICE_WR, &paddr_slice) ||
            user_slice_copyout(&paddr_slice, &nullp))
            return EFAULT;
        interrupt_lock(&trace_masks.state_spin);
        if (trace_masks.buff_0_ptr) {
            interrupt_unlock(&trace_masks.state_spin);
            return EEXIST;
        }
        interrupt_unlock(&trace_masks.state_spin);

        /* User-mappable RAM, not kernel heap: tracelogger maps this paddr. */
        pq = pa_alloc((paddr_t) buflen, 0, PAQ_COLOUR_NONE, PAA_FLAG_CONTIG,
                      NULL, restrict_user, 0);
        if (!pq) {
            ptbuf = NULL;
        } else {
            paddr = pa_quantum_to_paddr(pq);
            ptbuf = (tracebuf_t *) CPU_P2V(paddr);
            memset(ptbuf, 0, buflen);
        }
        interrupt_lock(&trace_masks.state_spin);
        if (trace_masks.buff_0_ptr) {
            interrupt_unlock(&trace_masks.state_spin);
            if (pq)
                pa_free(pq, LEN_TO_NQUANTUM(buflen), 0);
            return EEXIST;
        }
        if (!ptbuf) {
            interrupt_unlock(&trace_masks.state_spin);
            return ENOMEM;
        }
        trace_masks.buff_0_ptr = (void *) ptbuf;
        trace_masks.buff_num = b_n;
        trace_masks.max_events = (_TRACELEMENTS - _TRACEBUFEMPTY);
        tracebuf_pq = pq;
        interrupt_unlock(&trace_masks.state_spin);

        /* Link the ring before publishing it: the mode setters walk h.next. */
        base = ptbuf;
        for (i = 0; i < b_n; ++i, ++ptbuf) {
            ptbuf->h.flags = (uint32_t) 0;
            ptbuf->h.num_events = (uint32_t) 0;
            ptbuf->h.ls13_rb_num = (uint32_t) (i << 13);
            ptbuf->h.begin_ptr = (traceevent_t *) &ptbuf->data[0];
            ptbuf->h.tail_ptr = ptbuf->h.begin_ptr;
            ptbuf->h.baseaddr = base;
            ptbuf->h.next = ptbuf + 1;
            memset(&ptbuf->h.spin, 0, sizeof(ptbuf->h.spin));
        }
        (--ptbuf)->h.next = base;

        interrupt_lock(&trace_masks.state_spin);
        privateptr->tracebuf = base;
        interrupt_unlock(&trace_masks.state_spin);

        /* Fault-safe and byte-wise: the caller may have unmapped the page
         * meanwhile, or passed a misaligned pointer.
         */
        if (user_slice_copyout(&paddr_slice, &paddr) != 0)
            return EFAULT;

        return EOK;
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_DEALLOCBUFFER): {
        if (privateptr->tracebuf) {
            uint32_t b_n;

            if (trace_denied(act))
                return EPERM;
            trace_masks.main_flags = (uint32_t) 0;
            interrupt_lock(&trace_masks.state_spin);
            if (!trace_masks.buff_0_ptr) {
                trace_masks.buff_num = (uint32_t) 0;
                interrupt_unlock(&trace_masks.state_spin);
                return EOK;
            }
            b_n = trace_masks.buff_num;
            trace_masks.buff_0_ptr = NULL;
            privateptr->tracebuf = NULL;
            trace_masks.buff_num = (uint32_t) 0;
            interrupt_unlock(&trace_masks.state_spin);

            /* FIX_ME: the freed buffers might still be in use. */
            if (tracebuf_pq) {
                pa_free(tracebuf_pq, LEN_TO_NQUANTUM(b_n * _TRACEBUFSIZE), 0);
                tracebuf_pq = NULL;
            }
        }

        return EOK;
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_FLUSHBUFFER):
        return trace_flushbuffer();
    case _TRACE_GET_FLAG(RTMUX_TRACE_QUERYEVENTS): {
        tracebuf_t *tracebuf;
        uint32_t num_events;

        if (trace_denied(act))
            return EPERM;

        /* One section against DEALLOCBUFFER, as in the mode setters. */
        interrupt_lock(&trace_masks.state_spin);
        tracebuf = privateptr->tracebuf;
        num_events = tracebuf ? tracebuf->h.num_events : 0;
        interrupt_unlock(&trace_masks.state_spin);

        if (!tracebuf)
            return EFAULT;
        SETKSTATUS(act, num_events);

        return ENOERROR;
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_SKIPBUFFER):
    case _TRACE_GET_FLAG(RTMUX_TRACE_OVERWRITEBUFFER):
        trace_masks.skip_buff = op == _TRACE_GET_FLAG(RTMUX_TRACE_SKIPBUFFER);
        return EOK;
    case _TRACE_GET_FLAG(RTMUX_TRACE_QUERYVERSION):
        SETKSTATUS(act, RTMUX_VERSION);
        return ENOERROR;
    case _TRACE_GET_FLAG(RTMUX_TRACE_QUERYSUPPORT):
        SETKSTATUS(act, RTMUX_TRACE_SUPPINSTR);
        return ENOERROR;
    default:
        return ENOTSUP;
    }
}

#else

/* Uninstrumented build: only the RTMUX_TRACE_QUERY* opcodes do anything. The
 * opcode is read fault-safely: this is what a production kernel ships.
 */
int kdecl ksys_trace_event(thread_t *act, struct kcall_args_trace_event *kap)
{
    uint32_t cmd0;

    if (trace_read_cmd(act, kap->data, &cmd0, 1) != EOK)
        return EFAULT;

    switch (_TRACE_GET_FLAG(cmd0)) {
    case _TRACE_GET_FLAG(RTMUX_TRACE_QUERYVERSION):
        SETKSTATUS(act, RTMUX_VERSION);
        return ENOERROR;
    case _TRACE_GET_FLAG(RTMUX_TRACE_QUERYSUPPORT):
        SETKSTATUS(act, RTMUX_TRACE_NOINSTRSUPP);
        return ENOERROR;
    default:
        return trace_event(kap->data);
    }
}

#endif
