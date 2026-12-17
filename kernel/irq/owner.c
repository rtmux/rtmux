/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The per-process interrupt list (process_t.interrupts, under vec_slock): a
 * detach or teardown finds the process's entries without walking
 * interrupt_vector and claims each off the list exactly once before core.c
 * unlinks and frees it. Also built into tests/host/test-interrupt-owner.c
 * (INTERRUPT_OWNER_HOST_TEST).
 */

#ifndef INTERRUPT_OWNER_HOST_TEST
#include <core/globals.h>
#endif

/* Link itp on its owner's list under the owner's vec_slock. */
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

/* Caller holds the owner's vec_slock. */
static void interrupt_proc_unlink_locked(interrupt_t *itp)
{
    interrupt_soul_t *isp = INTR_SOUL(itp);

    *isp->proc_pprev = isp->proc_next;
    if (isp->proc_next)
        INTR_SOUL(isp->proc_next)->proc_pprev = isp->proc_pprev;
    isp->proc_next = NULL;
    isp->proc_pprev = NULL;
}

/* Detach and release prp's entry with id index. Found and claimed off prp's
 * list in one vec_slock window, so racing detaches and teardown release it
 * once. Only listed (unreleased) entries are read, so an emptied or reused slot
 * is never dereferenced.
 *
 * Return value: EOK, or ESRCH when prp has no such entry (never attached, or
 * already claimed).
 */
int rdecl interrupt_detach_entry(process_t *prp, unsigned index)
{
    interrupt_t *itp;

    /* Claim and unlink are one step under intr_attach_slock, which teardown
     * takes too: it never finds the list empty while this entry is reachable.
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

/* Release the entries of prp that thp's teardown ends: every entry with no
 * active thread left or thp NULL (exec), else those bound to thp, except a
 * process-wide one, which moves to an heir (or is released if none). Holding
 * intr_attach_slock too means no reader under it sees a thread retargeted.
 * Claimed entries go on a private list (reusing proc_next) and are released
 * with vec_slock dropped: masking, flushing and freeing may not run under a
 * PROCVEC lock. One intrevent_flush then waits out handlers holding an entry or
 * thp before the frees and interrupt_heir_replay.
 * Return value: true when an entry was released or moved, and so the handlers
 * were drained; a caller that must drain them flushes only on false.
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
            /* One heir per pass: the thread set is fixed under vec_slock. */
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
