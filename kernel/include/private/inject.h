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

/* SPIN_CONSOLE(hart, ms): like SPIN_IRQOFF, but hart holds the console lock for
 * the whole spin, so any other hart's ordinary kprintf waits (the fixture for
 * the watchdog's lock-free report).
 */
#define INJECT_OP_SPIN_CONSOLE 5

/* FAIL_NEXT_ALLOC(kstat_soul_id, pid): the next ordinary object_alloc of that
 * pool charged to that process fails once.
 */
#define INJECT_OP_FAIL_NEXT_ALLOC 3
/* ALLOC_STATUS: ret is 1 if the armed failure was consumed, else 0. */
#define INJECT_OP_ALLOC_STATUS 4

/* FAIL_NEXT_SCHED_SET(pid, count): the next count SchedSet kcalls by that
 * process that lower the caller's own priority fail with EINVAL, after they
 * have applied the change. A kcall that reschedules its caller and then fails
 * is otherwise unreachable, and the test of the error status reaching a thread
 * that was switched out needs one. Each failure first waits a short window with
 * the other harts kicked, so a caller exposed to them inside the call is
 * resumed there rather than racing the status store by luck.
 */
#define INJECT_OP_FAIL_NEXT_SCHED_SET 6
/* SCHED_SET_STATUS: ret is how many armed failures have been delivered. */
#define INJECT_OP_SCHED_SET_STATUS 7

/* SCHED_SET_DISPLACED: ret is how many injected failures found their caller
 * switched out, or its switch still owed to kernel_exit, when the error status
 * was written.
 */
#define INJECT_OP_SCHED_SET_DISPLACED 8

/* FAIL_NEXT_TURNSTILE(pid): the next allocation of a PI turnstile on behalf of
 * that process fails once, whether it is a condvar wait's reservation or a
 * contended lock's own. SITE_STATUS(TURNSTILE) reports whether it was consumed.
 */
#define INJECT_OP_FAIL_NEXT_TURNSTILE 9

/* STALL_MUTEX_LOCK(pid, ms): the next contended PI mutex lock by that process
 * stalls for ms milliseconds in the window where it has published its wait but
 * not yet queued, with the chain lock dropped. SITE_STATUS(STALL_LOCK) reports
 * whether the stall was taken. A race that needs another thread to act in that
 * window is otherwise a matter of luck.
 */
#define INJECT_OP_STALL_MUTEX_LOCK 10

/* STALL_FORCE_READY(pid, ms): the next force_ready of a thread of that process
 * that read it as a condvar, semaphore or mutex waiter, or as a receiver,
 * stalls for ms milliseconds before it takes the wait chain or channel lock,
 * the window in which the waiter can be woken and block again.
 * SITE_STATUS(STALL_FORCE_READY) reports whether the stall was taken.
 */
#define INJECT_OP_STALL_FORCE_READY 11

/* PTE_SUPERPAGE(pid, va): make the 2 MiB slot at va, which must be empty and
 * under a table that exists, a 2 MiB leaf in that process's page table, so a
 * MAP over it meets a superpage. PTE_CLEAR_SUPERPAGE(pid, va) takes it out
 * again. Planting also clears MANIP_PARTIAL. The leaf is read-only and maps
 * physical page 0; the test must not touch it. The target must be a live
 * process that is not exiting (a test names itself): an address space is freed
 * without waiting for a reader.
 */
#define INJECT_OP_PTE_SUPERPAGE 12
#define INJECT_OP_PTE_CLEAR_SUPERPAGE 13

/* PTE_PROBE(pid, va): ret is 1 if that process's page table has a valid leaf
 * mapping va, else 0, or minus an errno if the process or address is bad.
 */
#define INJECT_OP_PTE_PROBE 14

/* MANIP_PARTIAL: ret is how many pages the most recent MAP that failed in
 * cpu_pte_manipulate had done when it failed, as the kernel reported it to
 * roottask (0 if none failed since a PTE_SUPERPAGE). Roottask maps one 2 MiB
 * region per call, so it counts the pages of the call that failed.
 */
#define INJECT_OP_MANIP_PARTIAL 15

/* FAIL_PTE_MAP(pid, pages | va): the next MAP of more than pages pages in that
 * process's address space stops after pages pages with ENOMEM, as if the page
 * table allocator ran dry there. The page-aligned va ORed into the low pages
 * bits (pages is under 4096) limits it to the MAP that starts at va, which then
 * stops at va plus pages pages in whichever of its 2 MiB calls covers that
 * page; 0 means any. ALLOC_STATUS reports whether it was taken. Planting a
 * superpage or arming this clears MANIP_PARTIAL.
 */
#define INJECT_OP_FAIL_PTE_MAP 16

/* STALL_MUTEX_EARLY(pid, ms): like STALL_MUTEX_LOCK, but the stall comes
 * earlier, with the chain lock held, after the contended lock saw the mutex
 * busy and before it publishes WAITING. A holder that releases in user space
 * meanwhile leaves a free word for the waiter to publish onto.
 */
#define INJECT_OP_STALL_MUTEX_EARLY 17

/* STALL_MUTEX_PROPAGATED(pid, ms): like STALL_MUTEX_LOCK, but the stall comes
 * after the waiter has lent its priority to the owner and before it takes the
 * chain lock again, the window in which an unlock hands the mutex to another
 * waiter that was not lent it.
 */
#define INJECT_OP_STALL_MUTEX_PROPAGATED 18

/* PRIO_SETTLE_STATS(what): what 0, ret is how many deferred priority settles
 * (K29) ran in thread context since the last reset; 1, how many priority
 * recomputations ran inside force_ready's client departure, which must be none:
 * force_ready runs in timer and event context under caller locks; 2 resets the
 * counters and 3 reads the subset of deferred settles run on idle harts with
 * interrupts off. 4 arms an idle hold of ms (the second argument): the next
 * time the boot hart's idle loop finds a deferred settle queued on it, it
 * dispatches no thread for that long, as a hart with nothing to run would, so
 * only the idle loop's own settle can end the loan; 5 reads how many holds
 * began, and 6 how many deferred settles the boot hart ran while one was in
 * progress. A reset disarms the hold and ends one in progress.
 */
#define INJECT_OP_PRIO_SETTLE_STATS 19

/* BUSY_SETTLE(pid, spinner << 32 | server, as pthread_t values) arms one sample
 * of a deferred priority settle that meets a busy user thread on the boot hart:
 * the server of that process queued there, and the next interrupt that finds a
 * settle queued as the spinner's frame, with no reschedule flag set on it,
 * returns, unless the server was settled before then. That return is decided
 * without the preemption sentinel, so only the queued settle can send it to the
 * dispatcher. BUSY_SETTLE(0, 0) disarms, prints the sample and returns EOK when
 * the return took the dispatch path and the settle ran, ENOENT otherwise.
 */
#define INJECT_OP_BUSY_SETTLE 210

/* WAKE_CLAIM(pid, tid << 32 | kind): claim the open lockless wait of thread tid
 * (as pthread_t) of pid, at its current wake count, as a waker of a wait of
 * kind (INJECT_WAKE_*) would once it had seen the thread blocked, and ready the
 * thread when the claim wins: EOK. EBUSY when it is refused, as for a kind
 * other than the one the thread opened; ESRCH for no such thread, EAGAIN for
 * one in no lockless wait. A waker that read a state left from another kind of
 * wait comes with the count of this one, which the claim must not accept.
 */
#define INJECT_OP_WAKE_CLAIM 220
#define INJECT_WAKE_SLEEP 1
#define INJECT_WAKE_INTR 2
#define INJECT_WAKE_COPIER 3

/* FIRE_IST(pid, id): deliver one interrupt of interrupt attachment id of
 * process pid to its thread, as the dispatch of its source would, without the
 * mask and claim of a real source: EOK, or ESRCH for no such attachment. A test
 * with one real interrupt source raises a second attachment's interrupt.
 */
#define INJECT_OP_FIRE_IST 221

/* TAKE_RACE(pid, tid): arm the next interrupt delivery to thread tid (as
 * pthread_t) of process pid that finds it not waiting to meet that thread's
 * next interrupt wait step by step: the delivery marks the interrupt pending
 * after the thread published its wait, takes the mark back once the thread has
 * seen it, loses the claim of the wait to the thread, and marks again only
 * after the thread's first take found no mark. TAKE_RACE(0, 0): EOK when every
 * step was met, else EBUSY. Each step waits TAKE_RACE_WAIT_MS at most.
 */
#define INJECT_OP_TAKE_RACE 222

/* STALL_CAP_SWEEP(pid, tid << 32 | ms): the next walk of every capability table
 * that thread tid (as pthread_t) of process pid makes before it frees an object
 * holds once it has been through its own process's table, until SITE_RELEASE or
 * after ms milliseconds: the tables after that one are still to be revoked.
 */
#define INJECT_OP_STALL_CAP_SWEEP 223

/* SITE_STATUS(site) returns one after that particular injection was taken.
 * SITE_RELEASE(site) ends the current stall before its watchdog expires.
 */
#define INJECT_OP_SITE_STATUS 20
#define INJECT_OP_SITE_RELEASE 21
#define INJECT_OP_STALL_SYNC_WAKER 22
#define INJECT_OP_SYNC_WAKE_CLAIMS 23
#define INJECT_OP_INTR_BEFORE_SWITCH 24

/* STALL_BLOCK(pid, tid << 32 | ms): thread tid (as pthread_t) of pid stalls the
 * next time it is about to publish a blocked state: past every pending check of
 * the kernel call, still running. A kill or a cancel posted during the stall
 * finds a running thread and must still reach it once it blocks.
 */
#define INJECT_OP_STALL_BLOCK 25

/* CRASH(how): the calling hart reports a fatal error and takes the kernel's
 * crash path, as a kernel fault or a failed assertion does: the crash
 * rendezvous, which prints every hart's report and halts (how 0). Or it reports
 * and powers the machine off through the SBI, as a roottask crash does (how
 * INJECT_CRASH_SHUTDOWN). For the harness's crash dump.
 */
#define INJECT_OP_CRASH 26
#define INJECT_CRASH_SHUTDOWN 1

/* STALL_REPLY_CLAIM(pid, ms): the next reply, error or follow-up copy by a
 * thread of that process stalls after the rcvid lookup and before it reads the
 * connection's channel, until a channel destroy on another hart has detached
 * the connection or ms milliseconds pass. SITE_STATUS(STALL_REPLY_CLAIM)
 * reports whether the stall was taken, and
 * SITE_STATUS(INJECT_SITE_REPLY_DETACHED) whether a detach ended it.
 */
#define INJECT_OP_STALL_REPLY_CLAIM 27

/* PREEMPT_REPLY_UNBLOCK(pid): the next reply by a thread of that process that
 * removes a queued unblock notification restarts as if a preemption were
 * pending (after a 1 ms stall). SITE_STATUS(STALL_REPLY_UNBLOCK) reports
 * whether it was.
 */
#define INJECT_OP_PREEMPT_REPLY_UNBLOCK 28

/* XFER_TRACE(pid): count, for the threads of that process, what its stepped
 * message copies do from now on. XFER_STATS(what) reads a counter:
 * INJECT_XFER_STARTS stepped copies begun from byte 0, INJECT_XFER_YIELDS steps
 * that ended in a restart, INJECT_XFER_PEEKS transfers of a message's head to
 * or from a kernel buffer (the header peek and its write-back), and
 * INJECT_XFER_BUDGETS steps (of a copy or a vector scan) that ended because
 * their time was up, not because a preemption was pending. INJECT_XFER_COPIER
 * counts the msg copier's calls that took up a job (a long send matched with a
 * parked receiver, copied by roottask's copier thread) whose sender is of the
 * traced process: one per step, so more than one means the copy was stepped.
 */
#define INJECT_OP_XFER_TRACE 29
#define INJECT_OP_XFER_STATS 30

/* STALL_CLAIM_HELD(pid, ms): the next msg_readv by a thread of that process
 * stalls with its claim on the client held, until SITE_RELEASE or ms.
 * STALL_FORCE_CLAIMED(pid, ms): the next force_ready of a thread of that
 * process that finds it claimed releases the STALL_CLAIM_HELD stall and then
 * waits, before it hands its wake to the claimer, for the claim to go or ms to
 * pass. Together they put a claimer's release inside a waker's decision.
 */
#define INJECT_OP_STALL_CLAIM_HELD 33
#define INJECT_OP_STALL_FORCE_CLAIMED 34

/* STALL_CAP_PEEK(pid, tid << 32 | ms): thread tid (as pthread_t) of pid stalls
 * the next time it has copied a long message and is about to look at its head
 * for a native capability header: the window in which a sibling of the sender
 * can rewrite the header the receiver was already given.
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

/* INTR_AFTER_SELECT(pid): like INTR_BEFORE_SWITCH, but the interrupt arrives
 * after the blocking IST has chosen the next thread, the window in which the
 * scheduler drops the dispatch lock to look for a thread to steal.
 */
#define INJECT_OP_INTR_AFTER_SELECT 31

/* INTR_SELECT_SEEN: ret is what the last INTR_AFTER_SELECT injection found: 0
 * not taken, 1 no thread had been chosen, or 2 plus the chosen thread's
 * pthread_t shifted left by 8. Reading it resets it.
 */
#define INJECT_OP_INTR_SELECT_SEEN 32

/* STALL_READY(pid, tid << 32 | ms): the next wakeup of thread tid (as
 * pthread_t) of pid stalls for ms milliseconds at the start of ready(), when
 * its waker has claimed the wait and the thread still reads as waiting. A
 * second waker that claims the same wait meanwhile readies it twice.
 */
#define INJECT_OP_STALL_READY 36

/* STALL_SWITCH(pid, tid << 32 | ms): thread tid of pid holds its hart for ms
 * milliseconds the next time that hart is about to switch away from it: while
 * block() looks at the other harts for a thread to steal, with the dispatch
 * lock dropped, or after a reschedule has queued it READY. A wakeup or a steal
 * in that window finds it still the hart's current thread.
 */
#define INJECT_OP_STALL_SWITCH 37

/* STALL_SEND_PICK(pid, tid << 32 | ms): thread tid (as pthread_t) of pid stalls
 * in its next msg_sendv right after it has looked for a waiting receiver and
 * dropped the channel lock: the window in which the receiver it saw, if it did
 * not claim it, is woken by somebody else.
 */
#define INJECT_OP_STALL_SEND_PICK 38

/* STALL_STEAL(pid, tid << 32 | ms): the next steal of thread tid of pid from
 * another hart's run queue holds the stealing hart for ms milliseconds between
 * the two dispatch locks, with the thread off every queue and not yet current:
 * an unready() meanwhile finds it in transit.
 */
#define INJECT_OP_STALL_STEAL 40

/* POKE(pid, tid << 8 | action): act on thread tid (as pthread_t) of pid as a
 * stray waker or a teardown would: INJECT_POKE_READY calls ready() on it,
 * INJECT_POKE_STOP unready()s it into STATE_STOPPED, INJECT_POKE_UNBLOCK calls
 * force_ready() on it, as a SIGEV_UNBLOCK does. For tests that hold a scheduler
 * window open and need a second party in it. ret is EOK or ESRCH.
 */
#define INJECT_OP_POKE 41
#define INJECT_POKE_READY 0
#define INJECT_POKE_STOP 1
#define INJECT_POKE_UNBLOCK 2

/* SCHED_STATS(what): what 0, ret is how many remote dispatch locks a steal scan
 * took on a queue it then found empty, since boot; what 1, how many times
 * thread_set_as_prp took thread_as_slock (mod 2^31); what 2 and 3, how many
 * remote dispatch locks the steal scan of select_thread (2) and of the idle
 * loop (3) took and released without taking a thread, on the queues of the CPUs
 * in the mask arg1 (0: every CPU), mod 2^31.
 */
#define INJECT_OP_SCHED_STATS 42

/* STALL_CANCEL(pid, ms): the next cancel of a thread of pid by another thread
 * stalls for ms milliseconds after it read the target's wait as cancelable and
 * before it posts the cancel and ends that wait: the target can be woken
 * meanwhile, disable cancellation and wait again.
 */
#define INJECT_OP_STALL_CANCEL 43

/* STALL_REPRIO(pid, tid << 32 | ms): the next priority change of thread tid (as
 * pthread_t) of pid while it is READY holds the changing hart for ms
 * milliseconds once it has moved the thread to its new priority, before it
 * returns: a stop meanwhile must still keep the thread from running.
 */
#define INJECT_OP_STALL_REPRIO 44

/* HOLD_EXIT_DESTROY(pid, ms): for ms from now, roottask's pass at destroying
 * the threads of that process (kext_exit_destroy_threads) asks to be made again
 * (EAGAIN) after doing its work, as it does while a thread is held by a message
 * transfer. One process at a time; the hold ends by itself.
 */
#define INJECT_OP_HOLD_EXIT_DESTROY 45

/* STALL_UNBLOCK_RACE(pid, ms): hold open the window between a REPLY timeout's
 * look for a claim on its client and its unblock notification, against a reply
 * to that client. The next force_ready of a reply-blocked thread of pid on a
 * channel that wants unblock notifications, before it tests the client's claim
 * under the channel lock, waits for a claim on the client or ms milliseconds
 * (STALL_UNBLOCK_FORCE). The next reply or error by a thread of pid, once it
 * has looked for a queued unblock notification, waits for one to be marked
 * queued or ms milliseconds (STALL_UNBLOCK_REPLY). SITE_STATUS reports each.
 */
#define INJECT_OP_STALL_UNBLOCK_RACE 46

/* SLOW_KPAGE_ZERO(pid, us << 32 | count): the roottask thread that next zeroes
 * a page while serving a request of process pid (kext_kpage_zero, the zeroing
 * of a MAP) takes us microseconds longer for that page and each of the next
 * count - 1 pages it zeroes, so a MAP of a few MiB lasts seconds and a kill
 * lands in the middle of it. SITE_STATUS(STALL_KPAGE_ZERO) reports whether it
 * began; SITE_RELEASE ends it.
 */
#define INJECT_OP_SLOW_KPAGE_ZERO 47

/* STALL_THREAD_CREATE(pid, ms): the next thread_create in process pid, once it
 * has published the new thread and before it counts it active, spins for ms
 * milliseconds (STALL_THREAD_CREATE), so a kill of pid lands while the thread
 * is half made. SITE_STATUS reports whether it was taken.
 */
#define INJECT_OP_STALL_THREAD_CREATE 48

/* RCU_STALL_WAITS(hart, reset): ret is how many RCU-sched grace-period waits on
 * hart had to wait for a hart held in an injected stall (inject_stall_until) to
 * leave its kernel call; reset clears the count after it is read. The waiter
 * spins its own hart all that time, so a stall of seconds holds that hart too,
 * whatever thread a test expected to run there. A test that sees the count of
 * its thread's hart rise during its window knows its setup was spoiled by that,
 * not by the code under test.
 */
#define INJECT_OP_RCU_STALL_WAITS 49

/* STALL_TIMER_FIRE(pid, tid << 32 | ms): the next timer of thread tid (as
 * pthread_t) of pid that the timer expiry (timer_expiry) finds due holds the
 * hart that fired it, with interrupts off, between recording the fire under the
 * wheel lock and delivering it: the window in which the wait the timer was
 * armed for can end by another path and the thread start the next one. A fire
 * whose deadline had passed when the timer was armed is delivered by the kernel
 * path that armed it (timer_activate_impl, or timeout_deferred_fire after the
 * caller drops its lock), not by the expiry, and is not held: the arm stays for
 * the next expired timer. The hold lasts until the thread has been woken and is
 * in a nanosleep again, or ms milliseconds.
 */
#define INJECT_OP_STALL_TIMER_FIRE 50

/* ABANDON_EXEC(pid): the next exec of a thread of pid is given up in its first
 * kernel step, as when the loader shell goes away between two calls of that
 * step: the first call does its work and asks to be made again (EAGAIN), and
 * the next one fails with ESRCH, so roottask answers the caller with the error
 * and the caller carries on.
 */
#define INJECT_OP_ABANDON_EXEC 51

/* Fail a page-zero kcall for this client PID after arg1 kcalls; PID 0 disarms.
 * Like SLOW_KPAGE_ZERO, it assumes one armer: re-arm only after every page-zero
 * call that could see the previous arm has returned, or an old call can consume
 * or corrupt the new arm.
 */
#define INJECT_OP_FAIL_KPAGE_ZERO 52
/* Return whether the most recent page-zero failure was consumed. */
#define INJECT_OP_KPAGE_ZERO_STATUS 53

/* Stall a named process/thread at the IMTO-bounce or block-recheck window: arg1
 * is tid<<32 | ms. SITE_STATUS(INJECT_SITE_RECHECK_RELEASED) reports whether a
 * block-recheck hold claimed since the latest arm ended after observing release
 * and the held recheck has finished acting on its thread.
 */
#define INJECT_OP_STALL_IMTO_BOUNCE 54
#define INJECT_OP_STALL_BLOCK_RECHECK 55

/* ARM_QUERY(site, 0): for a tid-keyed site, returns pid in arg0 (UINT64_MAX
 * before the first arm, after it is claimed, or after it is disarmed),
 * tid << 32 | ms in arg1, and taken | release << 1 in ret. A negative ret
 * is an error. This diagnostic snapshot is not atomic across fields; use it
 * only while no other caller arms, claims or releases that site.
 */
#define INJECT_OP_ARM_QUERY 57

/* STALL_SNAPSHOT(pid, tid << 32 | ms): hold that caller after it snapshots an
 * inject request, until SITE_RELEASE or the bounded stall expires.
 * SITE_STATUS(INJECT_SITE_SNAPSHOT_RELEASED) reports whether it was released.
 * Use one controller on another hart. Wait for the site to be taken before
 * changing the request; keep the request mapped and writable. Release before a
 * claim is latched and ends the later hold immediately, so it proves no hold.
 * Do not re-arm until the held call returns, then read the released status.
 * SITE_STATUS, SITE_RELEASE and STALL_SNAPSHOT do not consume the arm.
 */
#define INJECT_OP_STALL_SNAPSHOT 58

/* Disarm the pending IMTO-bounce arm and release any claimed hold. No
 * concurrent armer is allowed; wait for all possible receiver calls that could
 * claim the arm to return before rearming. ARM_QUERY does not report whether a
 * claimed hold has finished. SITE_STATUS(INJECT_SITE_IMTO_RELEASED) reports
 * whether a hold claimed since the latest arm ended after observing release.
 * Both arguments must be zero.
 */
#define INJECT_OP_DISARM_IMTO 59

/* STALL_TIMEOUT_START(pid, tid << 32 | ms): the next arm of the timeout timer
 * of thread tid (as pthread_t) of pid, by any hart, holds that hart in
 * timeout_start after it has seen the thread waiting in a state its timeout
 * flags name and before it marks the timer active, until SITE_RELEASE or ms
 * milliseconds: the window in which a wake on another hart can end that wait.
 */
#define INJECT_OP_STALL_TIMEOUT_START 60

/* STALL_IRQ_DISPATCH(pid, ms): the next PLIC dispatch that delivers to an
 * attachment of pid holds the claiming hart in the trap, once it has delivered
 * and before it leaves the dispatch, until pid issues __interrupt_mask (or
 * SITE_RELEASE), or ms milliseconds: a receiver the delivery woke can run on
 * another hart, and mask or unmask, in that window.
 * SITE_STATUS(INJECT_SITE_IRQ_DISPATCH_RELEASED) reports whether the hold ended
 * on a release, which shows the receiver's mask ran before the dispatch was
 * done.
 */
#define INJECT_OP_STALL_IRQ_DISPATCH 61

/* PIN_COUNT(pid, tid << 32 | mode): mode 1 raises the lifetime pin count of
 * thread tid (as pthread_t) of pid from 0 to its ceiling, so every later
 * tthread_pin of it fails with EAGAIN; mode 0 lowers it from the ceiling back
 * to 0; mode 2 only checks that it is 0. EBUSY if the count is not the one the
 * mode expects, ESRCH once the thread has left its process's thread vector, as
 * the call's status in ret. Restore before the thread exits: its reap waits for
 * the count to reach 0, and once it has left the vector no mode finds it, so a
 * saturated thread that exits or is killed spins its reap for good. Saturate
 * only a thread that joins no thread meanwhile: thread_destroy and
 * ksys_thread_detach crash() when they cannot pin the joiner.
 */
#define INJECT_OP_PIN_COUNT 63
#define INJECT_PIN_RESTORE 0
#define INJECT_PIN_SATURATE 1
#define INJECT_PIN_IDLE 2

/* STALL_TIMER_SETTIME(pid, ms): the next timer_settime in process pid spins for
 * ms milliseconds once it has taken the timer off the wheel and before it puts
 * it back, so another settime of the same timer lands in between. SITE_STATUS
 * reports whether it was taken; SITE_RELEASE ends it.
 */
#define INJECT_OP_STALL_TIMER_SETTIME 64

/* STALL_NOTIFICATION_LEND(pid, ms): the next notification send by process pid
 * that queues spins for ms milliseconds once it has dropped the channel lock
 * and before it lends the notification's priority to the channel's threads, so
 * a receive can take the notification in between. SITE_STATUS reports whether
 * it was taken; SITE_RELEASE ends it.
 */
#define INJECT_OP_STALL_NOTIFICATION_LEND 65

/* STALL_STOP(pid, ms): the next thread of process pid that takes a pending stop
 * on its way back to user mode spins for ms milliseconds once it has decided to
 * stop and before it publishes STATE_STOPPED, so a continue (SIGCONT, a
 * debugger run or detach) lands in between. SITE_STATUS reports whether it was
 * taken; SITE_RELEASE ends it.
 */
#define INJECT_OP_STALL_STOP 66

/* STALL_SEND_HANDOFF(pid, ms): the next message send handed to a waiting
 * receiver of process pid spins for ms milliseconds once it has taken the
 * receiver off the channel's receive queue and dropped the channel lock, and
 * before the receiver runs, so a notification can be queued on the channel in
 * between. The receiver's process is matched, not the sender's, so the sends a
 * test makes to servers while armed do not take it. SITE_STATUS reports whether
 * it was taken; SITE_RELEASE ends it.
 */
#define INJECT_OP_STALL_SEND_HANDOFF 74

/* STALL_SEND_LEND(pid, ms): the next message send that queues on a channel of
 * process pid, with no receiver waiting, spins for ms milliseconds once it has
 * queued and blocked, and before it lends its priority to the threads that last
 * received on the channel, so a receive can take the send in between. The
 * channel's process is matched, not the sender's, as for STALL_SEND_HANDOFF.
 * SITE_STATUS reports whether it was taken; SITE_RELEASE ends it.
 */
#define INJECT_OP_STALL_SEND_LEND 86

/* STALL_COPIER(pid, ms): the msg copier, once a step of a job whose sender is
 * of process pid ends with the job queued again, takes no job for ms
 * milliseconds: its calls leave the job queued and yield, so the job is held
 * between two steps, both its endpoints claimed, with no copier step running,
 * the state a channel destroy must give it up from, and the copier's hart goes
 * on running other threads. While it is armed, every step of such a job ends at
 * its first read of the clock, after some of the copy is done, so the job is
 * put back between steps however fast the hart copies. SITE_STATUS reports
 * whether it was taken. The hold ends on SITE_RELEASE, after ms, or once a
 * channel destroy gives the held job up;
 * SITE_STATUS(INJECT_SITE_COPIER_CANCELLED) reports whether it ended that last
 * way. An arm while a hold is on is refused (EBUSY). SITE_RELEASE before the
 * hold is taken withdraws the arm: SITE_STATUS stays false and no hold begins
 * until the next arm.
 */
#define INJECT_OP_STALL_COPIER 87

/* STALL_CHAN_DESTROY(pid, ms): the next channel destroy of process pid that
 * finds a server connection still linked spins for ms milliseconds once it has
 * taken the connection out of chancons and seen links nonzero, and before it
 * clears the connection's channel, so the client's last detach can come in
 * between. No lock is held there. SITE_STATUS reports whether it was taken;
 * SITE_RELEASE ends it.
 */
#define INJECT_OP_STALL_CHAN_DESTROY 88

/* STALL_FORCE_JOIN(pid, ms): the next force_ready of a thread of process pid
 * that read it waiting for a thread (STATE_WAITTHREAD, a creator waiting for
 * its new thread to start, or STATE_JOIN) spins, before it takes vec_slock to
 * claim that wait, until the thread reads STATE_DEAD or for ms milliseconds.
 * Another waker can then end the wait, and the thread run and start to reap
 * itself, while this one still holds its stale view of the wait. A force_ready
 * from thread_destroy, which holds the thread's destroy claim, is passed over:
 * the thread cannot die until it lets go. SITE_STATUS reports whether it was
 * taken, SITE_STATUS(INJECT_SITE_FORCE_JOIN_DEAD) whether the hold ended with
 * the thread read STATE_DEAD rather than at its time; SITE_RELEASE ends it.
 */
#define INJECT_OP_STALL_FORCE_JOIN 89

/* STALL_BLOCK_RELEASE(pid, tid << 32 | ms): the next time thread tid (as
 * pthread_t) of pid blocks through block_release (a mutex, condvar or semaphore
 * wait) and its hart switches to another thread, that hart holds, with its
 * dispatch lock taken, once it has dropped the wait's chain lock and before it
 * leaves block_release: the window in which the thread can be woken on another
 * hart and start a new wait. The hold ends once the thread is a queued sender
 * (STATE_SEND, its blocked_on published), on SITE_RELEASE, or after ms
 * milliseconds.
 *
 * BLOCK_RELEASE_SENDER(pid, tid << 32 | repair): what that thread is once the
 * held block_release has returned. ret is 0 while the hold has not seen the
 * thread queued as a sender or block_release has not returned yet, 1 when the
 * thread is queued on the connection the hold saw with its blocked_on intact, 2
 * when it is queued there with blocked_on NULL, 3 when it is no longer queued
 * there as a published sender (or is blocked on another connection), and minus
 * an errno. With repair nonzero, a 2 also puts back the blocked_on the hold
 * saw, so the send can still be received and the thread can leave. One test at
 * a time: it keeps that connection and its channel until it has asked, does not
 * re-arm while a hold may still run, and a nonzero answer consumes the
 * observation.
 */
#define INJECT_OP_STALL_BLOCK_RELEASE 70
#define INJECT_OP_BLOCK_RELEASE_SENDER 71

/* STALL_EXIT_HEIR(pid, ms): the next exiting thread of process pid that hands
 * prp->valid_thp on spins for ms milliseconds once it has picked the thread to
 * hand it to and before it stores it, so a second thread can exit in between.
 * SITE_STATUS reports whether it was taken; SITE_RELEASE ends it.
 */
#define INJECT_OP_STALL_EXIT_HEIR 80

/* STALL_EXIT_FLAG(pid, grow_ms << 32 | flag_ms): two holds in process pid. The
 * next exiting thread spins for flag_ms milliseconds before it marks its slot
 * in the thread vector (STALL_EXIT_FLAG), and the next growth of the thread
 * vector spins for grow_ms milliseconds, with vec_slock held, once it has
 * copied the slots and before it switches to the copy (STALL_VECTOR_GROW). A
 * growth that starts inside the first hold and outlasts it has the mark made
 * while the copy is under way. SITE_STATUS reports each; SITE_RELEASE ends it.
 */
#define INJECT_OP_STALL_EXIT_FLAG 81

/* EXIT_OVERLAPS: how many thread exits of a held process overlapped its hold
 * since STALL_EXIT_HEIR, STALL_THREAD_COUNTED or STALL_THREAD_CREATE was last
 * armed: for STALL_EXIT_HEIR, exit kernel calls that began, before their first
 * vec_slock, during the hold; for the other two, exit hand-overs (valid_thp and
 * timers) that ended during it. An exit test checks its exits really fell
 * inside the hold.
 */
#define INJECT_OP_EXIT_OVERLAPS 115

/* STALL_THREAD_COUNTED(pid, ms): the next thread_create in process pid spins
 * for ms milliseconds once it has counted the new thread active and before it
 * readies it, so the process's other threads can exit around a thread that can
 * no longer fail to be made and has not run. SITE_STATUS reports it.
 */
#define INJECT_OP_STALL_THREAD_COUNTED 116

/* GRANT_CAP(pid, cap): give a started test process the one capability bit cap,
 * one of INJECT_GRANT_CAPS, for privileged-call tests. RTMUX_PRIV_CAP_IPC,
 * which a started process never holds, lets a test register as the remote IPC
 * service. EINVAL for any other cap value; EBUSY for a process still loading:
 * its start sets its capabilities and would drop the grant.
 */
#define INJECT_OP_GRANT_CAP 82
#define INJECT_GRANT_CAPS                                            \
    (RTMUX_PRIV_CAP_IPC | RTMUX_PRIV_CAP_PA | RTMUX_PRIV_CAP_DEBUG | \
     RTMUX_PRIV_CAP_PROCESS | RTMUX_PRIV_CAP_SCHED)

/* NET_CRED(pid, coid): give the network connection coid of process pid, which
 * must be the remote IPC service, the remote credentials the service would
 * install for a connected remote client. Nothing in the kernel installs them,
 * and the rcvid calls on such a connection fail with EBADF until it has some.
 * The credential is static, so the connection's free has nothing to release.
 * ESRCH for no such process, EINVAL unless coid names a network connection of
 * the remote IPC service.
 */
#define INJECT_OP_NET_CRED 102

/* NET_VTHREAD(pid, vtid): create virtual thread vtid, stopped, for process pid,
 * which must be the remote IPC service: what the service would ask for to act
 * for a remote client's thread. Nothing in the kernel creates one. A destroy of
 * the service channel frees it with the others. EINVAL unless pid is the
 * service and vtid is below 0x8000, EBUSY for a vtid in use, ENOMEM or EAGAIN
 * when the thread or its slot cannot be had. Nothing orders it against another
 * NET_VTHREAD or the service channel's destroy: the test makes its calls one at
 * a time, with the service channel in place.
 */
#define INJECT_OP_NET_VTHREAD 103

/* REMOTE_REACH(reset): the set of remote IPC sites reached (enum
 * inject_remote_site, one bit each) since the last reset; a nonzero reset
 * clears it after reading.
 */
#define INJECT_OP_REMOTE_REACH 104

/* STALL_IRQ_TARGET(pid, ms): the next PLIC dispatch that loads a thread of pid
 * as the IST to wake holds the claiming hart once it has loaded it and before
 * it wakes it or marks it pending, until the attachment names another thread
 * (an exit passed it on), SITE_RELEASE, or ms milliseconds.
 * SITE_STATUS(INJECT_SITE_IRQ_TARGET_MOVED) reports whether the hold ended on
 * such a hand-over.
 */
#define INJECT_OP_STALL_IRQ_TARGET 111

/* STALL_IRQ_CLAIM(pid, mode << 32 | ms): the next PLIC claim of a level whose
 * first attachment belongs to pid holds the claiming hart before the claim's
 * intr_slock section, until the level's first attachment changes (mode 0: a
 * detach took it), or changes to another attachment (mode 1: a detach and an
 * attach replaced it), SITE_RELEASE, or ms milliseconds.
 * SITE_STATUS(INJECT_SITE_IRQ_CLAIM_MOVED) reports whether it ended on that
 * change.
 */
#define INJECT_OP_STALL_IRQ_CLAIM 112

/* HOLD_EXIT_THREAD(pid, tid << 32 | ms): the exit of process pid leaves its
 * thread tid (as pthread_t) alone, as one it cannot destroy yet: no destroy
 * pass acts on it, so it stays in whatever wait it is in, and each pass asks to
 * be made again while it is there. The hold ends ms milliseconds after the arm,
 * or, with ms 0, only on HOLD_EXIT_THREAD(0, 0), which disarms it: a thread
 * that never dies. One thread at a time.
 */
#define INJECT_OP_HOLD_EXIT_THREAD 107

/* SLOW_REAP(ppid, ms): the next child of ppid, other than the caller, whose
 * exit finds its threads all gone (kext_exit_destroy_threads) has its
 * destruction held for ms milliseconds from then, as HOLD_EXIT_DESTROY holds
 * it: one reap that takes that long, the negative control of the reap-time
 * gates. ppid 0 disarms it. One arming process at a time: the arm excludes the
 * last process to arm it.
 */
#define INJECT_OP_SLOW_REAP 108

/* IRQ_HEIR_PASSED(pid, arm): with arm nonzero, count from zero the threads of
 * process pid that an interrupt heir pick (interrupt_heir_locked) looks at and
 * passes over as unable to take a process-wide attachment (thread_heir_ok
 * false; the dying thread itself is not counted), and return 0. With arm 0, the
 * count so far for pid (0 for a pid not armed); minus EINVAL for a pid out of
 * range. A test shows its pick ran with an ineligible thread in view.
 */
#define INJECT_OP_IRQ_HEIR_PASSED 138

/* VALID_THP(pid, at_exit_hold): the thread id (1-based) of process pid's
 * valid_thp, the thread its exits hand the process to, 0 when it has none, or
 * minus ESRCH for no such process. With at_exit_hold set, the id valid_thp had
 * as the last STALL_EXIT_FLAG hold ended, before that exit's hand-over, or
 * minus ENOENT when none of pid's ended since that site was armed. With
 * at_exit_hold INJECT_VALID_THP_CREATE_HELD, the id valid_thp had once the last
 * exit hand-over that ended during a STALL_THREAD_CREATE hold of pid was done,
 * or minus ENOENT when none did since that site was armed.
 */
#define INJECT_OP_VALID_THP 139
#define INJECT_VALID_THP_CREATE_HELD 2

/* STALL_IRQ_MARK(pid, ms): the next interrupt delivery to an IST of pid that
 * finds it not waiting (interrupt_ist_claim), other than one that interrupted
 * the IST itself, holds its hart before it marks the interrupt pending, until
 * the IST is in its interrupt wait and has switched away, SITE_RELEASE, or ms
 * milliseconds: the window in which an IST on another hart enters its wait and
 * checks for a pending mark that is not there yet.
 * SITE_STATUS(INJECT_SITE_IRQ_MARK_WAITED) reports whether the hold ended on
 * that switch.
 */
#define INJECT_OP_STALL_IRQ_MARK 140

/* POISON_PROCESS(pid, 0): the next free of process pid's soul (its destroy)
 * fills the soul with the freed-heap poison byte (0x6d) and holds it, so it is
 * neither reused nor returned to the heap: a later read through a stale pointer
 * to the process loads poison, and a later write to it is found when the soul
 * is checked. One soul is held at a time; an arm checks and releases the one
 * held before. POISON_PROCESS(0, INJECT_POISON_STATUS): ret is 0 while no soul
 * is held, 1 when one is held, unwritten. POISON_PROCESS(0,
 * INJECT_POISON_RELEASE): the same answer, and the held soul goes back to its
 * pool. A held soul whose bytes changed crashes the kernel, naming the offset.
 */
#define INJECT_OP_POISON_PROCESS 130
#define INJECT_POISON_ARM 0
#define INJECT_POISON_STATUS 1
#define INJECT_POISON_RELEASE 2

/* STALL_REMOTE_PIN(pid, ms): the next connect attach by process pid to a remote
 * node spins for ms milliseconds once it has read the remote IPC service's
 * process and before it pins it, until SITE_RELEASE, ms, or the service process
 * is freed (POISON_PROCESS holds it). The kernel call is an RCU-sched read
 * section all that time, so a destroy of the service process waits for the hold
 * to end before it frees the soul. STALL_REMOTE_PIN(0, 0): ret is 0 when no
 * hold has ended since the arm, 1 when the service process read was still
 * allocated as the hold ended, and 2 when POISON_PROCESS had poisoned and held
 * it by then (freed in the window).
 */
#define INJECT_OP_STALL_REMOTE_PIN 131

/* FAIL_NEXT_CRED_ALLOC(pid): the next new credential a change made for process
 * pid needs (its own change, or the create of a child of it) fails once, as if
 * the credential pool could not grow. Credentials are allocated with no owning
 * process, which FAIL_NEXT_ALLOC passes over. ALLOC_STATUS reports whether it
 * was consumed.
 */
#define INJECT_OP_FAIL_NEXT_CRED_ALLOC 132

/* STALL_KEYDATA(pid, ms): the next msg_key_data VERIFY by process pid that
 * finds a wrong key holds before it charges the failure, so a test can re-mint
 * the secret in between. SITE_STATUS(INJECT_SITE_KEYDATA_RELEASED) reports
 * whether the last hold ended on SITE_RELEASE rather than its time.
 */
#define INJECT_OP_STALL_KEYDATA 181

/* STALL_ATTACH_PUBLISH(pid, ms): the next connect attach by process pid to a
 * global channel or a remote node that has its new connection's soul holds
 * before it takes the vector locks it publishes under, past the global channel
 * lookup or the read of the remote service, so a test can destroy the channel
 * in between.
 */
#define INJECT_OP_STALL_ATTACH_PUBLISH 180

/* SOUL_GROW_CHECK(kstat_soul_id, pid): the next ordinary object_alloc of that
 * pool charged to that process grows the pool first, as an empty pool does, and
 * records how many kspinlocks its hart held at the grow.
 * SOUL_GROW_CHECK(KSTAT_SOUL_COUNT, 0): ret is 0 while the armed grow has not
 * run, SOUL_GROW_FAILED when it found no memory, else 1 plus the number of
 * kspinlocks held there (1: none, so the heap work ran with interrupts on).
 */
#define INJECT_OP_SOUL_GROW_CHECK 133
#define SOUL_GROW_FAILED 255

/* FAIL_PTE_TABLE(pid, bad): the next call in that process's address space that
 * needs a page table finds none to be had: the table reserve taken before
 * as_slock fails, as if the allocator ran dry, and the call fails with ENOMEM
 * having changed nothing. With bad 0 the call is an UNMAP, or the SPLITMARK an
 * munmap makes before it, that must split a level-one past-end mark; with bad 1
 * it is a BAD that marks part of a 2 MiB region. ALLOC_STATUS reports whether
 * it was taken. pid 0 disarms it.
 */
#define INJECT_OP_FAIL_PTE_TABLE 146

/* Arming a stall site: one armer per site at a time. An arm takes the site's
 * arm word with a compare-and-swap before it writes any of the site's state
 * (its tid, pid and duration), and gives it back once that state is whole; an
 * arm of the site that finds the word taken changes nothing and fails with
 * EBUSY. Arms one after the other are fine: a later arm replaces an earlier one
 * that no hold has taken yet.
 *
 * STALL_ARM(pid, tid << 32 | site): thread tid (as pthread_t) of pid, arming
 * stall site site next, holds once it has taken that site's arm word and before
 * it writes anything, for up to INJECT_SPIN_MAX_MS or until
 * SITE_RELEASE(STALL_ARM). SITE_STATUS(STALL_ARM) reports whether it was taken.
 * Tests the rule above.
 */
#define INJECT_OP_STALL_ARM 134

/* STALL_NETCON_READY(pid, ms): the next send that a thread of process pid makes
 * for a virtual thread and hands to a waiting receiver spins for ms
 * milliseconds once it has readied the receiver, before it returns, so the
 * receiver can run and wait again meanwhile. SITE_STATUS reports whether it was
 * taken; SITE_RELEASE ends it. SITE_STATUS(INJECT_SITE_NETCON_PASSED) reports
 * whether the send then got past the point where it used to arm the receiver's
 * timeout.
 */
#define INJECT_OP_STALL_NETCON_READY 135

/* STALL_REMOTE_END(pid, ms): the next reply, error or channel destroy by a
 * thread of process pid that is about to end a virtual thread's send spins for
 * ms milliseconds first, so another path can end that send meanwhile.
 */
#define INJECT_OP_STALL_REMOTE_END 224

/* STALL_NOTIFY_CLAIM(pid, ms): the next notification delivered to a waiting
 * receiver of process pid is held with the receiver claimed, before it is taken
 * off its queue, until a wake is deferred to the claim, the site is released or
 * ms milliseconds pass. SITE_STATUS(INJECT_SITE_NOTIFY_CLAIM_WOKEN) reports
 * whether a deferred wake ended the hold.
 */
#define INJECT_OP_STALL_NOTIFY_CLAIM 225

/* STALL_SEEN_READY(pid, ms | until << 32): the next force_ready that reads a
 * thread of process pid as ready is held before it looks at the thread's flags,
 * until the thread has got as far as until names, the site is released or ms
 * milliseconds pass: INJECT_SEEN_READY_PARKED, waiting in a receive;
 * INJECT_SEEN_READY_COPY, waiting in a transfer whose copy has begun;
 * INJECT_SEEN_READY_NOW, no further; INJECT_SEEN_READY_DEAD, reaped. A thread
 * that did is then given MSG_FORCE_RDY, as a wake deferred to a claim taken on
 * it in that window would, except for a copy, whose claim is real.
 * SITE_STATUS(INJECT_SITE_SEEN_READY_DONE) reports whether the thread did.
 * EBUSY, with the site disarmed, while an earlier hold is still on.
 */
#define INJECT_OP_STALL_SEEN_READY 226
#define INJECT_SEEN_READY_PARKED 0U
#define INJECT_SEEN_READY_COPY 1U
#define INJECT_SEEN_READY_NOW 2U
#define INJECT_SEEN_READY_DEAD 3U

/* STALL_NOTIFY_STATUS(pid, ms): the next notification delivered to a waiting
 * receiver of process pid is held once the receiver is off its queue and no
 * longer claimed, before its status is stored and it is readied, until the site
 * is released or ms milliseconds pass.
 * SITE_STATUS(INJECT_SITE_NOTIFY_STATUS_RELEASED) reports whether a release
 * ended the hold.
 */
#define INJECT_OP_STALL_NOTIFY_STATUS 240

/* SS_WATCH(pid, tid): count the sporadic steps of one thread (its tid as a
 * pthread_t) from here on, and have the two stalls below act on it; tid 0
 * counts nothing. SS_STATS(which) reads a count.
 */
#define INJECT_OP_SS_WATCH 241
#define INJECT_OP_SS_STATS 242
#define INJECT_SS_REPLENISHED 0U /* replenishments made */
#define INJECT_SS_LATE_MS 1U     /* the latest of them after its due time */
#define INJECT_SS_CHARGES 2U     /* blocks and expiries looked at */
#define INJECT_SS_IDLE 3U        /* (the last) those of a hart with no thread */

/* STALL_SS_DROP(pid, ms): the next drop of the watched thread to its low
 * priority is held once it is decided and before the thread is brought to it,
 * until the thread's budget has been replenished, the site is released or ms
 * milliseconds pass. SITE_STATUS(INJECT_SITE_SS_DROP_DONE) reports whether it
 * was replenished.
 */
#define INJECT_OP_STALL_SS_DROP 243

/* STALL_SS_RESTORE(pid, ms): the next replenishment that gives the watched
 * thread its priority back, made on a hart that does not run it, is held before
 * the thread is brought to it, until a block or an expiry of the thread has
 * been looked at, the site is released or ms milliseconds pass.
 * SITE_STATUS(INJECT_SITE_SS_RESTORE_DONE) reports whether one was.
 */
#define INJECT_OP_STALL_SS_RESTORE 244

/* STALL_REPRIO_LOCK(pid, tid << 32 | ms): the next priority change of thread
 * tid (as pthread_t) of pid holds the changing hart for ms milliseconds between
 * its look at the queue the thread is on and the lock of that queue: a wakeup
 * or a steal meanwhile moves the thread to another one.
 */
#define INJECT_OP_STALL_REPRIO_LOCK 245

/* STALL_READY_LINK(pid, tid << 32 | ms): the next wakeup of thread tid (as
 * pthread_t) of pid that queues it for another hart holds the waking hart for
 * ms milliseconds once the thread reads READY and before it is on the queue,
 * with the lock of that queue held.
 */
#define INJECT_OP_STALL_READY_LINK 246

/* SWITCH_UNBLOCK(pid, tid): ends the next wait of thread tid (as pthread_t) of
 * pid in the window of STALL_SWITCH where its hart looks at the others for a
 * thread to steal, on that hart and with interrupts off, as an interrupt taken
 * there would (force_ready). With pid 0 ret is 0 if the last one armed was
 * taken, else EAGAIN.
 */
#define INJECT_OP_SWITCH_UNBLOCK 247

/* COPIER_HOLD_INFO(0, 0): the last STALL_COPIER hold, for a test to report when
 * its check fails, in one snapshot: INJECT_COPIER_HOLD_NONE if none was taken
 * since the arm, else the milliseconds it lasted (so far, while it is on) times
 * INJECT_COPIER_HOLD_HOWS plus how it ended: INJECT_COPIER_HOLD_ON (it is still
 * on), _CANCELLED (a destroy gave the held job up), _TIME_UP or _RELEASED.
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

/* STALL_LOAN_MATCH(pid, chid) holds an own-process lend after the server match
 * and before its raise, with interrupts enabled. SITE_RELEASE ends the hold,
 * bounded by INJECT_SPIN_MAX_MS.
 */
#define INJECT_OP_STALL_LOAN_MATCH 147

/* STALL_RUNMASK_MOVE(pid, ms): the next thread of process pid that moves itself
 * off its hart by changing its run mask holds that hart, once it is ready on
 * the new one, with the call not yet returned there. SITE_RELEASE ends the
 * hold.
 */
#define INJECT_OP_STALL_RUNMASK_MOVE 211

/* STALL_DEFERRED_FIRE(pid, tid << 32 | ms): the next past-deadline timeout of
 * thread tid (as pthread_t) of pid that block_release() or an IPC or join
 * transition captured holds that hart in timeout_deferred_fire() after it found
 * the timeout still armed and before it delivers the fire. The hold ends once
 * tid has left the wait the fire names and is blocked in a receive again
 * (judged only once DEFERRED_FIRE_RETURNED has said the first receive
 * returned), on SITE_RELEASE, or after ms milliseconds.
 * SITE_STATUS(INJECT_SITE_DEFERRED_FIRE_PAST) reports whether it ended on that
 * new receive and the fire has since been delivered.
 */
#define INJECT_OP_STALL_DEFERRED_FIRE 200

/* STALL_IMTO_PENDING(pid, tid << 32 | ms): the next send of thread tid (as
 * pthread_t) of pid that queues on a local channel holds its hart with the send
 * on the queue and the sender's WAIT_PENDING bit still set. The hold ends once
 * a receive that bounces this sender for its immediate REPLY timeout has found
 * the bit set and goes on to wait for it, on SITE_RELEASE, or after ms
 * milliseconds. SITE_STATUS(INJECT_SITE_IMTO_PENDING_SEEN) reports whether it
 * ended on that bounce.
 */
#define INJECT_OP_STALL_IMTO_PENDING 201

/* STALL_STOP_PARK(pid, tid << 32 | ms) and STALL_STOP_PARKED(...): the next
 * wake that parks thread tid (as pthread_t) of pid for a pending stop holds its
 * hart, interrupts off and its dispatch lock held, before (PARK) or after
 * (PARKED) it stores STATE_STOPPED. The hold ends once a continue is waiting
 * for this hart to finish the park, on SITE_RELEASE, or after ms milliseconds.
 * SITE_STATUS(INJECT_SITE_STOP_PARK_WAITED or _PARKED_WAITED) reports whether
 * it ended on that continue. Each arm also restarts STOP_PARK_READIES().
 */
#define INJECT_OP_STALL_STOP_PARK 202
#define INJECT_OP_STALL_STOP_PARKED 203

/* STOP_PARK_READIES(parked): how often the thread last named by STALL_STOP_PARK
 * (parked 0) or STALL_STOP_PARKED (1) was readied from STATE_STOPPED since that
 * arm, or -EINVAL for any other parked.
 */
#define INJECT_OP_STOP_PARK_READIES 204

/* DEBUG_PINS(pid, mode): FILL takes every pin process_pin() grants on pid, and
 * GIVE returns them; the process cannot be freed in between. One process at a
 * time: a second FILL gets EBUSY, and one that finds no pin to take EAGAIN.
 */
#define INJECT_OP_DEBUG_PINS 205
#define INJECT_PINS_FILL 0
#define INJECT_PINS_GIVE 1

/* DEFERRED_FIRE_RETURNED(): the receive named by the fire that
 * STALL_DEFERRED_FIRE holds has returned to its caller.
 */
#define INJECT_OP_DEFERRED_FIRE_RETURNED 206

/* STALL_THREAD_CONT(pid, tid << 32 | ms): the next continue of thread tid (as
 * pthread_t) of pid that finds the process not stopped holds its hart there,
 * thread_stop_slock held and the pending stop not yet taken off, until
 * SITE_RELEASE or after ms milliseconds.
 * SITE_STATUS(INJECT_SITE_THREAD_CONT_STOP) reports whether a stop request for
 * a thread of pid arrived while it held.
 */
#define INJECT_OP_STALL_THREAD_CONT 207

/* STALL_EVENT_COPIED(pid, ms): the next msg_deliver_event or msg_verify_event
 * by a thread of process pid holds once it has copied the caller's event,
 * before it looks up the rcvid, so a sibling can change or unmap the event
 * meanwhile. The hold ends with a flush of its hart's TLB.
 */
#define INJECT_OP_STALL_EVENT_COPIED 255

/* STALL_DETACH(pid, ms): the next connect detach by a thread of process pid
 * holds once it has claimed its slot and before it wakes the threads blocked on
 * the coid, so a sibling can attach meanwhile. STALL_DETACH_PREEMPT(pid, ms)
 * holds there too, and STALL_DETACH_WOKE(pid, ms) after the first thread woken;
 * both then leave a preemption pending, so the next checkpoint restarts the
 * call.
 */
#define INJECT_OP_STALL_DETACH 256
#define INJECT_OP_STALL_DETACH_PREEMPT 257
#define INJECT_OP_STALL_DETACH_WOKE 258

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
    STALL_REPRIO_LOCK,
    STALL_READY_LINK,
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
    INJECT_SITE_SS_RESTORE_DONE
};

#define INJECT_SPIN_MAX_MS 10000

/* Injected interrupts-off spins, for intrevent_flush()'s debug spin watchdog: a
 * flush that waits on a deliberately stalled hart is the injected condition,
 * not a kernel bug, so it must not crash() while the stall lasts. One word
 * keeps the snapshot coherent: the high half counts spins ever started, the low
 * half harts now inside one (a hung hart never leaves). The spinning hart's IPI
 * handler starts a spin with inject_spin_begin() and ends it with
 * inject_spin_end(). A waiter takes inject_stall_token() and later asks
 * inject_stall_overlapped(): true if a spin was active at the token or any spin
 * began or ended since, even one that finished while the waiter was itself held
 * up.
 */
extern atomic_ullong inject_spin_state;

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
