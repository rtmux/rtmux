/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdarg.h>
#include <core/globals.h>

#if defined(CONFIG_INSTRUMENTATION)

#include <unistd.h>
#include <string.h>

#define _TRACE_CLR_BUFF(b_p)                 \
    {                                        \
        dropped_buffers++;                   \
        dropped_events += b_p->h.num_events; \
        b_p->h.tail_ptr = b_p->h.begin_ptr;  \
        b_p->h.num_events = 0U;              \
        b_p->h.flags = 0U;                   \
    }

static unsigned dropped_events;
static unsigned dropped_buffers;

/* Empty the buffer the ring just advanced onto. Caller holds
 * trace_masks.state_spin and not b_p's spin.
 *
 * A drained linear-mode buffer (FLUSH cleared) still carries its previous
 * fill's count and tail; left as is, each later lap would put one event per
 * buffer and _TRACE_CLR_BUFF would discard bursts' first events (the BEGIN
 * marker a windowed lkl-measure consumer keys on). A buffer still flagged FLUSH
 * is undrained and left for the event path to skip or drop.
 */
static void trace_rearm(tracebuf_t *b_p)
{
    SPINLOCK(&b_p->h.spin);
    if (trace_masks.ring_mode || !(b_p->h.flags & _TRACE_FLAGS_FLUSH)) {
        b_p->h.tail_ptr = b_p->h.begin_ptr;
        b_p->h.num_events = 0U;
    }
    SPINUNLOCK(&b_p->h.spin);
}

/* A buffer is ready. Nothing can attach to the trace hook level, so the
 * consumer polls; only report and reset the drop counters.
 */
int em_event(tracebuf_t *t_b_p)
{
    (void) t_b_p;
    if (dropped_events != 0) {
        if (kopt.loglevel > 2)
            kprintf("INSTR: dropped %u events!\n", dropped_events);
        dropped_events = 0;
    }
    if (dropped_buffers != 0) {
        if (kopt.loglevel > 2)
            kprintf("INSTR: dropped %u buffers!\n", dropped_buffers);
        dropped_buffers = 0;
    }
    return ENOTSUP;
}

void time_em(uint32_t msb, uint32_t lsb)
{
    uint32_t header = _TRACE_MAKE_CODE(get_cpunum(), _TRACE_STRUCT_S,
                                       _TRACE_CONTROL_C, _TRACE_CONTROL_TIME);
    (void) add_trace_event(header, 0, msb, lsb);
}

static int force_emit[_TRACE_MAX_SMP_CPU_NUM];


static uint32_t get_time_off(int init)
{
    static union {
        uint64_t timestamp;
        uint32_t bits[2];
    } ts[_TRACE_MAX_SMP_CPU_NUM];
    uint32_t lsb;
    unsigned cpu = get_cpunum();
    int force;

    force = init || force_emit[cpu];
    force_emit[cpu] = 0;

#if (_TRACE_CLOCK_SWAP != 0)
    if (init)
        memset(ts, 0, sizeof(ts));
#endif
    lsb = ts[cpu].bits[_TRACE_CLOCK_LSB];
    ts[cpu].timestamp = cpu_clock_ticks();
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_INSTRUMENTATION)
    ts[cpu].timestamp -= pcpu_array[cpu].pc_clockcycles_offset;
#endif
    if (ts[cpu].bits[_TRACE_CLOCK_LSB] == lsb) {
        ts[cpu].bits[_TRACE_CLOCK_LSB]++;
    }
    if (force || ts[cpu].bits[_TRACE_CLOCK_LSB] < lsb) {
#if (_TRACE_CLOCK_SWAP != 0)
        static uint32_t msb[_TRACE_MAX_SMP_CPU_NUM];
        if (init) {
            memset(msb, 0, sizeof(msb));
        }
        if (ts[cpu].bits[_TRACE_CLOCK_LSB] < lsb) {
            ++msb[cpu];
        }
        ts[cpu].bits[_TRACE_CLOCK_MSB] = msb[cpu];
#endif
        _TRACE_EMIT_CONTROL_TIME(ts[cpu].bits[_TRACE_CLOCK_MSB],
                                 ts[cpu].bits[_TRACE_CLOCK_LSB]);
    }

    return ts[cpu].bits[_TRACE_CLOCK_LSB];
}

int trace_flushbuffer(void)
{
    tracebuf_t *tracebuf = privateptr->tracebuf;

    if (tracebuf) {
        if (trace_masks.ring_mode) {
            if (!trace_masks.main_flags) {
                (void) em_event(tracebuf);
            } else {
                return ECANCELED;
            }
        } else {
            interrupt_disable();
            SPINLOCK(&trace_masks.state_spin);
            SPINLOCK(&tracebuf->h.spin);
            if (!(tracebuf->h.flags & _TRACE_FLAGS_FLUSH)) {
                tracebuf_t *b_p = tracebuf->h.next;

                tracebuf->h.flags |= _TRACE_FLAGS_FLUSH;

                privateptr->tracebuf = b_p;

                SPINUNLOCK(&tracebuf->h.spin);
                trace_rearm(b_p);
                SPINUNLOCK(&trace_masks.state_spin);

                memset(&force_emit, 0xff, sizeof(force_emit));
                (void) em_event(tracebuf);
            } else {
                SPINUNLOCK(&tracebuf->h.spin);
                SPINUNLOCK(&trace_masks.state_spin);
            }
            interrupt_enable_unnested();
        }

        return EOK;
    } else {
        return EFAULT;
    }
}

void th_em_st(thread_t *thp, uint32_t s, unsigned cpu)
{
    unsigned bufsize;
    CRASHCHECK(TYPE_MASK(thp->type) != TYPE_THREAD);
    if (_TRACE_THPTID(thp, s)) {
        struct buf {
            uint32_t pid;
            uint32_t tid;
            uint32_t priority;
            uint32_t policy;
            /* present only with an external scheduler */
            uint32_t partition_id;
            uint32_t sched_flags; /* CRITICAL_RUN_* (macros.h) */
        } buf;
        uint32_t header =
            _TRACE_MAKE_CODE(cpu, _TRACE_STRUCT_S, _TRACE_PR_TH_C, s);
        buf.pid = (uint32_t) thp->process->pid;
        buf.tid = (uint32_t) thp->tid + 1;

        if (_TRACE_THREAD_ARG_WIDE & trace_masks.th_mask) {
            buf.priority = thp->priority;
            buf.policy = thp->policy;
            if (scheduler_type != SCHEDULER_TYPE_DEFAULT) {
                buf.partition_id = (uint32_t) thp->dpp->id;
                buf.sched_flags = thp->sched_flags;
                bufsize = sizeof(buf);
            } else {
                bufsize = offsetof(struct buf, partition_id);
            }
            add_trace_buffer(header, (void *) &buf, _TRACE_ROUND_UP(bufsize));
        } else {
            (void) add_trace_event(header, 0, buf.pid, buf.tid);
        }
    }
}

/* A process/thread class event of code c carrying d_1 and d_2. */
static void pr_th_em(uint32_t c, uint32_t d_1, uint32_t d_2)
{
    (void) add_trace_event(
        _TRACE_MAKE_CODE(get_cpunum(), _TRACE_STRUCT_S, _TRACE_PR_TH_C, c), 0,
        d_1, d_2);
}

static uint32_t pr_ppid(const process_t *prp)
{
    return prp->parent ? (uint32_t) prp->parent->pid : 0;
}

void th_em_cd(thread_t *thp, uint32_t s, uint32_t c)
{
    CRASHCHECK(TYPE_MASK(thp->type) != TYPE_THREAD);
    if (_TRACE_THPTID(thp, s))
        pr_th_em(c, (uint32_t) thp->process->pid, (uint32_t) thp->tid + 1);
}

void pr_em_create(process_t *prp, pid_t pid)
{
    pr_th_em(_TRACE_PR_TH_CREATE_P, pr_ppid(prp), (uint32_t) pid);
}

void pr_em_destroy(process_t *prp, pid_t pid)
{
    pr_th_em(_TRACE_PR_TH_DESTROY_P, pr_ppid(prp), (uint32_t) pid);
}

/* The name lives in root_process_t: emit "?"; consumers read /proc/<pid>/name.
 */
void pr_em_create_name(process_t *prp)
{
    add_trace_d2_string(_TRACE_MAKE_CODE(get_cpunum(), 0, _TRACE_PR_TH_C,
                                         _TRACE_PR_TH_CREATE_P_NAME),
                        pr_ppid(prp), (uint32_t) prp->pid, "%s", "?");
}

/* A NULL name still emits an event (a name reset). */
void th_em_name(thread_t *thp)
{
    struct {
        uint32_t pid;
        uint32_t tid;
        char name[_TRACE_MAX_STR_SIZE];
    } buf;
    uint32_t header;

    header =
        _TRACE_MAKE_CODE(get_cpunum(), 0, _TRACE_PR_TH_C, _TRACE_PR_TH_NAME_T);
    buf.pid = (uint32_t) thp->process->pid;
    buf.tid = (uint32_t) thp->tid + 1;
    if (thp->name) {
        STRLCPY(buf.name, thp->name, sizeof(buf.name));
    } else {
        buf.name[0] = '\0';
    }

    add_trace_d2_string(header, buf.pid, buf.tid, "%s", buf.name);
}

void vth_em_cd(thread_t *vthp, uint32_t s, uint32_t c)
{
    CRASHCHECK(TYPE_MASK(vthp->type) != TYPE_VTHREAD);
    if (_TRACE_VTHPTID(vthp, s))
        pr_th_em(c, (uint32_t) vthp->process->pid, (uint32_t) vthp->tid + 1);
}

void vth_em_st(thread_t *vthp, uint32_t s)
{
    CRASHCHECK(TYPE_MASK(vthp->type) != TYPE_VTHREAD);
    if (_TRACE_VTHPTID(vthp, s))
        pr_th_em(_TRACE_MAX_TH_STATE_NUM + s, (uint32_t) vthp->process->pid,
                 (uint32_t) vthp->tid + 1);
}

/* The server pid of cop's channel: 0 for the remote IPC channel, ~0 if none. */
static uint32_t comm_chan_pid(const connect_t *cop)
{
    if (cop->channel == remote_ipc.chp)
        return 0U;
    if (cop->channel && cop->channel->process)
        return (uint32_t) cop->channel->process->pid;
    return ~0U;
}

static void comm_ev(uint32_t ev, uint32_t srcvid, uint32_t pid)
{
    (void) add_trace_event(
        _TRACE_MAKE_CODE(get_cpunum(), _TRACE_STRUCT_S, _TRACE_COMM_C, ev), 0,
        srcvid, pid);
}

void comm_exe_em(connect_t *cop, uint32_t srcvid, uint32_t ev)
{
    uint32_t pid;

    switch (ev) {
    case RTMUX_TRACE_COMM_SNOTIFICATION_EXE:
    case RTMUX_TRACE_COMM_SNOTIFICATION_DIS:
    case RTMUX_TRACE_COMM_SNOTIFICATION_DEA:
    case RTMUX_TRACE_COMM_SNOTIFICATION_UN:
        pid = comm_chan_pid(cop);
        break;
    case RTMUX_TRACE_COMM_SNOTIFICATION_QUN:
        pid = 0U;
        break;
    default:
        return;
    }
    if (!trace_masks.comm_pid[ev] || trace_masks.comm_pid[ev] == pid)
        comm_ev(ev, srcvid, pid);
}

void comm_em(thread_t *thp, connect_t *cop, uint32_t srcvid, uint32_t ev)
{
    if (!_TRACE_IPCPTID(thp, ev))
        return;
    switch (ev) {
    case RTMUX_TRACE_COMM_SMSG:
    case RTMUX_TRACE_COMM_SNOTIFICATION:
        comm_ev(ev, srcvid, comm_chan_pid(cop));
        break;
    case RTMUX_TRACE_COMM_REPLY:
    case RTMUX_TRACE_COMM_ERROR:
        comm_ev(ev, srcvid, (uint32_t) thp->process->pid);
        break;
    }
}

void trace_emit_irq_claim(intr_level_t *lp, interrupt_t *itp)
{
    uint32_t l = _TRACE_INT_LEV(lp);

    if (_TRACE_ENTER_INT & trace_masks.int_masks[l]) {
        uint32_t pid = 0;
        unsigned cpu = get_cpunum();
        uint32_t header = _TRACE_MAKE_CODE(cpu, _TRACE_STRUCT_S, _TRACE_INT_C,
                                           _TRACE_IRQ_CLAIM_EVENT);

        if (itp && itp->thread && itp->thread->process)
            pid = (uint32_t) itp->thread->process->pid;
        (void) add_trace_event(header, 0, _TRACE_INT_NUM(lp), pid);
    }
}

void trace_emit_ist_dispatch(interrupt_t *itp, thread_t *thp)
{
    uint32_t enabled = 0;
    uint32_t pid = 0;
    uint32_t tid = 0;
    unsigned cpu;
    uint32_t header;
    uint32_t i;

    if (itp) {
        intr_level_t *lp = &interrupt_level[itp->level];

        enabled = trace_masks.int_masks[_TRACE_INT_LEV(lp)];
    } else {
        for (i = 0; i < _TRACE_MAX_INT_NUM; i++) {
            enabled |= trace_masks.int_masks[i];
            if (enabled & _TRACE_EXIT_INT)
                break;
        }
    }
    if (!(_TRACE_EXIT_INT & enabled))
        return;

    if (thp) {
        if (thp->process)
            pid = (uint32_t) thp->process->pid;
        tid = (uint32_t) thp->tid + 1;
    }
    cpu = get_cpunum();
    header = _TRACE_MAKE_CODE(cpu, _TRACE_STRUCT_S, _TRACE_INT_C,
                              _TRACE_IST_DISPATCH_EVENT);
    (void) add_trace_event(header, 0, pid, tid);
}

void trace_emit_pi_boost(thread_t *thp, unsigned old_prio, unsigned new_prio)
{
    uint32_t header;
    uint32_t pid_tid = 0;
    uint32_t old_new;

    if (thp && thp->process) {
        pid_tid = (((uint32_t) thp->process->pid & 0xffffU) << 16) |
                  (((uint32_t) thp->tid + 1U) & 0xffffU);
    }
    old_new = ((uint32_t) (old_prio & 0xffffU) << 16) |
              ((uint32_t) (new_prio & 0xffffU));
    header = _TRACE_MAKE_CODE(get_cpunum(), _TRACE_STRUCT_S, _TRACE_SYSTEM_C,
                              RTMUX_TRACE_SYS_PI_BOOST);
    (void) add_trace_event(header, 0, pid_tid, old_new);
}

static int append_trace_event(uint32_t header,
                              uint32_t d_0,
                              uint32_t d_1,
                              uint32_t d_2,
                              const uint32_t *exit_mask);

/* Emit a KER_CALL exit event (_TRACE_MAX_KER_CALL_NUM + num) carrying the
 * time-CSR ticks the trap dispatcher measured around the handler: a
 * self-contained duration survives events read out of order across buffers.
 *
 * pid and tid (+1) are values, not a thread pointer: a self-reap kcall frees
 * the caller's thread_t and still returns. They are filtered at full width
 * (SETCLASSPID / SETCLASSTID) and only then packed into d_1.
 *
 * One sample is one ecall, not one logical call: a KCALL_RESTART chunk
 * re-enters as a fresh trap. A handler leaving through kernel_exit() (the xfer
 * fault paths) emits nothing. num is already validated below __KSYS_BAD.
 */
void trace_emit_kcall(uint32_t pid, uint32_t tid, unsigned num, uint64_t ticks)
{
    uint32_t header;
    uint32_t pid_tid;

    if (trace_masks.ksys_call_pid[num] &&
        (trace_masks.ksys_call_pid[num] != pid ||
         (trace_masks.ksys_call_tid[num] &&
          trace_masks.ksys_call_tid[num] != tid))) {
        return;
    }

    /* 16 bits each, as pi_boost packs them: lossy above 65535, but d_1 is for
     * attribution only, never pairing.
     */
    pid_tid = ((pid & 0xffffU) << 16) | (tid & 0xffffU);
    header = _TRACE_MAKE_CODE(get_cpunum(), _TRACE_STRUCT_S, _TRACE_KER_CALL_C,
                              _TRACE_MAX_KER_CALL_NUM + num);
    (void) append_trace_event(header, 0, pid_tid, (uint32_t) ticks,
                              &trace_masks.ksys_call_masks[num]);
}


int add_trace_event(uint32_t header, uint32_t d_0, uint32_t d_1, uint32_t d_2)
{
    return append_trace_event(header, d_0, d_1, d_2, NULL);
}

static int append_trace_event(uint32_t header,
                              uint32_t d_0,
                              uint32_t d_1,
                              uint32_t d_2,
                              const uint32_t *exit_mask)
{
    tracebuf_t *t_b_p;
    traceevent_t *e_p;
    uint32_t skip;
    int retry = 2, want_emit = 0, want_next = 0;

    /* Unlocked pre-check keeps an idle instrumented kernel off state_spin. Racy
     * by design: the locked test below is authoritative, and a racing START at
     * worst drops one event.
     */
    if (__atomic_load_n(&trace_masks.main_flags, __ATOMIC_RELAXED) == 0)
        return EOK;

    /* Before any lock: get_time_off may call add_trace_event itself. */
    if (!_TRACE_GET_STRUCT(header)) {
        d_0 = get_time_off(0);
    }
begin:
    interrupt_disable();

    SPINLOCK(&trace_masks.state_spin);
    skip = trace_masks.skip_buff;

    /* A new capture may have disabled this call since the handler ran. Recheck
     * before taking the buffer, including on a retry.
     */
    if (trace_masks.main_flags == 0 ||
        (exit_mask && !(*exit_mask & _TRACE_EXIT_CALL))) {
        SPINUNLOCK(&trace_masks.state_spin);
        interrupt_enable_unnested();
        return EOK;
    }
    t_b_p = privateptr->tracebuf;
    if (!t_b_p) {
        SPINUNLOCK(&trace_masks.state_spin);
        interrupt_enable_unnested();
        return ECANCELED;
    }
    SPINLOCK(&t_b_p->h.spin);

    if (t_b_p->h.flags & _TRACE_FLAGS_FLUSH) {
        if (retry && ((t_b_p->h.flags & _TRACE_FLAGS_WRITING) || skip)) {
            skip = 0;
            privateptr->tracebuf = t_b_p->h.next;
            SPINUNLOCK(&t_b_p->h.spin);
            trace_rearm(privateptr->tracebuf);
            SPINUNLOCK(&trace_masks.state_spin);
            interrupt_enable_unnested();
            retry--;
            goto begin;
        } else {
            if (t_b_p->h.flags & _TRACE_FLAGS_WRITING) {
                SPINUNLOCK(&trace_masks.state_spin);
                SPINUNLOCK(&t_b_p->h.spin);
                dropped_events++;
                interrupt_enable_unnested();
                return EOK;
            }
            _TRACE_CLR_BUFF(t_b_p);
            SPINUNLOCK(&trace_masks.state_spin);
        }
    } else {
        SPINUNLOCK(&trace_masks.state_spin);
    }

    /* A buffer's first event is the buffer control event. */
    if (t_b_p->h.num_events == 0) {
        t_b_p->h.num_events++;
        e_p = (traceevent_t *) t_b_p->h.tail_ptr;
        t_b_p->h.seq_buff_num = ++(trace_masks.send_buff_num);
        t_b_p->h.tail_ptr++;
        e_p->header = _TRACE_MAKE_CODE(get_cpunum(), _TRACE_STRUCT_S,
                                       _TRACE_CONTROL_C, _TRACE_CONTROL_BUFFER);
        e_p->data[0] = d_0;
        e_p->data[1] = t_b_p->h.seq_buff_num;
        e_p->data[2] = 0;
    }
    if (t_b_p->h.num_events < _TRACELEMENTS) {
        t_b_p->h.num_events++;
        e_p = (traceevent_t *) t_b_p->h.tail_ptr;
        t_b_p->h.tail_ptr++;
        e_p->header = header;
        e_p->data[0] = d_0;
        e_p->data[1] = d_1;
        e_p->data[2] = d_2;

        if (t_b_p->h.num_events >= trace_masks.max_events) {
            if (trace_masks.ring_mode) {
                want_next = 1;
            } else {
                if (!in_interrupt()) {
                    want_next = 1;
                    want_emit = 1;
                }
            }
        }
    } else {
        dropped_events++;
    }
    SPINUNLOCK(&t_b_p->h.spin);
    interrupt_enable_unnested();

    if (want_next) {
        interrupt_disable();
        SPINLOCK(&trace_masks.state_spin);
        if (t_b_p == privateptr->tracebuf) {
            tracebuf_t *b_p = t_b_p->h.next;
            if (!trace_masks.ring_mode && want_emit) {
                SPINLOCK(&t_b_p->h.spin);
                t_b_p->h.flags |= _TRACE_FLAGS_FLUSH;
                SPINUNLOCK(&t_b_p->h.spin);
            }
            privateptr->tracebuf = b_p;
            trace_rearm(b_p);
            SPINUNLOCK(&trace_masks.state_spin);
            memset(&force_emit, 0xff, sizeof(force_emit));
            if (want_emit) {
                (void) em_event(t_b_p);
            }
        } else {
            /* Someone else moved it, and flushed it too. */
            SPINUNLOCK(&trace_masks.state_spin);
        }
        interrupt_enable_unnested();
    }
    return EOK;
}

void add_trace_buffer(uint32_t header, uint32_t *b_p, unsigned len)
{
    uint32_t t_s = get_time_off(0);
    int i;

    if (len > (_TRACEDATANUM * 2)) {
        _TRACE_SET_STRUCT(header, _TRACE_STRUCT_CB);
        (void) add_trace_event(header, t_s, b_p[0], b_p[1]);
        _TRACE_SET_STRUCT(header, _TRACE_STRUCT_CC);
        for (i = _TRACEDATANUM, len -= _TRACEDATANUM; i < len;
             i += _TRACEDATANUM) {
            (void) add_trace_event(header, t_s, b_p[i], b_p[i + 1]);
        }
        _TRACE_SET_STRUCT(header, _TRACE_STRUCT_CE);
        if ((len + _TRACEDATANUM) > (i + 1)) {
            (void) add_trace_event(header, t_s, b_p[i], b_p[i + 1]);
        } else {
            (void) add_trace_event(header, t_s, b_p[i], 0);
        }
    } else if (len > _TRACEDATANUM) {
        _TRACE_SET_STRUCT(header, _TRACE_STRUCT_CB);
        (void) add_trace_event(header, t_s, b_p[0], b_p[1]);
        _TRACE_SET_STRUCT(header, _TRACE_STRUCT_CE);
        if (len == (_TRACEDATANUM + 1)) {
            (void) add_trace_event(header, t_s, b_p[2], 0);
        } else {
            (void) add_trace_event(header, t_s, b_p[2], b_p[3]);
        }
    } else if (len > 0) {
        _TRACE_SET_STRUCT(header, _TRACE_STRUCT_S);
        if (len == _TRACEDATANUM) {
            (void) add_trace_event(header, t_s, b_p[0], b_p[1]);
        } else {
            (void) add_trace_event(header, t_s, b_p[0], 0);
        }
    } else {
        _TRACE_SET_STRUCT(header, _TRACE_STRUCT_S);
        (void) add_trace_event(header, t_s, 0, 0);
    }
}

void add_trace_b_init(trace_state_t *st_p)
{
    memset(st_p, 0, sizeof(trace_state_t));
    st_p->time_off = get_time_off(0);
}

void add_trace_b_end(trace_state_t *st_p, uint32_t header)
{
    if (st_p->data_emitted == 0 && st_p->di == 0) {
        return;
    }

    _TRACE_SET_STRUCT(
        header, (st_p->data_emitted) ? _TRACE_STRUCT_CE : _TRACE_STRUCT_S);
    (void) add_trace_event(header, st_p->time_off, st_p->data.idata[0],
                           st_p->data.idata[1]);
}

void add_trace_b_add(trace_state_t *st_p,
                     uint32_t header,
                     char *b_p,
                     unsigned len)
{
    unsigned bufamt, bi;
    unsigned dataamt, amt;

    bi = 0;

    while (bi < len) {
        /* A full buffer with more to come: a begin or continuation event. */
        if (st_p->di == sizeof(st_p->data)) {
            _TRACE_SET_STRUCT(header, (st_p->data_emitted) ? _TRACE_STRUCT_CC
                                                           : _TRACE_STRUCT_CB);
            (void) add_trace_event(header, st_p->time_off, st_p->data.idata[0],
                                   st_p->data.idata[1]);

            st_p->data_emitted = 1;
            st_p->di = 0;
            memset(st_p->data.cdata, 0, sizeof(st_p->data));
        }
        bufamt = len - bi;
        dataamt = sizeof(st_p->data) - st_p->di;
        amt = (bufamt <= dataamt) ? bufamt : dataamt;

        memcpy(st_p->data.cdata + st_p->di, b_p + bi, amt);
        bi += amt;
        st_p->di += amt;
    }
}

void add_trace_iovs(uint32_t header, iov_t *iovs, unsigned iovlen)
{
    trace_state_t state;
    int i;

    add_trace_b_init(&state);

    for (i = 0; i < iovlen; i++) {
        add_trace_b_add(&state, header, GETIOVBASE(iovs + i),
                        (unsigned) GETIOVLEN(iovs + i));
    }

    add_trace_b_end(&state, header);
}

/* All parameters must already be validated: this runs locked from
 * ksys_trace_event and from ISRs, so a bad pointer crashes the kernel.
 */
int trace_event(uint32_t *a_p)
{
    uint32_t flag = _TRACE_GET_FLAG(*a_p);
    uint32_t code;
    unsigned o;

    switch (flag) {
    /* The class of a CLASS event is skipped (o = 1): it is the constant
     * _TRACE_USER_C, never caller data, since a caller class could forge a
     * kernel-call sample (a fake duration in docs/rt-budgets.md rows). Users
     * rely on the code being masked rather than refused.
     */
    case _TRACE_GET_FLAG(RTMUX_TRACE_INSERTSUSEREVENT):
    case _TRACE_GET_FLAG(RTMUX_TRACE_INSERTSCLASSEVENT):
        o = flag == _TRACE_GET_FLAG(RTMUX_TRACE_INSERTSCLASSEVENT);
        code = a_p[1 + o] & RTMUX_TRACE_USERLAST;
        if (trace_masks.user_mask[code]) {
            (void) add_trace_event(
                _TRACE_MAKE_CODE(get_cpunum(), _TRACE_STRUCT_S, _TRACE_USER_C,
                                 code),
                0, a_p[2 + o], a_p[3 + o]);
        }
        return EOK;
    case _TRACE_GET_FLAG(RTMUX_TRACE_INSERTCUSEREVENT):
    case _TRACE_GET_FLAG(RTMUX_TRACE_INSERTCCLASSEVENT):
        o = flag == _TRACE_GET_FLAG(RTMUX_TRACE_INSERTCCLASSEVENT);
        code = a_p[1 + o] & RTMUX_TRACE_USERLAST;
        if (trace_masks.user_mask[code]) {
            add_trace_buffer(
                _TRACE_MAKE_CODE(get_cpunum(), 0, _TRACE_USER_C, code),
                TRACE_UNPACK_PTR(uint32_t *, a_p[2 + o], a_p[3 + o]),
                (uint32_t) a_p[4 + o]);
        }
        return EOK;
    case _TRACE_GET_FLAG(RTMUX_TRACE_INSERTUSRSTREVENT): {
        code = *(a_p + 1) & RTMUX_TRACE_USERLAST;
        if (trace_masks.user_mask[code]) {
            trace_state_t t_s;
            uint32_t h = _TRACE_MAKE_CODE(get_cpunum(), 0, _TRACE_USER_C, code);
            char *str = TRACE_UNPACK_PTR(char *, *(a_p + 2), *(a_p + 3));
            uint32_t l = (uint32_t) strlen(str) + 1;

            add_trace_b_init(&t_s);
            add_trace_b_add(&t_s, h, str, l);
            add_trace_b_end(&t_s, h);
        }

        return EOK;
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_INSERTEVENT): {
        (void) add_trace_event(*(a_p + 1), *(a_p + 2), *(a_p + 3), *(a_p + 4));

        return EOK;
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_STOP): {
        if (trace_masks.main_flags && trace_masks.ring_mode) {
            tracebuf_t *t_b_p = privateptr->tracebuf;

            if (trace_masks.main_flags && t_b_p) {
                (void) em_event(t_b_p);
            } else {
                return ECANCELED;
            }
        }
        trace_masks.main_flags = 0;

        return EOK;
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_STARTNOSTATE): {
        if (!privateptr->tracebuf)
            return ECANCELED;
        if (trace_masks.main_flags)
            return EOK;
        trace_masks.main_flags = 1;

        return EOK;
    }
    case _TRACE_GET_FLAG(RTMUX_TRACE_START): {
        thread_t *thp;
        process_t *prp;
        unsigned i_1;
        unsigned i_2;

        if (!privateptr->tracebuf)
            return ECANCELED;
        if (trace_masks.main_flags)
            return EOK;
        trace_masks.main_flags = 1;
        (void) get_time_off(1);
        sched_trace_initial_parms();
        for (i_1 = 1; i_1 < process_vector.nentries;
             ++i_1) { /* Dump sys. state including */
            if (VECP(prp, &process_vector,
                     i_1)) { /* process names and task IDs */
                _TRACE_PR_EMIT_CREATE_NAME(prp);
                for (i_2 = 0; i_2 < prp->threads.nentries; ++i_2) {
                    if (VECP(thp, &prp->threads, i_2)) {
                        _TRACE_TH_EMIT_CREATE(thp);
                        _TRACE_TH_EMIT_STATE_ONCPU(thp, thp->state,
                                                   thp->state == STATE_RUNNING
                                                       ? thp->runcpu
                                                       : get_cpunum());
                        if (thp->name) {
                            _TRACE_TH_EMIT_NAME(thp);
                        }
                    }
                }
            }
        }

        return EOK;
    }
    default: {
        return ENOTSUP;
    }
    }
}

void add_trace_d2_string(uint32_t header,
                         uint32_t d_1,
                         uint32_t d_2,
                         const char *fmt,
                         ...)
{
    va_list ap;
    uint32_t buff[_TRACE_ROUND_UP(_TRACE_MAX_STR_SIZE) + 2];
    uint32_t l;

    buff[0] = d_1;
    buff[1] = d_2;
    va_start(ap, fmt);
    l = (uint32_t) kvsnprintf((char *) (buff + 2),
                              sizeof(buff) - ((2 * sizeof(buff[0])) + 1), fmt,
                              ap);
    add_trace_buffer(header, buff, 2 + _TRACE_ROUND_UP(1 + l));
    va_end(ap);
}

void trace_emit_address(thread_t *thp, uint32_t vaddr)
{
    uint32_t header;

    header = _TRACE_MAKE_CODE(get_cpunum(), _TRACE_STRUCT_S, _TRACE_SYSTEM_C,
                              RTMUX_TRACE_SYS_ADDRESS);
    (void) add_trace_event(header, 0, vaddr, 0);
}

#else

void trace_emit_pi_boost(thread_t *thp, unsigned old_prio, unsigned new_prio)
{
    (void) thp;
    (void) old_prio;
    (void) new_prio;
}

int trace_event(uint32_t *data)
{
    (void) data;
    return ENOTSUP;
}

#endif

/* Fault-safe read of a caller's trace buffer: ksys_trace_event arms no xfer
 * fault handler, so a bare load of a bad pointer would be an unprivileged
 * kernel crash. Range-check, then xfer_memcpy into a kernel copy (which also
 * closes the TOCTOU window). Call with no lock held: the recovery path does not
 * release a spinlock.
 *
 * Return value: EOK, or EFAULT.
 */
int trace_read_user(thread_t *act, const void *user, void *out, size_t len)
{
    if (!user || !act || !act->process)
        return EFAULT;
    if ((uintptr_t) user + len < (uintptr_t) user ||
        !WITHIN_BOUNDARY((uintptr_t) user, (uintptr_t) user + len,
                         act->process->boundary_addr))
        return EFAULT;
    if (len && xfer_memcpy(out, user, len))
        return EFAULT;

    return EOK;
}

int trace_read_cmd(thread_t *act,
                   const uint32_t *user,
                   uint32_t *out,
                   unsigned words)
{
    return trace_read_user(act, user, out, (size_t) words * sizeof(uint32_t));
}

/* Copy a caller string (cap bytes with the NUL) a page at a time, never reading
 * past the NUL, so one ending at its mapping's edge does not fault. Same
 * no-lock rule.
 *
 * Return value: EOK, EFAULT, or EINVAL with no NUL in cap.
 */
int trace_read_str(thread_t *act, const char *user, char *out, size_t cap)
{
    size_t done = 0;

    while (done < cap) {
        uintptr_t addr = (uintptr_t) user + done;
        size_t n = PGSIZE - (addr & (PGSIZE - 1));
        int rc;

        if (n > cap - done)
            n = cap - done;
        rc = trace_read_user(act, (const char *) addr, out + done, n);
        if (rc != EOK)
            return rc;
        for (size_t i = 0; i < n; i++) {
            if (!out[done + i])
                return EOK;
        }
        done += n;
    }

    return EINVAL;
}
