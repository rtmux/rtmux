/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The per-process interrupt list: every interrupt entry an owner process has
 * attached, linked on its process_t.interrupts under its vec_slock, so a detach
 * and a thread teardown find the process's entries without walking
 * interrupt_vector, and claim each one off the list exactly once before
 * interrupt_unlink_locked and interrupt_reap or interrupt_free (core.c) take it
 * out and free it.
 *
 * Built into the kernel and, with INTERRUPT_OWNER_HOST_TEST, into the host test
 * tests/host/test-interrupt-owner.c, which supplies the kernel interfaces used
 * here.
 */

#ifndef INTERRUPT_OWNER_HOST_TEST
#include <core/globals.h>
#endif

/* Link itp on its owner's process_t.interrupts list, under the owner's
 * vec_slock, so thread teardown finds the process's entries without walking
 * interrupt_vector.
 */
void rdecl interrupt_proc_link(process_t *prp, interrupt_t *itp)
{
    interrupt_soul_t *isp = INTR_SOUL(itp);

    kspinlock_lock(&prp->vec_slock);
    isp->proc_next = prp->interrupts;
    if (prp->interrupts)
        INTR_SOUL(prp->interrupts)->proc_pprev = &isp->proc_next;
    isp->proc_pprev = &prp->interrupts;
    prp->interrupts = itp;
    kspinlock_unlock(&prp->vec_slock);
}

/* Take itp, found on its owner's list, off it. Caller holds the owner's
 * vec_slock.
 */
static void interrupt_proc_unlink_locked(interrupt_t *itp)
{
    interrupt_soul_t *isp = INTR_SOUL(itp);

    *isp->proc_pprev = isp->proc_next;
    if (isp->proc_next)
        INTR_SOUL(isp->proc_next)->proc_pprev = isp->proc_pprev;
    isp->proc_next = NULL;
    isp->proc_pprev = NULL;
}

/* Detach prp's interrupt entry with id index and release it.
 *
 * The entry is found on prp's own list, under its vec_slock, and claimed off it
 * in the same lock window, so a detach that races the owner's teardown
 * (interrupt_detach_owned) or another detach of the same id releases it once:
 * the loser no longer finds it. Only an entry on the list is ever read here,
 * and one on the list has not been released, so a slot that teardown has
 * emptied or another attach has reused is never dereferenced. An attach links
 * its entry last, after its level queue; until then its id is not detachable.
 * The walk follows prp's own attach count. Parameters:
 *   prp   : owning process (used to bill the freed object)
 *   index : interrupt_vector slot to detach
 * Return value: EOK once released; ESRCH when prp has no such entry (never
 *               attached, or already claimed by another detach or teardown).
 */
int rdecl interrupt_detach_entry(process_t *prp, unsigned index)
{
    interrupt_t *itp;

    /* The claim and the unlink from interrupt_vector and the level queue are
     * one step under intr_attach_slock: the owner's teardown takes that lock
     * too, so it never finds the list empty while this entry is still where a
     * query, a mask or a new interrupt can reach it and its thread.
     */
    kspinlock_lock(&intr_attach_slock);
    kspinlock_lock(&prp->vec_slock);
    for (itp = prp->interrupts; itp; itp = INTR_SOUL(itp)->proc_next) {
        if ((unsigned) itp->id == index) {
            interrupt_proc_unlink_locked(itp);
            break;
        }
    }
    kspinlock_unlock(&prp->vec_slock);
    if (itp)
        interrupt_unlink_locked(itp);
    kspinlock_unlock(&intr_attach_slock);
    if (!itp)
        return ESRCH;
    interrupt_reap(prp, itp);
    return EOK;
}

/* Release the interrupt entries of prp that the teardown of thread thp ends.
 * With no active thread left, or with thp NULL (an exec replacing the image),
 * that is every entry; otherwise the entries bound to thp, except a
 * process-wide (RTMUX_INTR_FLAGS_PROCESS) one, which moves to a live thread of
 * prp (interrupt_heir_locked), or is released when none can take it. The pass
 * holds intr_attach_slock as well, so a query or a mask that reads an entry's
 * thread under that lock never sees one being retargeted. One pass over prp's
 * own list under its vec_slock claims the entries to release onto a private
 * list (reusing proc_next), and they are released with the lock dropped:
 * release masks the level, flushes the interrupt queues and frees the soul,
 * none of which may run under a PROCVEC lock. The cost follows the process's
 * own attach count, not the system's. Once every entry is unlinked or moved,
 * one intrevent_flush waits out the handlers that may still hold an entry or
 * thp; then the released entries are freed and an interrupt left pending on thp
 * is passed to the heir of an IST attachment that moved
 * (interrupt_heir_replay).
 *
 * Return value: true when the pass released or moved an entry, and so has
 * drained the handlers on every hart after its changes and after the caller's
 * timer hand-over; a caller that must drain them flushes only on false.
 */
bool rdecl interrupt_detach_owned(process_t *prp, thread_t *thp)
{
    interrupt_t *itp, *next, *dead = NULL;
    interrupt_t *replay = NULL; /* an IST attachment that moved */
    int replay_id = -1;
    thread_t *heir = NULL;
    bool heir_looked = false, moved = false;

    kspinlock_lock(&intr_attach_slock);
    kspinlock_lock(&prp->vec_slock);
    for (itp = prp->interrupts; itp; itp = next) {
        next = INTR_SOUL(itp)->proc_next;
        if (thp && prp->num_active_threads != 0 && itp->thread != thp)
            continue;
        if (thp && prp->num_active_threads != 0 &&
            (itp->flags & RTMUX_INTR_FLAGS_PROCESS)) {
            /* One heir for the whole pass: the thread set does not change under
             * vec_slock, so one scan serves every process-wide entry.
             */
            if (!heir_looked) {
                heir = interrupt_heir_locked(prp, thp);
                heir_looked = true;
            }
            if (heir) {
                itp->thread = heir;
                moved = true;
                if (itp->kind == INTR_KIND_THREAD) {
                    replay = itp;
                    replay_id = itp->id;
                }
                continue;
            }
        }
        interrupt_proc_unlink_locked(itp);
        INTR_SOUL(itp)->proc_next = dead;
        dead = itp;
    }
    kspinlock_unlock(&prp->vec_slock);
    for (itp = dead; itp; itp = INTR_SOUL(itp)->proc_next)
        interrupt_unlink_locked(itp);
    kspinlock_unlock(&intr_attach_slock);

    if (!dead && !moved)
        return false;
    intrevent_flush();
    for (itp = dead; itp; itp = next) {
        next = INTR_SOUL(itp)->proc_next;
        interrupt_free(prp, itp);
    }
    if (replay)
        interrupt_heir_replay(prp, thp, heir, replay, replay_id);
    return true;
}
