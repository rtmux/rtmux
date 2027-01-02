/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Debug-only fault injection (CONFIG_DEBUG_INJECT). One private call,
 * DEBUG_INJECT, gated by its own capability RTMUX_PRIV_CAP_INJECT, so tests can
 * produce a deterministic stall or allocation failure instead of waiting for a
 * race. With the option off the call is unbound (ENOSYS) and the code is not
 * built. See docs/capability-abi.md.
 */
#ifndef _PRIVATE_INJECT_H
#define _PRIVATE_INJECT_H

#include <stdatomic.h>
#include <stdint.h>

#include "priv-calls.h" /* the RTMUX_PRIV_CAP_* bits INJECT_GRANT_CAPS names */

/* SPIN_IRQOFF(hart, ms): hart busy-waits ms (<= 10000) with interrupts off. */
#define INJECT_OP_SPIN_IRQOFF 1
/* HANG_HART(hart): hart busy-waits for ever with interrupts off. */
#define INJECT_OP_HANG_HART 2

/* SPIN_CONSOLE(hart, ms): SPIN_IRQOFF holding the console lock, so other harts'
 * kprintf waits.
 */
#define INJECT_OP_SPIN_CONSOLE 5

/* FAIL_NEXT_ALLOC(kstat_soul_id, pid): that pool's next object_alloc for pid
 * fails once.
 */
#define INJECT_OP_FAIL_NEXT_ALLOC 3
/* ALLOC_STATUS: ret is 1 if the armed failure was consumed, else 0. */
#define INJECT_OP_ALLOC_STATUS 4

/* FAIL_NEXT_SCHED_SET(pid, count): the next count SchedSet kcalls by pid that
 * lower the caller's own priority fail with EINVAL after applying it, each
 * first waiting a short window with the other harts kicked, so a caller
 * switched out inside the call gets the status there.
 */
#define INJECT_OP_FAIL_NEXT_SCHED_SET 6
/* SCHED_SET_STATUS: ret is how many armed failures have been delivered. */
#define INJECT_OP_SCHED_SET_STATUS 7

/* SCHED_SET_DISPLACED: ret is how many injected failures found their caller
 * switched out (or its switch owed to kernel_exit) when the status was written.
 */
#define INJECT_OP_SCHED_SET_DISPLACED 8

/* FAIL_NEXT_TURNSTILE(pid): the next PI turnstile allocation for pid (condvar
 * reservation or contended lock) fails once. SITE_STATUS(TURNSTILE) reports it.
 */
#define INJECT_OP_FAIL_NEXT_TURNSTILE 9

/* STALL_MUTEX_LOCK(pid, ms): the next contended PI lock by pid stalls ms after
 * publishing its wait and before queueing, chain lock dropped.
 * SITE_STATUS(STALL_LOCK).
 */
#define INJECT_OP_STALL_MUTEX_LOCK 10

/* STALL_FORCE_READY(pid, ms): the next force_ready of a pid thread read as a
 * sync waiter or receiver stalls ms before taking the chain or channel lock.
 * SITE_STATUS(STALL_FORCE_READY).
 */
#define INJECT_OP_STALL_FORCE_READY 11

/* PTE_SUPERPAGE(pid, va): plant a read-only 2 MiB leaf mapping physical page 0
 * at the empty slot va (its table must exist), so a MAP meets a superpage; also
 * clears MANIP_PARTIAL. PTE_CLEAR_SUPERPAGE removes it. The target must be live
 * and not exiting: an address space is freed without waiting for readers.
 */
#define INJECT_OP_PTE_SUPERPAGE 12
#define INJECT_OP_PTE_CLEAR_SUPERPAGE 13

/* PTE_PROBE(pid, va): ret 1 if a valid leaf maps va, 0 if not, -errno for a bad
 * pid or va.
 */
#define INJECT_OP_PTE_PROBE 14

/* MANIP_PARTIAL: ret is the page count the last failed cpu_pte_manipulate MAP
 * had done, as reported to roottask (one 2 MiB call), or 0 if none failed since
 * a PTE_SUPERPAGE.
 */
#define INJECT_OP_MANIP_PARTIAL 15

/* FAIL_PTE_MAP(pid, pages | va): the next MAP of more than pages pages (pages <
 * 4096) in pid stops there with ENOMEM. A page-aligned va limits it to the MAP
 * starting at va (0: any). ALLOC_STATUS reports it; arming clears
 * MANIP_PARTIAL.
 */
#define INJECT_OP_FAIL_PTE_MAP 16

/* STALL_MUTEX_EARLY(pid, ms): as STALL_MUTEX_LOCK, but with the chain lock
 * held, after seeing the mutex busy and before publishing WAITING.
 */
#define INJECT_OP_STALL_MUTEX_EARLY 17

/* STALL_MUTEX_PROPAGATED(pid, ms): as STALL_MUTEX_LOCK, but after lending
 * priority to the owner and before retaking the chain lock.
 */
#define INJECT_OP_STALL_MUTEX_PROPAGATED 18

/* PRIO_SETTLE_STATS(what, ms): 0 deferred settles (K29) run in thread context;
 * 1 recomputations inside force_ready's client departure (must be 0); 2 reset
 * (also ends any hold); 3 deferred settles on idle harts with interrupts off; 4
 * arm a boot-hart idle hold of ms, dispatching nothing once a deferred settle
 * is queued there; 5 holds begun; 6 settles the boot hart ran during a hold.
 */
#define INJECT_OP_PRIO_SETTLE_STATS 19

/* BUSY_SETTLE(pid, spinner << 32 | server): arm one sample of a deferred settle
 * meeting a busy user thread on the boot hart: the next interrupt on the
 * spinner's frame with a settle queued and no resched flag returns without the
 * preemption sentinel, unless the server settled first. BUSY_SETTLE(0, 0)
 * disarms, prints, and returns EOK if the return took the dispatch path and the
 * settle ran, else ENOENT.
 */
#define INJECT_OP_BUSY_SETTLE 210

/* WAKE_CLAIM(pid, tid << 32 | kind): claim thread tid's open lockless wait at
 * its current wake count as a waker of kind (INJECT_WAKE_*) and ready it: EOK,
 * EBUSY if refused (another kind), ESRCH no thread, EAGAIN no lockless wait.
 */
#define INJECT_OP_WAKE_CLAIM 220
#define INJECT_WAKE_SLEEP 1
#define INJECT_WAKE_INTR 2
#define INJECT_WAKE_COPIER 3

/* FIRE_IST(pid, id): deliver one interrupt of attachment id to its thread,
 * without source mask or claim: EOK or ESRCH.
 */
#define INJECT_OP_FIRE_IST 221

/* TAKE_RACE(pid, tid): make the next delivery to non-waiting thread tid step
 * through its next interrupt wait: mark pending after the wait is published,
 * take the mark back once seen, lose the claim to the thread, mark again after
 * its first empty take. TAKE_RACE(0, 0): EOK if every step was met, else EBUSY.
 * Each step waits at most TAKE_RACE_WAIT_MS.
 */
#define INJECT_OP_TAKE_RACE 222

/* STALL_CAP_SWEEP(pid, tid << 32 | ms): thread tid's next all-tables cap revoke
 * walk holds after its own process's table, until SITE_RELEASE or ms.
 */
#define INJECT_OP_STALL_CAP_SWEEP 223

/* SITE_STATUS(site): 1 once that injection was taken. SITE_RELEASE(site) ends
 * its stall early.
 *
 * Two kinds of release report: an INJECT_SITE_*_RELEASED selector of a site
 * says a release was seen by the end of its last hold, whatever ended the hold;
 * SITE_STATUS(site, INJECT_STATUS_RELEASE_ENDED) says the last hold since the
 * arm ended on a release made while it held rather than on its time or
 * otherwise (1 or 0), for any stall site.
 */
#define INJECT_OP_SITE_STATUS 20
#define INJECT_STATUS_RELEASE_ENDED 1
#define INJECT_OP_SITE_RELEASE 21
#define INJECT_OP_STALL_SYNC_WAKER 22
#define INJECT_OP_SYNC_WAKE_CLAIMS 23
#define INJECT_OP_INTR_BEFORE_SWITCH 24

/* STALL_BLOCK(pid, tid << 32 | ms): thread tid stalls just before it next
 * publishes a blocked state, past every pending check; a kill or cancel posted
 * meanwhile must still reach it.
 */
#define INJECT_OP_STALL_BLOCK 25

/* CRASH(how): take the kernel crash rendezvous (how 0), or report and power off
 * through SBI as a roottask crash does (INJECT_CRASH_SHUTDOWN).
 */
#define INJECT_OP_CRASH 26
#define INJECT_CRASH_SHUTDOWN 1

/* STALL_REPLY_CLAIM(pid, ms): the next reply, error or follow-up copy by pid
 * stalls after the rcvid lookup and before reading the connection's channel,
 * until a destroy detaches it or ms. SITE_STATUS(STALL_REPLY_CLAIM),
 * SITE_STATUS(INJECT_SITE_REPLY_DETACHED).
 */
#define INJECT_OP_STALL_REPLY_CLAIM 27

/* PREEMPT_REPLY_UNBLOCK(pid): the next reply by pid that removes a queued
 * unblock notification restarts as if preempted (after 1 ms).
 * SITE_STATUS(STALL_REPLY_UNBLOCK).
 */
#define INJECT_OP_PREEMPT_REPLY_UNBLOCK 28

/* XFER_TRACE(pid): count pid's stepped message copies. XFER_STATS(what): STARTS
 * copies begun at byte 0, YIELDS steps ending in a restart, PEEKS header peeks
 * and write-backs, BUDGETS steps ended by their time budget, COPIER msg copier
 * calls that took a job of a traced sender (one per step).
 */
#define INJECT_OP_XFER_TRACE 29
#define INJECT_OP_XFER_STATS 30

/* STALL_CLAIM_HELD(pid, ms): the next msg_readv by pid stalls with its client
 * claim held, until SITE_RELEASE or ms. STALL_FORCE_CLAIMED(pid, ms): the next
 * force_ready of a claimed pid thread releases that stall, then waits for the
 * claim to go (or ms) before handing its wake over.
 */
#define INJECT_OP_STALL_CLAIM_HELD 33
#define INJECT_OP_STALL_FORCE_CLAIMED 34

/* STALL_CAP_PEEK(pid, tid << 32 | ms): thread tid stalls after copying a long
 * message and before peeking its native capability header.
 */
#define INJECT_OP_STALL_CAP_PEEK 35

enum {
    INJECT_XFER_STARTS,
    INJECT_XFER_YIELDS,
    INJECT_XFER_PEEKS,
    INJECT_XFER_BUDGETS,
    INJECT_XFER_COPIER,
    INJECT_XFER_COUNTERS
};

/* INTR_AFTER_SELECT(pid): as INTR_BEFORE_SWITCH, but after the blocking IST
 * chose the next thread, while the dispatch lock is dropped for a steal.
 */
#define INJECT_OP_INTR_AFTER_SELECT 31

/* INTR_SELECT_SEEN: what the last INTR_AFTER_SELECT found: 0 not taken, 1 none
 * chosen, 2 + (chosen pthread_t << 8). Reading resets it.
 */
#define INJECT_OP_INTR_SELECT_SEEN 32

/* STALL_READY(pid, tid << 32 | ms): thread tid's next wakeup stalls at the
 * start of ready(), after the wait is claimed, until the site is released or ms
 * milliseconds pass. SITE_STATUS(STALL_READY, INJECT_STATUS_RELEASE_ENDED).
 */
#define INJECT_OP_STALL_READY 36

/* STALL_SWITCH(pid, tid << 32 | ms): the next switch away from thread tid holds
 * its hart ms: in block()'s steal scan (dispatch lock dropped) or after a
 * reschedule queued it READY.
 */
#define INJECT_OP_STALL_SWITCH 37

/* STALL_SEND_PICK(pid, tid << 32 | ms): thread tid's next msg_sendv stalls
 * after looking for a receiver and dropping the channel lock.
 */
#define INJECT_OP_STALL_SEND_PICK 38

/* STALL_STEAL(pid, tid << 32 | ms): the next steal of thread tid holds the
 * stealer ms between the two dispatch locks, thread on no queue and not
 * current.
 */
#define INJECT_OP_STALL_STEAL 40

/* POKE(pid, tid << 8 | action): READY calls ready(), STOP unready()s into
 * STATE_STOPPED, UNBLOCK calls force_ready(). INTR ends an interruptible wait
 * (a receive, say) with EINTR as RTMUX_TCTL_INTERRUPT does, for a thread of any
 * process: EAGAIN when tid is not in one. ret EOK, EAGAIN or ESRCH.
 */
#define INJECT_OP_POKE 41
#define INJECT_POKE_READY 0
#define INJECT_POKE_STOP 1
#define INJECT_POKE_UNBLOCK 2
#define INJECT_POKE_INTR 3

/* SCHED_STATS(what, mask): 0 remote dispatch locks a steal scan took on an
 * empty queue; 1 thread_as_slock takes by thread_set_as_prp; 2 and 3 remote
 * locks taken without stealing by select_thread (2) or the idle loop (3) on the
 * CPUs in mask (0: all); 4 scheduling changes that waited for another one of
 * the same thread (sched_thread). Counts are mod 2^31. 5: 1 if the last change
 * that waited was of the thread mask names (pid << 32 | tid, the tid as user
 * space numbers it), else 0. 6: wakeups an interrupt made while its hart ran a
 * sporadic thread whose budget was spent and not yet dropped
 * (inject_note_spent_wake), mod 2^31; reset to 0 after the read if mask is 1.
 * 7: reaps that waited in place for a pin held by the change their destroy
 * handed the sporadic cleanup (inject_note_handed_pin_wait), reset the same
 * way.
 */
#define INJECT_OP_SCHED_STATS 42
#define INJECT_SCHED_SET_WAITS 4U        /* changes that waited */
#define INJECT_SCHED_SET_WAITED 5U       /* the last was of this thread */
#define INJECT_SCHED_SPENT_WAKES 6U      /* wakeups on a spent budget */
#define INJECT_SCHED_HANDED_PIN_WAITS 7U /* reaps that waited for a pin */

/* STALL_CANCEL(pid, ms): the next cross-thread cancel in pid stalls ms after
 * reading the wait as cancelable and before posting.
 */
#define INJECT_OP_STALL_CANCEL 43

/* STALL_REPRIO(pid, tid << 32 | ms): the next priority change of READY thread
 * tid holds ms after requeueing; a stop meanwhile must still keep it from
 * running.
 */
#define INJECT_OP_STALL_REPRIO 44

/* HOLD_EXIT_DESTROY(pid, ms): for ms, kext_exit_destroy_threads for pid answers
 * EAGAIN after its work. One process at a time.
 */
#define INJECT_OP_HOLD_EXIT_DESTROY 45

/* STALL_UNBLOCK_RACE(pid, ms): widen the race between a REPLY timeout's unblock
 * notification and a reply. The next force_ready of a reply-blocked pid thread
 * on an unblock-notified channel waits for a client claim or ms before its
 * claim test (STALL_UNBLOCK_FORCE); the next reply or error by pid waits for an
 * unblock to be queued or ms after looking for one (STALL_UNBLOCK_REPLY).
 */
#define INJECT_OP_STALL_UNBLOCK_RACE 46

/* SLOW_KPAGE_ZERO(pid, us << 32 | count): the next count kext_kpage_zero pages
 * for pid each take us longer, so a kill lands mid-MAP.
 * SITE_STATUS(STALL_KPAGE_ZERO); SITE_RELEASE ends it.
 */
#define INJECT_OP_SLOW_KPAGE_ZERO 47

/* STALL_THREAD_CREATE(pid, ms): the next thread_create in pid spins ms after
 * publishing the thread and before counting it active.
 */
#define INJECT_OP_STALL_THREAD_CREATE 48

/* RCU_STALL_WAITS(hart, reset): RCU-sched waits on hart that waited on an
 * injected stall; reset clears after reading. A rise during a test's window
 * means the setup, not the code under test, was disturbed.
 */
#define INJECT_OP_RCU_STALL_WAITS 49

/* STALL_TIMER_FIRE(pid, tid << 32 | ms): the next timer_expiry fire of thread
 * tid's timer holds its hart, interrupts off, between recording the fire and
 * delivering it, until tid is woken and in a nanosleep again, or ms. Fires
 * already past due at arm time go through timer_activate_impl or
 * timeout_deferred_fire and keep the arm.
 */
#define INJECT_OP_STALL_TIMER_FIRE 50

/* ABANDON_EXEC(pid): pid's next exec first step answers EAGAIN, then ESRCH, as
 * if the loader shell vanished.
 */
#define INJECT_OP_ABANDON_EXEC 51

/* FAIL_KPAGE_ZERO(pid, n): fail pid's page-zero kcall after n kcalls; pid 0
 * disarms. One armer: re-arm only after every call that saw the old arm
 * returned.
 */
#define INJECT_OP_FAIL_KPAGE_ZERO 52
/* Return whether the most recent page-zero failure was consumed. */
#define INJECT_OP_KPAGE_ZERO_STATUS 53

/* Stall at the IMTO-bounce or block-recheck window (arg1 tid << 32 | ms).
 * SITE_STATUS(INJECT_SITE_RECHECK_RELEASED): a recheck hold since the last arm
 * ended on release and finished acting.
 */
#define INJECT_OP_STALL_IMTO_BOUNCE 54
#define INJECT_OP_STALL_BLOCK_RECHECK 55

/* ARM_QUERY(site, 0): for a tid-keyed site, arg0 = pid (UINT64_MAX if unarmed,
 * claimed or disarmed), arg1 = tid << 32 | ms, ret = taken | release << 1
 * (negative: error). Not atomic across fields: use only with no concurrent arm,
 * claim or release.
 */
#define INJECT_OP_ARM_QUERY 57

/* STALL_SNAPSHOT(pid, tid << 32 | ms): hold the caller after it snapshots an
 * inject request, until SITE_RELEASE or the stall bound.
 * SITE_STATUS(INJECT_SITE_SNAPSHOT_RELEASED). Control from another hart; wait
 * for the take before changing the request, which must stay mapped and
 * writable. A release before the claim ends the hold at once (proves nothing).
 * Re-arm only after the held call returned. SITE_STATUS, SITE_RELEASE and
 * STALL_SNAPSHOT do not consume the arm.
 */
#define INJECT_OP_STALL_SNAPSHOT 58

/* DISARM_IMTO(0, 0): disarm the IMTO-bounce arm and release a claimed hold. No
 * concurrent armer; re-arm only after every receiver call that could claim it
 * returned. SITE_STATUS(INJECT_SITE_IMTO_RELEASED): a hold since the last arm
 * ended on release.
 */
#define INJECT_OP_DISARM_IMTO 59

/* STALL_TIMEOUT_START(pid, tid << 32 | ms): the next timeout_start of thread
 * tid holds after seeing the wait and before marking the timer active, until
 * SITE_RELEASE or ms.
 */
#define INJECT_OP_STALL_TIMEOUT_START 60

/* STALL_IRQ_DISPATCH(pid, ms): the next PLIC dispatch to a pid attachment holds
 * after delivery, until pid calls __interrupt_mask, SITE_RELEASE or ms.
 * SITE_STATUS(INJECT_SITE_IRQ_DISPATCH_RELEASED): ended on release.
 */
#define INJECT_OP_STALL_IRQ_DISPATCH 61

/* PIN_COUNT(pid, tid << 32 | mode): SATURATE raises thread tid's pin count from
 * 0 to its ceiling (later tthread_pin fails EAGAIN), RESTORE lowers it back,
 * IDLE checks it is 0. EBUSY if the count is not the expected one, ESRCH once
 * off the thread vector. Restore before the thread exits (its reap spins until
 * 0) and do not let it join meanwhile (thread_destroy and ksys_thread_detach
 * crash() if they cannot pin the joiner).
 */
#define INJECT_OP_PIN_COUNT 63
#define INJECT_PIN_RESTORE 0
#define INJECT_PIN_SATURATE 1
#define INJECT_PIN_IDLE 2

/* STALL_TIMER_SETTIME(pid, ms): the next timer_settime in pid spins ms with the
 * timer off the wheel.
 */
#define INJECT_OP_STALL_TIMER_SETTIME 64

/* STALL_NOTIFICATION_LEND(pid, ms): the next queued notification send by pid
 * spins ms after dropping the channel lock and before lending its priority.
 */
#define INJECT_OP_STALL_NOTIFICATION_LEND 65

/* STALL_STOP(pid, ms): the next pid thread taking a pending stop spins ms
 * before publishing STATE_STOPPED.
 */
#define INJECT_OP_STALL_STOP 66

/* STALL_SEND_HANDOFF(pid, ms): the next send handed to a waiting receiver of
 * pid (the receiver's process is matched) spins ms after dequeueing it and
 * dropping the channel lock, before it runs.
 */
#define INJECT_OP_STALL_SEND_HANDOFF 74

/* STALL_SEND_LEND(pid, ms): the next send that queues and blocks on a pid
 * channel (channel's process matched) spins ms before lending its priority to
 * the channel's last receivers.
 */
#define INJECT_OP_STALL_SEND_LEND 86

/* STALL_COPIER(pid, ms): once a step of a copier job with a pid sender requeues
 * the job, the copier takes no job for ms, leaving it held between steps with
 * both endpoints claimed. While armed, each such step ends at its first clock
 * read. The hold ends on SITE_RELEASE, ms, or a channel destroy giving the job
 * up (SITE_STATUS(INJECT_SITE_COPIER_CANCELLED)). Arming during a hold: EBUSY.
 * SITE_RELEASE before the take withdraws the arm.
 */
#define INJECT_OP_STALL_COPIER 87

/* STALL_CHAN_DESTROY(pid, ms): the next pid channel destroy that finds a linked
 * server connection spins ms, no lock held, after taking it out of chancons and
 * before clearing its channel.
 */
#define INJECT_OP_STALL_CHAN_DESTROY 88

/* STALL_FORCE_JOIN(pid, ms): the next force_ready of a pid thread in
 * STATE_WAITTHREAD or STATE_JOIN spins before taking vec_slock, until the
 * thread reads STATE_DEAD or ms. A thread being killed is readied from inside
 * the hold, as another waker would; force_ready from thread_destroy (holding
 * the destroy claim) is skipped. SITE_STATUS(INJECT_SITE_FORCE_JOIN_DEAD):
 * ended on STATE_DEAD.
 */
#define INJECT_OP_STALL_FORCE_JOIN 89

/* STALL_BLOCK_RELEASE(pid, tid << 32 | ms): the next block_release of thread
 * tid that switches holds its hart, dispatch lock held, after the chain lock is
 * dropped, until tid is a queued sender (STATE_SEND, blocked_on published),
 * SITE_RELEASE or ms.
 *
 * BLOCK_RELEASE_SENDER(pid, tid << 32 | repair): after the held block_release
 * returned: 0 not yet seen, 1 queued on the seen connection with blocked_on
 * intact, 2 queued with blocked_on NULL, 3 no longer queued there, or -errno.
 * repair restores blocked_on for a 2. One test at a time; a nonzero answer
 * consumes the observation.
 */
#define INJECT_OP_STALL_BLOCK_RELEASE 70
#define INJECT_OP_BLOCK_RELEASE_SENDER 71

/* STALL_EXIT_HEIR(pid, ms): the next pid exit handing valid_thp on spins ms
 * between picking the heir and storing it.
 */
#define INJECT_OP_STALL_EXIT_HEIR 80

/* STALL_EXIT_FLAG(pid, grow_ms << 32 | flag_ms): the next exiting thread spins
 * flag_ms before marking its thread vector slot (STALL_EXIT_FLAG), and the next
 * vector growth spins grow_ms under vec_slock between copying and switching
 * (STALL_VECTOR_GROW).
 */
#define INJECT_OP_STALL_EXIT_FLAG 81

/* EXIT_OVERLAPS: exits overlapping a hold since the last arm: for
 * STALL_EXIT_HEIR, exit kcalls begun during it; for STALL_THREAD_COUNTED and
 * STALL_THREAD_CREATE, exit hand-overs ended during it.
 */
#define INJECT_OP_EXIT_OVERLAPS 115

/* STALL_THREAD_COUNTED(pid, ms): the next thread_create in pid spins ms after
 * counting the thread active and before readying it.
 */
#define INJECT_OP_STALL_THREAD_COUNTED 116

/* GRANT_CAP(pid, cap): give a started process one INJECT_GRANT_CAPS bit
 * (RTMUX_PRIV_CAP_IPC lets it register as the remote IPC service). EINVAL for
 * other caps, EBUSY while loading (its start would drop it).
 */
#define INJECT_OP_GRANT_CAP 82
#define INJECT_GRANT_CAPS                                            \
    (RTMUX_PRIV_CAP_IPC | RTMUX_PRIV_CAP_PA | RTMUX_PRIV_CAP_DEBUG | \
     RTMUX_PRIV_CAP_PROCESS | RTMUX_PRIV_CAP_SCHED)

/* NET_CRED(pid, coid): install static remote credentials on network connection
 * coid of the remote IPC service pid; without them its rcvid calls fail EBADF.
 * ESRCH or EINVAL.
 */
#define INJECT_OP_NET_CRED 102

/* NET_VTHREAD(pid, vtid): create stopped virtual thread vtid (< 0x8000) for the
 * remote IPC service pid; the service channel's destroy frees it. EINVAL, EBUSY
 * (in use), ENOMEM or EAGAIN. Unordered against other NET_VTHREAD calls and the
 * channel destroy.
 */
#define INJECT_OP_NET_VTHREAD 103

/* REMOTE_REACH(reset): bitmask of enum inject_remote_site reached; nonzero
 * reset clears it.
 */
#define INJECT_OP_REMOTE_REACH 104

/* STALL_IRQ_TARGET(pid, ms): the next PLIC dispatch loading a pid IST holds
 * before waking it, until the attachment names another thread, SITE_RELEASE or
 * ms. SITE_STATUS(INJECT_SITE_IRQ_TARGET_MOVED).
 */
#define INJECT_OP_STALL_IRQ_TARGET 111

/* STALL_IRQ_CLAIM(pid, mode << 32 | ms): the next PLIC claim of a level whose
 * first attachment is pid's holds before its intr_slock section, until that
 * attachment changes (mode 0: detached; 1: replaced), SITE_RELEASE or ms.
 * SITE_STATUS(INJECT_SITE_IRQ_CLAIM_MOVED).
 */
#define INJECT_OP_STALL_IRQ_CLAIM 112

/* HOLD_EXIT_THREAD(pid, tid << 32 | ms): pid's exit leaves thread tid alone and
 * each pass answers again, for ms after the arm; ms 0 holds until
 * HOLD_EXIT_THREAD(0, 0). One thread at a time.
 */
#define INJECT_OP_HOLD_EXIT_THREAD 107

/* SLOW_REAP(ppid, ms): the next child of ppid (not the caller) with all threads
 * gone has its destruction held ms, as HOLD_EXIT_DESTROY. ppid 0 disarms; one
 * armer at a time.
 */
#define INJECT_OP_SLOW_REAP 108

/* IRQ_HEIR_PASSED(pid, arm): arm nonzero zeroes the count of pid threads
 * interrupt_heir_locked passes over (thread_heir_ok false, dying thread
 * excluded) and returns 0; arm 0 returns the count, -EINVAL for a pid out of
 * range.
 */
#define INJECT_OP_IRQ_HEIR_PASSED 138

/* VALID_THP(pid, at_exit_hold): 1-based tid of pid's valid_thp, 0 if none,
 * -ESRCH. at_exit_hold 1: its value when the last STALL_EXIT_FLAG hold ended;
 * INJECT_VALID_THP_CREATE_HELD: after the last exit hand-over during a
 * STALL_THREAD_CREATE hold; -ENOENT if none since the arm.
 */
#define INJECT_OP_VALID_THP 139
#define INJECT_VALID_THP_CREATE_HELD 2

/* STALL_IRQ_MARK(pid, ms): the next delivery to a non-waiting pid IST (not
 * interrupting the IST itself) holds before marking pending, until the IST
 * waits and switches away, SITE_RELEASE or ms.
 * SITE_STATUS(INJECT_SITE_IRQ_MARK_WAITED).
 */
#define INJECT_OP_STALL_IRQ_MARK 140

/* POISON_PROCESS(pid, ARM): the next free of pid's soul fills it with heap
 * poison (0x6d) and holds it unreused; an arm checks and releases the soul held
 * before. STATUS: ret 1 if one is held intact, else 0. RELEASE: the same, and
 * returns it to its pool. A changed held soul crashes the kernel, naming the
 * offset.
 */
#define INJECT_OP_POISON_PROCESS 130
#define INJECT_POISON_ARM 0
#define INJECT_POISON_STATUS 1
#define INJECT_POISON_RELEASE 2

/* STALL_REMOTE_PIN(pid, ms): the next remote connect attach by pid spins
 * between reading the IPC service process and pinning it, until SITE_RELEASE,
 * ms or the service is freed; it stays in its RCU-sched read section.
 * STALL_REMOTE_PIN(0, 0): 0 no hold ended, 1 still allocated at the end, 2
 * poisoned by POISON_PROCESS.
 */
#define INJECT_OP_STALL_REMOTE_PIN 131

/* FAIL_NEXT_CRED_ALLOC(pid): the next new credential for pid (or a child it
 * creates) fails once; FAIL_NEXT_ALLOC misses these as they have no owner.
 * ALLOC_STATUS.
 */
#define INJECT_OP_FAIL_NEXT_CRED_ALLOC 132

/* STALL_KEYDATA(pid, ms): pid's next failing msg_key_data VERIFY holds before
 * charging the failure. SITE_STATUS(INJECT_SITE_KEYDATA_RELEASED).
 */
#define INJECT_OP_STALL_KEYDATA 181

/* STALL_ATTACH_PUBLISH(pid, ms): pid's next global or remote connect attach
 * holds before taking the vector locks it publishes under.
 */
#define INJECT_OP_STALL_ATTACH_PUBLISH 180

/* SOUL_GROW_CHECK(kstat_soul_id, pid): that pool's next object_alloc for pid
 * grows the pool first and records the kspinlocks held.
 * SOUL_GROW_CHECK(KSTAT_SOUL_COUNT, 0): 0 not run, SOUL_GROW_FAILED, or 1 +
 * locks held (1: none, interrupts on).
 */
#define INJECT_OP_SOUL_GROW_CHECK 133
#define SOUL_GROW_FAILED 255

/* FAIL_PTE_TABLE(pid, bad): the next pid call needing a page table fails its
 * pre-as_slock reserve with ENOMEM, changing nothing: bad 0 an UNMAP or
 * SPLITMARK splitting a level-one past-end mark, bad 1 a partial-2-MiB BAD.
 * ALLOC_STATUS; pid 0 disarms.
 */
#define INJECT_OP_FAIL_PTE_TABLE 146

/* One armer per stall site: an arm CASes the site's arm word before writing
 * tid, pid and duration and frees it once whole; an arm finding it taken fails
 * EBUSY. A later arm replaces an untaken earlier one.
 *
 * STALL_ARM(pid, tid << 32 | site): thread tid holds after taking site's arm
 * word, until SITE_RELEASE(STALL_ARM) or INJECT_SPIN_MAX_MS.
 */
#define INJECT_OP_STALL_ARM 134

/* STALL_NETCON_READY(pid, ms): pid's next vthread send handed to a waiting
 * receiver spins ms after readying it. SITE_STATUS(INJECT_SITE_NETCON_PASSED):
 * it got past where it used to arm the receiver's timeout.
 */
#define INJECT_OP_STALL_NETCON_READY 135

/* STALL_REMOTE_END(pid, ms): pid's next reply, error or channel destroy ending
 * a vthread send spins ms first.
 */
#define INJECT_OP_STALL_REMOTE_END 224

/* STALL_NOTIFY_CLAIM(pid, ms): the next notification to a waiting pid receiver
 * holds with it claimed, before dequeueing, until a wake is deferred to the
 * claim, release or ms. SITE_STATUS(INJECT_SITE_NOTIFY_CLAIM_WOKEN).
 */
#define INJECT_OP_STALL_NOTIFY_CLAIM 225

/* STALL_SEEN_READY(pid, ms | until << 32): the next force_ready reading a pid
 * thread ready holds before its flag check, until the thread reaches until
 * (PARKED in a receive, COPY in a begun transfer, NOW, DEAD reaped), release or
 * ms. A thread that got there is given MSG_FORCE_RDY, as a deferred wake would
 * (not for COPY, whose claim is real).
 * SITE_STATUS(INJECT_SITE_SEEN_READY_DONE). EBUSY, disarmed, while a hold is
 * on.
 */
#define INJECT_OP_STALL_SEEN_READY 226
#define INJECT_SEEN_READY_PARKED 0U
#define INJECT_SEEN_READY_COPY 1U
#define INJECT_SEEN_READY_NOW 2U
#define INJECT_SEEN_READY_DEAD 3U

/* STALL_NOTIFY_STATUS(pid, ms): the next notification to a waiting pid receiver
 * holds after dequeue and unclaim, before status and ready, until release or
 * ms. SITE_STATUS(INJECT_SITE_NOTIFY_STATUS_RELEASED).
 */
#define INJECT_OP_STALL_NOTIFY_STATUS 240

/* SS_WATCH(pid, tid): count one thread's sporadic steps and target the two
 * stalls below at it (tid 0: none). SS_STATS(which) reads a count.
 */
#define INJECT_OP_SS_WATCH 241
#define INJECT_OP_SS_STATS 242
#define INJECT_SS_REPLENISHED 0U /* replenishments made */
#define INJECT_SS_LATE_MS 1U     /* the latest of them after its due time */
#define INJECT_SS_CHARGES 2U     /* blocks and expiries looked at */
#define INJECT_SS_IDLE 3U        /* (the last) those of a hart with no thread */

/* STALL_SS_DROP(pid, ms): the watched thread's next drop to low priority holds
 * after the decision, until its budget is replenished, release or ms.
 * SITE_STATUS(INJECT_SITE_SS_DROP_DONE).
 */
#define INJECT_OP_STALL_SS_DROP 243

/* STALL_SS_RESTORE(pid, ms): the next replenishment restoring the watched
 * thread's priority on a hart not running it holds until a block or expiry of
 * it is looked at, release or ms. SITE_STATUS(INJECT_SITE_SS_RESTORE_DONE).
 */
#define INJECT_OP_STALL_SS_RESTORE 244

/* STALL_REPRIO_LOCK(pid, tid << 32 | ms): thread tid's next priority change
 * holds ms between reading its queue and locking it.
 */
#define INJECT_OP_STALL_REPRIO_LOCK 245

/* STALL_READY_LINK(pid, tid << 32 | ms): thread tid's next cross-hart wakeup
 * holds ms with it READY but unqueued, queue lock held.
 */
#define INJECT_OP_STALL_READY_LINK 246

/* SWITCH_UNBLOCK(pid, tid): force_ready thread tid's next wait from
 * STALL_SWITCH's steal-scan window, on that hart, interrupts off. pid 0: ret 0
 * if the last arm was taken, else EAGAIN.
 */
#define INJECT_OP_SWITCH_UNBLOCK 247

/* COPIER_HOLD_INFO(0, 0): the last STALL_COPIER hold: INJECT_COPIER_HOLD_NONE
 * if none since the arm, else ms lasted * INJECT_COPIER_HOLD_HOWS + how it
 * ended (ON, CANCELLED, TIME_UP, RELEASED).
 */
#define INJECT_OP_COPIER_HOLD_INFO 164
#define INJECT_COPIER_HOLD_NONE (-2)
enum {
    INJECT_COPIER_HOLD_ON,
    INJECT_COPIER_HOLD_CANCELLED,
    INJECT_COPIER_HOLD_TIME_UP,
    INJECT_COPIER_HOLD_RELEASED,
    INJECT_COPIER_HOLD_HOWS
};

/* STALL_LOAN_MATCH(pid, chid): hold an own-process lend between server match
 * and raise, interrupts on, until SITE_RELEASE or INJECT_SPIN_MAX_MS.
 */
#define INJECT_OP_STALL_LOAN_MATCH 147

/* STALL_RUNMASK_MOVE(pid, ms): the next pid thread moving itself off its hart
 * by run mask holds the old hart once it is ready on the new one. SITE_RELEASE
 * ends it.
 */
#define INJECT_OP_STALL_RUNMASK_MOVE 211

/* STALL_DEFERRED_FIRE(pid, tid << 32 | ms): thread tid's next past-deadline
 * timeout captured by block_release() or an IPC or join transition holds in
 * timeout_deferred_fire() before delivery, until tid is in a new receive
 * (judged after DEFERRED_FIRE_RETURNED), release or ms.
 * SITE_STATUS(INJECT_SITE_DEFERRED_FIRE_PAST): ended that way and the fire was
 * delivered.
 */
#define INJECT_OP_STALL_DEFERRED_FIRE 200

/* STALL_IMTO_PENDING(pid, tid << 32 | ms): thread tid's next local-channel send
 * holds queued with WAIT_PENDING set, until a receive bouncing it for an
 * immediate REPLY timeout waits on the bit, release or ms.
 * SITE_STATUS(INJECT_SITE_IMTO_PENDING_SEEN).
 */
#define INJECT_OP_STALL_IMTO_PENDING 201

/* STALL_STOP_PARK / STALL_STOP_PARKED(pid, tid << 32 | ms): the next park of
 * thread tid for a pending stop holds, interrupts off and dispatch lock held,
 * before / after storing STATE_STOPPED, until a continue waits on it, release
 * or ms. SITE_STATUS(INJECT_SITE_STOP_PARK_WAITED / _PARKED_WAITED). Each arm
 * restarts STOP_PARK_READIES.
 */
#define INJECT_OP_STALL_STOP_PARK 202
#define INJECT_OP_STALL_STOP_PARKED 203

/* STOP_PARK_READIES(parked): readies from STATE_STOPPED of the thread named by
 * STALL_STOP_PARK (0) or _PARKED (1) since the arm; -EINVAL otherwise.
 */
#define INJECT_OP_STOP_PARK_READIES 204

/* DEBUG_PINS(pid, mode): FILL takes every process_pin() pin on pid (EBUSY for a
 * second FILL, EAGAIN if none), GIVE returns them.
 */
#define INJECT_OP_DEBUG_PINS 205
#define INJECT_PINS_FILL 0
#define INJECT_PINS_GIVE 1

/* DEFERRED_FIRE_RETURNED(): the receive STALL_DEFERRED_FIRE's fire names has
 * returned.
 */
#define INJECT_OP_DEFERRED_FIRE_RETURNED 206

/* STALL_THREAD_CONT(pid, tid << 32 | ms): the next continue of thread tid with
 * the process not stopped holds, thread_stop_slock held, until release or ms.
 * SITE_STATUS(INJECT_SITE_THREAD_CONT_STOP): a stop request arrived meanwhile.
 */
#define INJECT_OP_STALL_THREAD_CONT 207

/* STALL_EVENT_COPIED(pid, ms): pid's next msg_deliver_event or msg_verify_event
 * holds after copying the event, before the rcvid lookup; ends with a TLB
 * flush.
 */
#define INJECT_OP_STALL_EVENT_COPIED 255

/* STALL_DETACH(pid, ms): pid's next connect detach holds after claiming its
 * slot and before waking the coid's blocked threads. _PREEMPT holds there too,
 * _WOKE after the first wake; both then leave a preemption pending so the call
 * restarts.
 */
#define INJECT_OP_STALL_DETACH 256
#define INJECT_OP_STALL_DETACH_PREEMPT 257
#define INJECT_OP_STALL_DETACH_WOKE 258

/* STALL_SCHED_SET(pid, tid << 32 | ms): the next scheduling change of thread
 * tid (as pthread_t) of pid that makes it sporadic holds the changing hart once
 * it has the thread's sporadic data in hand and before it writes the new
 * parameters there, until the site is released or ms milliseconds pass.
 */
#define INJECT_OP_STALL_SCHED_SET 259

/* STALL_PRIO_SETTLE(pid, tid << 32 | ms): the next deferred priority settle of
 * thread tid (as pthread_t) of pid, made by the hart it was queued on
 * (thread_prio_run_deferred), holds that hart once it has taken the thread off
 * its list and before it recomputes the thread's priority, until the site is
 * released or ms milliseconds pass. An arm first waits for a hold of the
 * previous arm to end, or fails with EBUSY, so a hold of an earlier arm reports
 * nothing to a later one. SITE_STATUS(STALL_PRIO_SETTLE,
 * INJECT_STATUS_RELEASE_ENDED).
 */
#define INJECT_OP_STALL_PRIO_SETTLE 260

/* STALL_SCHED_SET_FREE(pid, tid << 32 | ms): the next scheduling change of
 * thread tid (as pthread_t) of pid that waited for another one and has seen the
 * claim free holds its hart before it tries to take the claim again
 * (sched_set_claim), until the site is released or ms milliseconds pass.
 * SITE_STATUS(INJECT_SITE_SCHED_SET_FREE_YIELD) is 0 until the hold has seen
 * that hart with a thread queued above the waiting thread and a reschedule
 * posted for it (a wake there, a reschedule or the end of a timeslice), then
 * the hart + 1 | the waiting thread's tid (as pthread_t) << 8.
 * SITE_STATUS(STALL_SCHED_SET_FREE, INJECT_STATUS_RELEASE_ENDED).
 */
#define INJECT_OP_STALL_SCHED_SET_FREE 261

/* STALL_REMOTE_FORWARD(pid, ms): pid's next operation forwarded to the remote
 * IPC service holds before it publishes its reply wait, until the site is
 * released or ms milliseconds pass.
 */
#define INJECT_OP_STALL_REMOTE_FORWARD 262

/* STALL_PAGE_REFRESH(pid, ms): the next page refresh made for pid holds with
 * the write access of the page's entries taken, before it looks at them again
 * and merges, until the site is released or ms milliseconds pass, answering TLB
 * flushes meanwhile.
 */
#define INJECT_OP_STALL_PAGE_REFRESH 263

/* STALL_XFER_STORE(pid, ms): the next transfer step that writes a tracked page
 * of pid holds once it has translated the page and marked its step, before it
 * copies, until the site is released or ms milliseconds pass, answering TLB
 * flushes meanwhile.
 */
#define INJECT_OP_STALL_XFER_STORE 264

/* STALL_PI_WALK_OWNER(pid, ms): the next priority walk a contended PI lock by
 * pid starts holds once it has read a turnstile's owner, before it reads what
 * that owner waits on, until the site is released or ms milliseconds pass. No
 * spinlock is held there.
 */
#define INJECT_OP_STALL_PI_WALK_OWNER 265

/* STALL_PI_CYCLE_CONFIRM(pid, ms): the next priority walk a contended PI lock
 * by pid starts that reads a cycle of mutexes back to its waiter holds before
 * it checks the cycle again, until the site is released or ms milliseconds
 * pass. No spinlock is held there.
 */
#define INJECT_OP_STALL_PI_CYCLE_CONFIRM 266

/* TIMER_FIRE_HOLD(from, to): the last STALL_TIMER_FIRE hold since its arm,
 * against two time counter values: -EAGAIN until one has ended, else bit 0 set
 * if it began at or before from and bit 1 if it ended after to.
 */
#define INJECT_OP_TIMER_FIRE_HOLD 267

/* STALL_SYNC_KEYED(pid, ms): the next sync call by pid that has checked and
 * translated its words holds before it takes a chain lock and uses them, until
 * the site is released or ms milliseconds pass. No spinlock is held there and
 * interrupts are on.
 */
#define INJECT_OP_STALL_SYNC_KEYED 268

/* DROP_DEATH_NOTICE(pid): the notification roottask is due when pid's last
 * thread is gone is not sent. pid 0: ret 0 if the last arm was taken, else
 * EAGAIN.
 */
#define INJECT_OP_DROP_DEATH_NOTICE 269

/* HOLD_REAP(pid, ms): for ms milliseconds, the reap of a pid thread that has
 * left the thread vector stays queued. No hart waits for it: a spin on the boot
 * hart would hold every timer too. Nothing is held where a reap is never
 * queued: with timers disabled, or while thread-destroy statistics are on.
 */
#define INJECT_OP_HOLD_REAP 270

/* STALL_SYNC_PROBED(pid, ms): as STALL_SYNC_KEYED, at the next mutex lock,
 * unlock or condition wait by pid that has checked its words and not yet read
 * any of them. The hold turns interrupts on, off until then.
 */
#define INJECT_OP_STALL_SYNC_PROBED 271

/* STALL_JOIN_KILL(pid, ms): the next join by a pid thread turns interrupts on
 * and spins before taking vec_slock, until a kill of the caller (thread_destroy
 * on another hart) has posted its IPI_RESCHED and the caller has taken it in
 * the call, or ms. SITE_STATUS(INJECT_SITE_JOIN_KILL_TAKEN): ended that way;
 * SITE_STATUS(INJECT_SITE_KILL_ESCAPED): a thread of that process has since
 * returned to U-mode while a kill was pending.
 */
#define INJECT_OP_STALL_JOIN_KILL 272

/* STALL_KEXIT_KILL(pid, ms): the next kernel_exit of a pid thread whose last
 * kernel call was the null call spins, past its special-return check and with
 * interrupts on, until the thread is marked for the kill, or ms.
 * SITE_STATUS(INJECT_SITE_KEXIT_KILL_TAKEN): marked during the hold, not before
 * it. SITE_STATUS(INJECT_SITE_KILL_ESCAPED) as for STALL_JOIN_KILL. An armed
 * STALL_FAULT_KILL's fault waits, up to its ms, for this hold to begin before
 * it marks the siblings.
 */
#define INJECT_OP_STALL_KEXIT_KILL 273

/* STALL_FAULT_KILL(pid, ms): the next fault delivered to pid spins after it has
 * marked the siblings for the kill and before it sends them the kill's IPIs,
 * until a watched thread returns to U-mode with the kill pending
 * (INJECT_SITE_KILL_ESCAPED), or ms.
 */
#define INJECT_OP_STALL_FAULT_KILL 274

enum inject_site {
    STALL_LOCK,
    STALL_LOCK_EARLY,
    STALL_LOCK_PROPAGATED,
    STALL_FORCE_READY,
    STALL_SYNC_WAKER,
    STALL_BLOCK,
    STALL_REPLY_CLAIM,
    STALL_REPLY_UNBLOCK,
    STALL_CLAIM_HELD,
    STALL_FORCE_CLAIMED,
    STALL_CAP_PEEK,
    STALL_READY,
    STALL_SWITCH,
    STALL_SEND_PICK,
    STALL_STEAL,
    STALL_CANCEL,
    STALL_REPRIO,
    STALL_UNBLOCK_FORCE,
    STALL_UNBLOCK_REPLY,
    STALL_KPAGE_ZERO,
    STALL_THREAD_CREATE,
    STALL_TIMER_FIRE,
    STALL_IMTO_BOUNCE,
    STALL_BLOCK_RECHECK,
    STALL_INJECT_SNAPSHOT,
    STALL_TIMEOUT_START,
    STALL_IRQ_DISPATCH,
    STALL_TIMER_SETTIME,
    STALL_NOTIFICATION_LEND,
    STALL_STOP,
    STALL_SEND_HANDOFF,
    STALL_BLOCK_RELEASE,
    STALL_EXIT_HEIR,
    STALL_EXIT_FLAG,
    STALL_VECTOR_GROW,
    STALL_SEND_LEND,
    STALL_COPIER,
    STALL_CHAN_DESTROY,
    STALL_FORCE_JOIN,
    STALL_IRQ_TARGET,
    STALL_IRQ_CLAIM,
    STALL_THREAD_COUNTED,
    STALL_IRQ_MARK,
    STALL_REMOTE_PIN,
    STALL_ATTACH_PUBLISH,
    STALL_ARM,
    STALL_NETCON_READY,
    STALL_LOAN_MATCH,
    STALL_RUNMASK_MOVE,
    STALL_DEFERRED_FIRE,
    STALL_IMTO_PENDING,
    STALL_STOP_PARK,
    STALL_STOP_PARKED,
    STALL_THREAD_CONT,
    STALL_KEYDATA,
    STALL_CAP_SWEEP,
    STALL_REMOTE_END,
    STALL_NOTIFY_CLAIM,
    STALL_SEEN_READY,
    STALL_EVENT_COPIED,
    STALL_DETACH,
    STALL_DETACH_PREEMPT,
    STALL_DETACH_WOKE,
    STALL_NOTIFY_STATUS,
    STALL_SS_DROP,
    STALL_SS_RESTORE,
    STALL_SCHED_SET_FREE,
    STALL_REPRIO_LOCK,
    STALL_READY_LINK,
    STALL_SCHED_SET,
    STALL_PRIO_SETTLE,
    STALL_REMOTE_FORWARD,
    STALL_PAGE_REFRESH,
    STALL_XFER_STORE,
    STALL_PI_WALK_OWNER,
    STALL_PI_CYCLE_CONFIRM,
    STALL_SYNC_KEYED,
    STALL_SYNC_PROBED,
    STALL_JOIN_KILL,
    STALL_KEXIT_KILL,
    STALL_FAULT_KILL,
    STALL_SITES,
    INJECT_SITE_TURNSTILE = STALL_SITES,
    INJECT_SITE_REPLY_DETACHED,
    INJECT_SITE_SNAPSHOT_RELEASED,
    INJECT_SITE_IMTO_RELEASED,
    INJECT_SITE_RECHECK_RELEASED,
    INJECT_SITE_IRQ_DISPATCH_RELEASED,
    INJECT_SITE_COPIER_CANCELLED,
    INJECT_SITE_FORCE_JOIN_DEAD,
    INJECT_SITE_IRQ_TARGET_MOVED,
    INJECT_SITE_IRQ_CLAIM_MOVED,
    INJECT_SITE_IRQ_MARK_WAITED,
    INJECT_SITE_NETCON_PASSED,
    INJECT_SITE_LOAN_MATCH_RELEASED,
    INJECT_SITE_DEFERRED_FIRE_PAST,
    INJECT_SITE_IMTO_PENDING_SEEN,
    INJECT_SITE_STOP_PARK_WAITED,
    INJECT_SITE_STOP_PARKED_WAITED,
    INJECT_SITE_THREAD_CONT_STOP,
    INJECT_SITE_KEYDATA_RELEASED,
    INJECT_SITE_NOTIFY_CLAIM_WOKEN,
    INJECT_SITE_SEEN_READY_DONE,
    INJECT_SITE_NOTIFY_STATUS_RELEASED,
    INJECT_SITE_SS_DROP_DONE,
    INJECT_SITE_SS_RESTORE_DONE,
    INJECT_SITE_SCHED_SET_FREE_YIELD,
    INJECT_SITE_UNBLOCK_FAILED,
    INJECT_SITE_JOIN_KILL_TAKEN,
    INJECT_SITE_KILL_ESCAPED,
    INJECT_SITE_KEXIT_KILL_TAKEN
};

/* DEFER_EXIT: retire the caller's siblings and return the active thread count,
 * or 0 while a sibling is still being created (retry). At 1, arm a hold of its
 * exit request across both teardown passes. -EBUSY while an earlier request is
 * armed or held, -ENOTSUP unless both SMP and SMP_MSGOPT are enabled.
 * EXIT_STATUS(pid): 1 if that pid reached the second-pass deferral, 2 if a hold
 * precondition failed, 0 if neither was seen.
 */
#define INJECT_OP_DEFER_EXIT 90
#define INJECT_OP_EXIT_STATUS 91

/* TLB_FLUSH_HELD(hart, ms): stall hart as SPIN_IRQOFF does and, once it is
 * inside the stall, shoot down every other hart's TLB: past the report limit
 * the wait reports hart. ret is the wait in microseconds, or -EAGAIN when the
 * ticket this call posted hart was not posted inside the stall, not answered,
 * or the call returned before the stall ended; -ETIMEDOUT when the stall never
 * began, -EINVAL as SPIN_IRQOFF.
 */
#define INJECT_OP_TLB_FLUSH_HELD 92

/* DBGPRINT_POLLS(hart): how many times ksys_dbgprint on hart has answered a TLB
 * flush request between its chunks, since boot (low 31 bits).
 */
#define INJECT_OP_DBGPRINT_POLLS 93

/* FAIL_NEXT_UNBLOCK(pid, any): the next unblock notification force_ready makes
 * for a reply-blocked thread of pid without a reserved one (UNBLOCK_RESERVED)
 * is not delivered, as when no receiver waits and the pool is exhausted: the
 * thread is readied as if its server had answered the unblock. A reserved
 * notice is delivered and leaves the arm set, unless any is non-zero, which
 * fails it as well, for the path a thread made at boot still takes. Consumed
 * once; INT32_MAX disarms. SITE_STATUS(UNBLOCK_FAILED) reports it.
 */
#define INJECT_OP_FAIL_NEXT_UNBLOCK 94

#define INJECT_SPIN_MAX_MS 10000

/* Injected interrupts-off spins, so intrevent_flush()'s spin watchdog does not
 * crash() on a deliberate stall. High half counts spins started, low half harts
 * inside one. inject_stall_overlapped(token) is true if a spin was active at
 * the token or any began or ended since.
 */
extern atomic_ullong inject_spin_state;

/* The time (r_time) each hart last began and ended an IPI_DEBUG_SPIN stall. */
extern _Atomic uint64_t inject_spin_began[], inject_spin_ended[];

/* For DBGPRINT_POLLS: ksys_dbgprint takes this hart's pc_tlb_flush_done before
 * its cpu_tlb_flush_poll() and passes it after, which counts a change.
 */
unsigned inject_tlb_done_now(void);
void inject_dbgprint_polled(unsigned done_before);

static inline void inject_spin_begin(void)
{
    atomic_fetch_add_explicit(&inject_spin_state, (1ULL << 32) + 1,
                              memory_order_relaxed);
}

static inline void inject_spin_end(void)
{
    atomic_fetch_sub_explicit(&inject_spin_state, 1, memory_order_relaxed);
}

static inline unsigned long long inject_stall_token(void)
{
    return atomic_load_explicit(&inject_spin_state, memory_order_relaxed);
}

static inline int inject_stall_overlapped(unsigned long long token0)
{
    return (token0 & 0xffffffffULL) != 0 || inject_stall_token() != token0;
}

struct kcall_args_debug_inject {
    unsigned op;
    uint64_t arg0;
    uint64_t arg1;
    int ret; /* 0 / EINVAL / ..., or the ALLOC_STATUS answer */
};

#endif
