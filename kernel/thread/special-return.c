/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <unistd.h>
#include <core/globals.h>
#include <sync-word.h>

/* Isolate the lowest set bit of a nonnegative value */
#define GET_BOTTOM_BIT(v) (((v) & ((v) - 1)) ^ (v))

/* Finish the ConnectDetach that a kill or a cancel of thp takes it out of,
 * between two passes. It stops at SPECRET_PREEMPT's preemption or a reschedule
 * posted on thp (one of its own wakes, say); the loop then gives way,
 * kernel_exit takes a posted reschedule first (RTMUX_ITF_SPECRET_YIELD), and
 * the next special return goes on. The threads that wakes can displace thp: it
 * then takes the kill or cancel, still set, when it next runs.
 * Return value: 1 done with thp still active here, 0 done and displaced, -1
 * stopped at a checkpoint.
 */
static int detach_settled(thread_t *thp)
{
    if (!thp->detach_cop)
        return 1;
    if (!connect_detach_complete(thp, true)) {
        ITF_SET(thp, RTMUX_ITF_SPECRET_YIELD);
        return -1;
    }
    return thp == get_active_thread(get_cpunum());
}

/* Take a condvar wait's mutex again on the way back to user mode. Kept out of
 * specialret: inline, its registers made every pass of specialret, on the IPC
 * and thread paths that never get here, save and restore one more.
 */
static __attribute__((noinline)) void specret_acquire_mutex(thread_t *thp)
{
    /* Saved: sync_mutex_lock() overwrites it, and a condvar timeout must
     * survive.
     */
    int status = (int) KSTATUS(thp);
    sync_t *mutex = thp->args.mu.mutex;
    unsigned long want = SYNC_OWNER(thp);
    bool faulted = false;

    CRASHCHECK(!mutex);

    /* The mutex is user memory, and another thread may have unmapped it while
     * the condvar wait slept: probe it as every sync call does, and fail the
     * wait with EFAULT rather than fault here. On a pass after the lock
     * blocked, an unlock may already have handed thp the mutex; that ownership
     * cannot be undone through a mapping that is gone, and stays with thp until
     * it exits (docs/smp-contract.md).
     */
    if (sync_probe(thp, mutex) != EOK) {
        kcall_err(thp, EFAULT);
        faulted = true;
    } else if ((sync_word_load(&mutex->owner, SYNC_WORD_GONE) &
                RTMUX_SYNC_OWNER_MASK) != want) {
        sync_mutex_lock(thp, mutex, 0);

        /* Blocked: thp may already own the mutex and be running on another
         * hart, whose specialret pass restores the depth and the status. Touch
         * nothing more.
         */
        if (thp != get_active_thread(get_cpunum()))
            return;

        /* Unmapped since the probe above: the lock's own probe failed it, and
         * the mutex is not to be read again.
         */
        faulted = (int) KSTATUS(thp) == -EFAULT;
    }

    /* Restore the depth (incr, normally zero, is the condvar wait's saved
     * depth) only when we own the mutex: a failed lock (KSTATUS set) must not
     * leave a depth on a mutex held by someone else. Clear the flag either way,
     * or a lasting error would retry here for ever.
     */
    if (!faulted) {
        unsigned long owner = sync_word_load(&mutex->owner, SYNC_WORD_GONE);

        if (owner == SYNC_WORD_GONE) {
            kcall_err(thp, EFAULT);
            faulted = true;
        } else if ((owner & RTMUX_SYNC_OWNER_MASK) == want) {
            sync_word_store(&mutex->count,
                            sync_word_load(&mutex->count, 0) +
                                (unsigned long) thp->args.mu.incr);
        }
    }
    atomic_clr((volatile unsigned *) &thp->flags, RTMUX_FLG_THR_ACQUIRE_MUTEX);

    /* A timeout overrides a successful lock only: after a failed one the caller
     * holds no mutex, and ETIMEDOUT would say otherwise.
     */
    if (!faulted && status == -ETIMEDOUT && (int) KSTATUS(thp) == EOK)
        SETKSTATUS(thp, status);
}

/* Run thp's RTMUX_FLG_THR_SPECRET_MASK work, one bit at a time, with user
 * memory reachable. A pass may fault or be preempted, so the loop rechecks the
 * active thread and the per-CPU pc_in_specret after each; a fault clears the
 * bit being run (inspecret) and signals the thread.
 */
void specialret_attr specialret(thread_t *thp)
{
    int flags, settled;

#ifndef NDEBUG
    if (pcpu_array[get_cpunum()].pc_in_specret)
        crash();
#endif
    specret_kernel();

    while ((flags = (thp->flags & RTMUX_FLG_THR_SPECRET_MASK))) {
        SPECRET_PREEMPT(thp);
        switch ((inspecret = GET_BOTTOM_BIT(flags))) {
        case RTMUX_FLG_THR_TO_BE_STOPPED:
            inject_stop_window(thp);
            thread_stop_self(thp);
            break;

        case RTMUX_FLG_THR_RCVINFO: {
            struct _msg_info *mep = thp->args.ri.info;
            connect_t *cop = thp->args.ri.cop;
            thread_t *thp2 = thp->args.ri.thp;

            if (cop->channel->flags & RTMUX_FLG_CHF_GLOBAL) {
                mep->priority = (int16_t) thp->args.ri.value;
                mep->msglen = (uint32_t) thp->args.ri.id;
            } else {
                get_rcvinfo(thp2, -1, cop, mep);
                if ((thp->flags & RTMUX_FLG_THR_SHORT_MSG) == 0) {
                    /* No short message follows: thp is done with thp2's control
                     * block.
                     */
                    thp2->restart = 0;
                    atomic_clr((volatile unsigned *) &thp2->internal_flags,
                               RTMUX_ITF_SPECRET_PENDING);
                } else {
                    if ((uint32_t) xferlen(thp, thp->args.ri.rmsg,
                                           thp->args.ri.rparts) < mep->msglen) {
                        mep->msglen = (uint32_t) xferlen(thp, thp->args.ri.rmsg,
                                                         thp->args.ri.rparts);
                    }
                }
            }
            atomic_clr((volatile unsigned *) &thp->flags,
                       RTMUX_FLG_THR_RCVINFO);

            break;
        }

        case RTMUX_FLG_THR_SHORT_MSG: {
            int status = 0;
            thread_t *thp2 = thp->short_msg_source;

#ifndef NDEBUG

            /* thp == thp2 for a reply; for a send, thp2 is the sender and is
             * reply-blocked.
             */
            if (thp != thp2 && thp2->state != STATE_REPLY &&
                thp2->state != STATE_NET_REPLY)
                crash();
#endif

            status =
                xfer_cpy_diov(thp, thp->args.ri.rmsg, thp2->args.msbuff.buff,
                              thp->args.ri.rparts, thp2->args.msbuff.msglen);

            atomic_clr((volatile unsigned *) &thp->flags,
                       RTMUX_FLG_THR_SHORT_MSG | RTMUX_FLG_THR_BUFF_MSG);

            if (thp != thp2) {
                atomic_clr((volatile unsigned *) &thp2->internal_flags,
                           RTMUX_ITF_SPECRET_PENDING);
            }

            /* RCVINFO, a lower bit, has already run. */
            thp2->restart = 0;

            if (status) {
                kcall_err(thp, EFAULT);
                if (thp != thp2) {
                    /* A server fault while receiving fails the client too. */
                    force_ready(thp2, EFAULT);
                }
            }
            break;
        }

        case RTMUX_FLG_THR_NOTIFICATION: {
            int status;

            status =
                xfernotification(thp, thp->args.ri.rmsg, thp->args.ri.rparts,
                                 (uint32_t) thp->args.ri.code,
                                 thp->args.ri.value, (int32_t) thp->args.ri.id);

            if (!status && thp->args.ri.info)
                status = xfer_memcpy(thp->args.ri.info, &thp->args.ri.origin,
                                     sizeof(thp->args.ri.origin));
            atomic_clr((volatile unsigned *) &thp->flags,
                       RTMUX_FLG_THR_NOTIFICATION);
            if (status) {
                kcall_err(thp, EFAULT);
            }

            break;
        }

        /* Both writebacks use xfer_memcpy: the page may have been unmapped
         * since the kcall checked the pointer, and this path arms no fault
         * handler of its own (xfer_memcpy also avoids the FP register traffic
         * of a struct copy). A failed writeback reports EFAULT and still clears
         * the flag, or the arm would re-run forever.
         */
        case RTMUX_FLG_THR_NANOSLEEP: {
            int status = 0;

            if (thp->args.to.timeptr) {
                status =
                    xfer_memcpy(thp->args.to.timeptr, &thp->args.to.left.nsec,
                                sizeof(*thp->args.to.timeptr));
            }

            atomic_clr((volatile unsigned *) &thp->flags,
                       RTMUX_FLG_THR_NANOSLEEP);
            if (status) {
                kcall_err(thp, EFAULT);
            }
            break;
        }

        case RTMUX_FLG_THR_JOIN: {
            int status = 0;

            if (thp->args.jo.statusptr) {
                status =
                    xfer_memcpy(thp->args.jo.statusptr, &thp->args.jo.status,
                                sizeof(thp->args.jo.status));
            }

            atomic_clr((volatile unsigned *) &thp->flags, RTMUX_FLG_THR_JOIN);
            if (status) {
                kcall_err(thp, EFAULT);
            }
            break;
        }

        case RTMUX_FLG_THR_WAAA:
            thread_specret(thp);
            break;

        case RTMUX_FLG_THR_ACQUIRE_MUTEX:
            specret_acquire_mutex(thp);
            break;

        case RTMUX_FLG_THR_CANCELSELF:
            if ((settled = detach_settled(thp)) < 0)
                goto give_way;
            if (!settled)
                break;
            atomic_or((volatile unsigned *) &thp->flags,
                      RTMUX_FLG_THR_KCALL_ERR_SET);
            SETKIP_FUNC(thp, thp->process->canstub);
            atomic_clr((volatile unsigned *) &thp->flags,
                       RTMUX_FLG_THR_CANCELSELF);
            break;

        /* Do not detach here: thread_destroy also parks an exiting joinable
         * thread on KILLSELF, and detaching would reap it before its joiner
         * arrives. A kill that must not leave a zombie sets DETACHED itself.
         */
        case RTMUX_FLG_THR_KILLSELF:
            if ((settled = detach_settled(thp)) < 0)
                goto give_way;
            if (!settled)
                break;
            atomic_clr((volatile unsigned *) &thp->flags,
                       RTMUX_FLG_THR_KILLSELF);
            thread_destroy(thp);
            break;

        default:
#ifndef NDEBUG
            crash();
#endif
            break;
        }
        if (thp != get_active_thread(get_cpunum()) ||
            pcpu_array[get_cpunum()].pc_in_specret == 0) {
            break;
        }
    }

    unspecret_kernel();
    /* A thread that blocked above may be running on another hart by now. */
    if (thp == get_active_thread(get_cpunum()))
        thp->restart = 0;
    return;

give_way: /* as SPECRET_PREEMPT does */
    unspecret_kernel();
}
