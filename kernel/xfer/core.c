/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <unistd.h>
#include <setjmp.h>
#include <core/globals.h>
#include <page-refresh.h>

#define XFER_IOV_NUM 32 /* Number of iov's to copy at a time */
_Static_assert(XFER_IOV_NUM <= XFER_MARKED_MAX,
               "a step's dmarked has a bit for each part it maps");

/* Per-hart longjmp target (SET_XFER_ENV/GET_XFER_ENV): a shared one would let a
 * fault on one hart longjmp into another hart's stale frame.
 */
jmp_buf *xfer_env[CONFIG_PROCESSORS_MAX];

/* Preemption mid-transfer: msglen stays as the last completed step recorded it;
 * the restarted call resumes from there.
 */
void xfer_restart(thread_t *thp, CPU_REGISTERS *regs)
{
    (void) thp;
    (void) regs;
    kernel_exit();
}

void xfer_async_restart(thread_t *thp, CPU_REGISTERS *regs)
{
    (void) thp;
    (void) regs;
    kernel_exit();
}

/* The message pass core (xfermsg_run below). It maps the other address space as
 * needed for xferiov() and turns a negative parts count (a flat buffer) into a
 * one-entry iov. vm_ops->as() may switch the current address space, so it may
 * differ on return. On success sthp->args.ms.msglen is the bytes moved; a
 * failure is XFER_SRC_FAULT or XFER_DST_FAULT. sthp->restart and dthp->restart
 * both name sthp while a pass is in progress, so a restart can check it
 * continues the same pass.
 */

#define XFER_FAULTRET(fault)                      \
    SET_XFER_HANDLER(0);                          \
    get_active_thread(get_cpunum())->restart = 0; \
    return fault

/* xfer_skip() went past every entry of the vector. */
#define XFER_SKIP_ALL (-1)

/* The clock is not read yet: it can cost an SBI trap, and most transfers end
 * before their first piece of work does.
 */
void xfer_step_begin(struct xfer_spent *sp)
{
    sp->ents = sp->bytes = sp->unclocked_ents = sp->unclocked_bytes = 0;
}

/* After a piece of work (XFER_STEP_*): true when the transfer should save its
 * cursor and restart, because another thread wants the hart or the kernel
 * entry's budget is used. The clock is read only every XFER_CLOCK_ENTRIES. The
 * budget (act->xfer_deadline, cleared at every entry) is shared by the entry's
 * scans and copy and runs from the end of its first piece, so an entry works
 * two pieces plus XFER_BUDGET_US at most.
 */
bool xfer_piece_done(struct xfer_spent *sp)
{
    thread_t *act = get_active_thread(get_cpunum());
    uint64_t now;

    sp->unclocked_ents += sp->ents;
    sp->unclocked_bytes += sp->bytes;
    sp->ents = sp->bytes = 0;

    /* NEED_PREEMPT sees a wake made on this hart; a remote wake (reschedule
     * IPI) or timeslice end only marks async_flags for the next kernel exit.
     */
    if (GIVE_WAY_DUE(act))
        return true;
    if (sp->unclocked_ents < XFER_CLOCK_ENTRIES &&
        sp->unclocked_bytes < XFER_STEP_BYTES)
        return false;
    sp->unclocked_ents = sp->unclocked_bytes = 0;
    now = r_time();
    if (!act->xfer_deadline) {
        act->xfer_deadline = now + (uint64_t) XFER_BUDGET_US *
                                       (qtimeptr->cycles_per_sec / 1000000U);
        return false;
    }
    if ((int64_t) (now - act->xfer_deadline) < 0)
        return false;
    inject_xfer_budget(act);
    return true;
}

/* Called at every kernel call entry. State a stepped transfer saved (checked
 * iov prefix, copy cursor) belongs to the restart of the call that saved it,
 * recognised by the call number and stack pointer KCALL_RESTART left. Any other
 * entry drops it, so an abandoned call (failed, cancelled, or a signal handler
 * ran first from a deeper frame) leaves nothing a look-alike call could resume
 * from.
 */
void xfer_begin_call(thread_t *act, unsigned num)
{
    unsigned mark = act->xfer_resume;

    act->xfer_deadline = 0; /* a new kernel entry, a new budget */
    if (!mark && !act->xcur.armed && !act->scan[XFER_SCAN_ARRAY].vector &&
        !act->scan[XFER_SCAN_SEND].vector)
        return; /* nothing saved: every call but a restarted transfer */
    act->xfer_resume = 0;
    if (mark == num + 1U && act->xfer_resume_sp == (uintptr_t) KSP(act))
        return;
    act->scan[XFER_SCAN_ARRAY].vector = act->scan[XFER_SCAN_SEND].vector = NULL;
    act->xcur.armed = false;
}

/* Step *iovp over the *offp bytes to skip, leaving *offp the offset into the
 * entry it stops at. With sp set it returns XFER_YIELD, position kept, when the
 * step is over. Each length is read once, under the caller's fault handlers, so
 * another thread cannot change it between test and subtraction.
 * Returns 0, XFER_SKIP_ALL, XFER_YIELD or a fault.
 */
static int xfer_skip(iov_t **iovp,
                     int *partsp,
                     size_t *offp,
                     struct xfer_spent *sp)
{
    jmp_buf env, *old_env = GET_XFER_ENV();
    iov_t *iov = *iovp;
    int parts = *partsp, ret = 0, status;
    size_t off = *offp;

    SET_XFER_ENV(&env);
    if ((status = xfer_setjmp(*GET_XFER_ENV()))) {
        SET_XFER_ENV(old_env);
        return status;
    }
    for (;;) {
        size_t len = GETIOVLEN(iov);

        if (off < len)
            break;
        off -= (unsigned) len;
        if (--parts == 0) {
            ret = XFER_SKIP_ALL;
            break;
        }
        ++iov;
        if (sp && ++sp->ents >= XFER_STEP_ENTRIES && xfer_step_over(sp)) {
            ret = XFER_YIELD;
            break;
        }
    }
    SET_XFER_ENV(old_env);
    *iovp = iov;
    *partsp = parts;
    *offp = off;
    return ret;
}

/* Save the cursor (entry index and offset per side, so the restart resumes in
 * place rather than re-skipping msglen bytes) and arrange for the call to run
 * again. No exit here: XFER_RESTART returns through the call, which releases
 * the peer it claimed under the channel lock, and the trap handler closes the
 * rcvid lookup window on the way out.
 */
static int xfer_yield(thread_t *act,
                      thread_t *dthp,
                      thread_t *sthp,
                      const iov_t *sbase,
                      const iov_t *src,
                      size_t soff,
                      const iov_t *dbase,
                      const iov_t *dst,
                      size_t doff)
{
    act->xcur.msglen = sthp->args.ms.msglen;
    act->xcur.sidx = (uint32_t) (src - sbase);
    act->xcur.soff = soff;
    act->xcur.didx = (uint32_t) (dst - dbase);
    act->xcur.doff = doff;
    act->xcur.armed = true;
    inject_xfer_yield(act);
    SET_XFER_HANDLER(0);
    KCALL_RESTART(act);
    return XFER_RESTART;
}

/* Restart point of every loop of a stepped transfer (uses xfermsg_run's
 * locals). Nothing stops here before this entry has moved something, or a
 * preemption pending at every entry would restart it for ever from the same
 * cursor. A peek never stops here.
 */
#define XFER_CHECKPOINT(src, soff, dst, doff)                                \
    do {                                                                     \
        if (bounded && moved &&                                              \
            (NEED_PREEMPT(act) || xfer_step_over(&spent))) {                 \
            return xfer_yield(act, dthp, sthp, sbase, src, soff, dbase, dst, \
                              doff);                                         \
        }                                                                    \
    } while (0)

/* map_xfer stopped at its cap over a skip or empty entries: a piece of work. */
#define XFER_MAP_CHECKPOINT(src, soff, dst, doff)                            \
    do {                                                                     \
        if (mode == XFER_ATOMIC) {                                           \
            SET_XFER_HANDLER(0);                                             \
            return XFER_YIELD; /* too sparse a vector for a peek */          \
        }                                                                    \
        spent.ents += XFER_STEP_ENTRIES;                                     \
        if (xfer_piece_done(&spent)) {                                       \
            return xfer_yield(act, dthp, sthp, sbase, src, soff, dbase, dst, \
                              doff);                                         \
        }                                                                    \
    } while (0)

/* A peek at its entry limit stops for good: it has no cursor. */
#define XFER_PEEK_STOP()           \
    do {                           \
        if (mode == XFER_ATOMIC) { \
            SET_XFER_HANDLER(0);   \
            return XFER_YIELD;     \
        }                          \
    } while (0)

#define XFER_SKIP_SIDE(iov, parts, off)                                      \
    do {                                                                     \
        status = xfer_skip(&(iov), &(parts), &(off), sp);                    \
        if (status == XFER_SKIP_ALL) {                                       \
            SET_XFER_HANDLER(0);                                             \
            return 0;                                                        \
        }                                                                    \
        if (status == XFER_YIELD) {                                          \
            XFER_PEEK_STOP();                                                \
            return xfer_yield(act, dthp, sthp, sbase, src, soff, dbase, dst, \
                              doff);                                         \
        }                                                                    \
        if (status) {                                                        \
            XFER_FAULTRET(status);                                           \
        }                                                                    \
    } while (0)

/* 0: entries not checked (roottask, a kernel buffer). */
static uintptr_t xfer_bound(unsigned flags, process_t *prp)
{
    if (flags & (MAPADDR_FLAGS_SYSPRP | MAPADDR_FLAGS_IOVKERNEL))
        return 0;
    return prp->boundary_addr;
}

/* A bounded transfer reads the iov array itself, so it must lie in bound too.
 */
static bool xfer_array_in_bound(const iov_t *iov,
                                unsigned parts,
                                uintptr_t bound)
{
    uintptr_t base = (uintptr_t) iov, last;

    if (!bound)
        return true;
    last = base + (size_t) parts * sizeof(iov_t) - 1;
    return base <= last && WITHIN_BOUNDARY(base, last, bound);
}

/* XFER_STEPPED saves a cursor and returns XFER_RESTART when its step is over;
 * XFER_ATOMIC runs to its end or its entry limit (XFER_YIELD).
 */
enum xfer_mode { XFER_STEPPED, XFER_ATOMIC };

static int xfermsg_run(thread_t *dthp,
                       thread_t *sthp,
                       size_t doff,
                       size_t soff,
                       enum xfer_mode mode,
                       unsigned cap)
{
    const bool bounded = mode == XFER_STEPPED;
    iov_t *dst, *src, *dbase, *sbase;
    int dparts, sparts;
    process_t *prp, *sprp, *dprp;
    unsigned sflags, dflags;
    int status;
    iov_t diov[1], siov[1];
    thread_t *act = get_active_thread(get_cpunum());
    struct xfer_spent spent = {.cap = cap};
    struct xfer_spent *sp = &spent;
    bool resume = false, fresh, moved = false;
    unsigned sall, dall;
    uintptr_t sbound, dbound;

    if (bounded)
        xfer_step_begin(&spent);

    /* Continue a restarted pass only for the same threads, and a bounded one
     * only from its own cursor for the same vectors and offsets.
     */
    fresh = dthp->restart != sthp || sthp->restart != sthp ||
            sthp->args.ms.dthp != dthp;
    if (bounded && !fresh)
        fresh = !(act->xcur.armed && act->xcur.sthp == sthp &&
                  act->xcur.dthp == dthp &&
                  act->xcur.msglen == sthp->args.ms.msglen &&
                  act->xcur.smsg == sthp->args.ms.smsg &&
                  act->xcur.sparts == (int32_t) sthp->args.ms.sparts &&
                  act->xcur.rmsg == dthp->args.ms.rmsg &&
                  act->xcur.rparts == (int32_t) dthp->args.ms.rparts &&
                  act->xcur.soff0 == soff && act->xcur.doff0 == doff);
    if (fresh) {
        sthp->args.ms.msglen = 0;
        sthp->args.ms.dthp = dthp;
        if (bounded) {
            inject_xfer_start(act);
            act->xcur.armed = false;
            act->xcur.sthp = sthp;
            act->xcur.dthp = dthp;
            act->xcur.smsg = sthp->args.ms.smsg;
            act->xcur.sparts = (int32_t) sthp->args.ms.sparts;
            act->xcur.rmsg = dthp->args.ms.rmsg;
            act->xcur.rparts = (int32_t) dthp->args.ms.rparts;
            act->xcur.soff0 = soff;
            act->xcur.doff0 = doff;
        }

        /* The stores above must precede the restart links, or a preemption in
         * between resumes a half-initialised pass; atomic_order() stops the
         * compiler reordering them.
         */
        atomic_order(sthp->restart = dthp->restart = sthp);
    } else if (bounded) {
        resume = true;
    }

    if ((sparts = (int) sthp->args.ms.sparts) == 0) {
        return 0;
    }

    if (sparts < 0) {
        SETIOV(siov, sthp->args.ms.smsg, PARTS_TO_LEN(sparts));
        src = siov;
        sparts = 1;
        sflags = MAPADDR_FLAGS_IOVKERNEL;
    } else {
        if (sparts > XFER_IOV_LIMIT) {
            return XFER_SRC_FAULT;
        }
        src = sthp->args.ms.smsg;
        sflags = 0;
    }

    if (sthp->process->pid == ROOTTASK_PID) {
        sflags |= MAPADDR_FLAGS_SYSPRP;
    }
    sprp = sthp->as_prp;

    if ((dparts = dthp->args.ms.rparts) == 0) {
        return 0;
    }

    if (dparts < 0) {
        SETIOV(diov, dthp->args.ms.rmsg, PARTS_TO_LEN(dparts));
        dst = diov;
        dparts = 1;
        dflags = MAPADDR_FLAGS_WRITE | MAPADDR_FLAGS_IOVKERNEL;
    } else {
        if (dparts > XFER_IOV_LIMIT) {
            return XFER_DST_FAULT;
        }
        dst = dthp->args.ms.rmsg;
        dflags = MAPADDR_FLAGS_WRITE;
    }

    if (dthp->process->pid == ROOTTASK_PID) {
        dflags |= MAPADDR_FLAGS_SYSPRP;
    }
    dprp = dthp->as_prp;

    sflags |= MAPADDR_FLAGS_STEP;
    dflags |= MAPADDR_FLAGS_STEP;

    sbase = src;
    dbase = dst;
    sall = (unsigned) sparts;
    dall = (unsigned) dparts;
    if (resume) {
        if (act->xcur.sidx >= sall) {
            return XFER_SRC_FAULT;
        }
        if (act->xcur.didx >= dall) {
            return XFER_DST_FAULT;
        }
        src += act->xcur.sidx;
        sparts -= (int) act->xcur.sidx;
        soff = act->xcur.soff;
        dst += act->xcur.didx;
        dparts -= (int) act->xcur.didx;
        doff = act->xcur.doff;
    }

    prp = pcpu_array[get_cpunum()].pc_as_prp;

    /* A thread can run directly in a child process (loader_load via
     * thread_create_r) with as_prp NULL; use its process so the cross-as path
     * still applies.
     */
    if (!sprp && sthp->process != prp) {
        sprp = sthp->process;
    }
    if (!dprp && dthp->process != prp) {
        dprp = dthp->process;
    }

    /* Entries read in this address space are checked as they are copied; the
     * other side of a cross-as transfer is checked by map_xfer.
     */
    sbound = xfer_bound(sflags, sprp ? sprp : sthp->process);
    dbound = xfer_bound(dflags, dprp ? dprp : dthp->process);
    if (!xfer_array_in_bound(sbase, sall, sbound)) {
        return XFER_SRC_FAULT;
    }
    if (!xfer_array_in_bound(dbase, dall, dbound)) {
        return XFER_DST_FAULT;
    }

    /* Map the side not in the current address space, or switch to it. */
    if (dprp) {
        if (sprp == prp) {
            if (dprp != prp) {
                iov_t iovlist[XFER_IOV_NUM];
                iov_t uvalist[XFER_IOV_NUM];
                iov_t *dst0;
                size_t doff0;
                uint32_t msglen0;
                int parts;
                int nbytes;
                uint32_t marked;
                struct xfer_walk w;

                if (soff) {
                    SET_XFER_HANDLER(&xfer_src_handlers);
                    XFER_SKIP_SIDE(src, sparts, soff);
                }

                do {
                    XFER_CHECKPOINT(src, soff, dst, doff);
                    SET_XFER_HANDLER(&xfer_dst_handlers);
                    parts = sizeof iovlist / sizeof *iovlist;
                    dst0 = dst;
                    doff0 = doff;
                    msglen0 = sthp->args.ms.msglen;
                    nbytes = vm_ops->map_xfer(prp, dprp, (iov_t **) &dst,
                                              &dparts, &doff, iovlist, uvalist,
                                              &parts, dflags, &marked);
                    if (nbytes <= 0) {
                        xfer_write_step_end();
                        if (nbytes == 0) {
                            break;
                        } else if (nbytes == XFER_MAP_YIELD) {
                            XFER_MAP_CHECKPOINT(src, soff, dst, doff);
                            continue;
                        } else {
                            XFER_FAULTRET(XFER_DST_FAULT);
                        }
                    }
                    dflags |= MAPADDR_FLAGS_NOTFIRST;
                    moved = true;
                    if (bounded)
                        spent.ents += (unsigned) parts;
                    if (dflags & MAPADDR_FLAGS_WRITE)
                        inject_xfer_store_window(dprp);

                    SET_XFER_HANDLER(&xfer_src_handlers);
                    w = (struct xfer_walk) {iovlist, src, parts,  sparts, 0,
                                            soff,    0,   sbound, sp};
                    w.dmarked = marked;
                    w.dfirst = iovlist;
                    w.duva = uvalist;
                    w.dprp = dprp;
                    status = xferiov(sthp, &w);

                    /* Mark the pages written: the bytes counted, plus one after
                     * a source fault mid-copy, whose chunk (within one tracked
                     * page) may have written some uncounted bytes. An
                     * unreadable or refused entry wrote nothing past the count,
                     * and a yield is exact (whole chunks).
                     */
                    if (dflags & MAPADDR_FLAGS_WRITE)
                        mm_xfer_stored(
                            dprp, uvalist, iovlist, parts,
                            (size_t) (sthp->args.ms.msglen - msglen0) +
                                (status == XFER_SRC_FAULT && w.in_copy ? 1
                                                                       : 0));
                    /* The copy and its marks are made: a refresh may look. */
                    xfer_write_step_end();
                    if (status != 0) {
                        if (status == XFER_YIELD) {
                            XFER_PEEK_STOP();
                            return xfer_yield(
                                act, dthp, sthp, sbase, w.src, w.soff, dbase,
                                dst0, doff0 + (sthp->args.ms.msglen - msglen0));
                        }
                        XFER_FAULTRET(status);
                    }
                    if (dparts == 0) {
                        break;
                    }
                    src = w.src;
                    sparts = w.sparts;
                    soff = w.soff;
                } while (sparts);
                SET_XFER_HANDLER(0);
                return 0;
            } else { /* end for (dprp != prp) */
                /* sprp == dprp == prp */
            }
        } else if (sprp) { /* end for (sprp == prp) */
            iov_t iovlist[XFER_IOV_NUM];
            iov_t *src0;
            size_t soff0;
            uint32_t msglen0;
            int parts;
            int nbytes;
            struct xfer_walk w;

            if (doff) {
                SET_XFER_HANDLER(&xfer_dst_handlers);
                XFER_SKIP_SIDE(dst, dparts, doff);
            }

            do {
                XFER_CHECKPOINT(src, soff, dst, doff);
                SET_XFER_HANDLER(&xfer_src_handlers);

                parts = sizeof iovlist / sizeof *iovlist;
                src0 = src;
                soff0 = soff;
                msglen0 = sthp->args.ms.msglen;
                nbytes =
                    vm_ops->map_xfer(prp, sprp, (iov_t **) &src, &sparts, &soff,
                                     iovlist, NULL, &parts, sflags, NULL);

                if (nbytes <= 0) {
                    if (nbytes == 0) {
                        break;
                    } else if (nbytes == XFER_MAP_YIELD) {
                        XFER_MAP_CHECKPOINT(src, soff, dst, doff);
                        continue;
                    } else {
                        XFER_FAULTRET(XFER_SRC_FAULT);
                    }
                }
                sflags |= MAPADDR_FLAGS_NOTFIRST;
                moved = true;
                if (bounded)
                    spent.ents += (unsigned) parts;

                w = (struct xfer_walk) {dst, iovlist, dparts, parts, doff,
                                        0,   dbound,  0,      sp};
                if ((status = xferiov(sthp, &w)) != 0) {
                    if (status == XFER_YIELD) {
                        XFER_PEEK_STOP();
                        return xfer_yield(
                            act, dthp, sthp, sbase, src0,
                            soff0 + (sthp->args.ms.msglen - msglen0), dbase,
                            w.dst, w.doff);
                    }
                    XFER_FAULTRET(status);
                }
                if (sparts == 0) {
                    break;
                }
                dst = w.dst;
                dparts = w.dparts;
                doff = w.doff;

            } while (dparts);
            SET_XFER_HANDLER(0);
            return 0;
        } else { /* end for (sprp) */
            if (dprp != prp) {
                vm_ops->as(dprp, &pcpu_array[get_cpunum()].pc_as_prp);
                XFER_CHECKPOINT(src, soff, dst, doff);
            }
        }
    } else {
        if (sprp != prp) {
            if (sprp) {
                vm_ops->as(sprp, &pcpu_array[get_cpunum()].pc_as_prp);
                XFER_CHECKPOINT(src, soff, dst, doff);
            }
        }
    }


    if (doff) {
        SET_XFER_HANDLER(&xfer_dst_handlers);
        XFER_SKIP_SIDE(dst, dparts, doff);
    }

    SET_XFER_HANDLER(&xfer_src_handlers);
    if (soff) {
        XFER_SKIP_SIDE(src, sparts, soff);
    }

    {
        struct xfer_walk w = {dst,  src,    dparts, sparts, doff,
                              soff, dbound, sbound, sp};

        status = xferiov(sthp, &w);
        if (status == XFER_YIELD) {
            XFER_PEEK_STOP();
            return xfer_yield(act, dthp, sthp, sbase, w.src, w.soff, dbase,
                              w.dst, w.doff);
        }
    }

    SET_XFER_HANDLER(0);
    return status;
}

/* A few bytes to or from a kernel buffer, run to the end whatever is pending:
 * the caller borrows the restart links and byte count of the transfer proper
 * and must put them back. Over max_entries entries it returns XFER_YIELD with
 * the bytes so far counted.
 */
int xfermsg_peek(thread_t *dthp, thread_t *sthp, unsigned max_entries)
{
    return xfermsg_run(dthp, sthp, 0, 0, XFER_ATOMIC, max_entries);
}

/* xfermsg in steps of at most XFER_BUDGET_US per kernel entry (less when a
 * higher-priority thread wants the hart), restarting the call between steps.
 */
int xfermsg_bounded(thread_t *dthp, thread_t *sthp, size_t doff, size_t soff)
{
    int status = xfermsg_run(dthp, sthp, doff, soff, XFER_STEPPED, 0);

    /* A cursor serves only the restart of the call that yielded. */
    if (status != XFER_RESTART) {
        thread_t *act = get_active_thread(get_cpunum());

        act->xcur.armed = false;
    }
    return status;
}
