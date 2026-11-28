/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The mapped-file cleaner's call protocol; see vm-fd-cleaner.h.
 *
 * One word holds it. WANTED is set by every request and cleared by the pass
 * that starts after it, so a pass serves exactly the requests made before it
 * began. RUNNING is held by one pass at a time. OWED says a call is on its way;
 * whoever sets it owns that call, and the generation above the flags names the
 * owner. Every handler call clears it, so an OWED left behind by a call that
 * was in fact coming costs one extra pass at most, never a request without a
 * call.
 *
 * A request sets WANTED, and also OWED and sends when neither a pass runs nor a
 * call is owed; past the highwater mark it sends one more when a call is owed
 * and no pass runs. A call that meets a running pass turns into a request for
 * it: the stale timer or a notification firing while a pass runs is not lost.
 * The pass arms the timer for the zombies it left while it still holds the
 * cleaner, so no later pass's earlier deadline is overwritten by a stale one,
 * and releases with one read-modify-write of the word: a request that came in
 * meanwhile, a timer call consumed inside the window included, is seen there
 * and sent on to a pass of its own. Each call does one pass, so work per call
 * is bounded.
 *
 * Failures. A send that fails falls back to a timer one interval away. A timer
 * that cannot be armed after that leaves the request stranded: WANTED stays,
 * nothing is owed, and the next request, which finds no call owed, sends. A
 * pass that cannot reserve a pool thread arms the timer for its retry, and the
 * timer owes the call only if it has not fired by the release; one that fired
 * inside the pass met it and is sent on like any other request. A timer for the
 * zombies left that cannot be armed strands them as well, because sending on
 * instead would spin a pass per call for as long as the timer keeps failing.
 *
 * The fallback arm of a request is the one arm made without the cleaner held.
 * It puts a needed deadline off by one interval at most: a timer still pending
 * is armed for a whole second after the clock a pass read, and the fallback is
 * for the second after the clock it reads itself, which can be one second on
 * when that second turned in between. The pass that call runs arms the timer
 * again. A handoff's fallback, made after its own pass armed, is the same.
 */

#include "vm-fd-cleaner.h"

/* Make good on the OWED the caller has just set, as state mine: queue a call,
 * or have the timer make one, or give the debt back. The debt is given back
 * only if it is still this caller's: a pass may have started and taken it, and
 * a later request may owe a call of its own by now.
 */
static void owe_call(struct vm_fd_cleaner *c,
                     const struct vm_fd_cleaner_ops *ops,
                     unsigned mine)
{
    unsigned cur;

    if (ops->send() == 0) {
        VM_FD_TALLY(c->sent);
        return;
    }
    if (ops->arm(ops->now() + VM_FD_RETRY_INTERVAL) == 0) {
        VM_FD_TALLY(c->retries);
        return;
    }
    /* WANTED stays set; the next request sees nothing owed and sends. */
    cur = __atomic_load_n(&c->state, __ATOMIC_RELAXED);
    while ((cur & VM_FD_OWED) && !((cur ^ mine) & ~VM_FD_FLAGS)) {
        if (__atomic_compare_exchange_n(&c->state, &cur, cur & ~VM_FD_OWED, 0,
                                        __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            VM_FD_TALLY(c->stranded);
            return;
        }
    }
}

void vm_fd_cleaner_request(struct vm_fd_cleaner *c,
                           const struct vm_fd_cleaner_ops *ops,
                           int urgent)
{
    unsigned cur = __atomic_load_n(&c->state, __ATOMIC_RELAXED);
    unsigned next;

    do {
        next = cur | VM_FD_WANTED;
        if (!(cur & (VM_FD_RUNNING | VM_FD_OWED)))
            next = (next | VM_FD_OWED) + VM_FD_OWE_GEN;
    } while (!__atomic_compare_exchange_n(&c->state, &cur, next, 0,
                                          __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
    if (!(cur & (VM_FD_RUNNING | VM_FD_OWED))) {
        owe_call(c, ops, next);
        return;
    }

    /* An owed call may be slow to come: its sender can be held between setting
     * OWED and sending, or its notification queued at a low sender's priority
     * under a storm of higher ones. Past the highwater mark do not wait for it;
     * send one more at this sender's priority. An extra call costs one pass at
     * most. A running pass looks at WANTED before it lets the cleaner go, so it
     * needs none.
     */
    if (urgent && !(cur & VM_FD_RUNNING) && ops->send() == 0)
        VM_FD_TALLY(c->resent);
    else
        VM_FD_TALLY(c->folded);
}

void vm_fd_cleaner_run(struct vm_fd_cleaner *c,
                       const struct vm_fd_cleaner_ops *ops)
{
    unsigned cur = __atomic_load_n(&c->state, __ATOMIC_RELAXED);
    unsigned next;
    unsigned scan = 0;
    int reserved;
    int need_timer;
    int armed = 0;
    int send_on;
    time_t due = 0;
    time_t now;

    VM_FD_TALLY(c->calls);
    do {
        if (cur & VM_FD_RUNNING)
            next = (cur & ~VM_FD_OWED) | VM_FD_WANTED;
        else
            next = (cur & ~(VM_FD_OWED | VM_FD_WANTED)) | VM_FD_RUNNING;
    } while (!__atomic_compare_exchange_n(&c->state, &cur, next, 0,
                                          __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
    if (cur & VM_FD_RUNNING) {
        VM_FD_TALLY(c->busy);
        return;
    }

    VM_FD_TALLY(c->passes);
    reserved = ops->reserve() == 0;
    if (reserved) {
        scan = ops->scan(&due);
        ops->reserve_done();
    }

    /* Arm while the cleaner is still held: see the top of the file. */
    now = ops->now();
    need_timer = !reserved || (scan & VM_FD_SCAN_DUE);
    if (!reserved || due <= now)
        due = now + VM_FD_RETRY_INTERVAL;
    if (need_timer)
        armed = ops->arm(due) == 0;

    if (ops->window)
        ops->window();

    /* No call is owed while a pass runs, so the one that comes next is this
     * pass's to owe: sent on when anything came in meanwhile (a request, or a
     * call that met this pass, the timer just armed included), else the retry
     * timer's when it was armed and has not fired.
     */
    cur = __atomic_load_n(&c->state, __ATOMIC_RELAXED);
    do {
        send_on = (cur & VM_FD_WANTED) || (scan & VM_FD_SCAN_AGAIN);
        next = cur & ~VM_FD_RUNNING;
        if (send_on || (!reserved && armed))
            next = (next | VM_FD_WANTED | VM_FD_OWED) + VM_FD_OWE_GEN;
        else if (!reserved)
            next |= VM_FD_WANTED;
    } while (!__atomic_compare_exchange_n(&c->state, &cur, next, 0,
                                          __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));

    if (send_on) {
        VM_FD_TALLY(c->handoffs);
        owe_call(c, ops, next);
    } else if (need_timer && !armed) {
        VM_FD_TALLY(c->stranded);
    } else if (!reserved) {
        VM_FD_TALLY(c->retries);
    }
}
