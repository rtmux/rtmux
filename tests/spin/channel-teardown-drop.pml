/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Who frees one server connection (connect_t): channel destroy, the last client
 * drop, and the server's own detach of its scoid.
 *
 * Source (kernel/ipc/channel.c, connect-core.c, connect.c):
 *
 *   D = _channel_destroy / ksys_channel_destroy, one chancons slot:
 *         [vec_slock] slot names cop -> vector_rem; [unlock]
 *         links == 0 -> free
 *         else cop->channel = NULL; FIX: fence, re-read links, 0 -> claim, free
 *       then rcu_sched_synchronize(); free chp.
 *   L = the last client drop, after the atomic links-- that reached 0:
 *       C = connect_client_drop (fd close, a send that did not block),
 *       R = connect_detach (the reply-side drop of the last blocked sender).
 *         FIX: fence; ch = cop->channel
 *         NULL        -> claim (FIX), free
 *         DISCONNECT  -> notice, process = 0, no free (the server's S frees)
 *         other       -> C: nothing (D or process exit reaps)
 *                        R: [vec_slock] vector_rem(scoid) [unlock]; free.
 *                           FIX: remove only while the slot still names cop,
 *                           and free only if this drop removed it.
 *   S = the server's ConnectDetach(scoid | SIDE_CHANNEL):
 *         [vec_slock] slot names cop and links == 0 -> vector_rem [unlock]
 *         then, past preemption checkpoints, free.
 *
 *   A = connect_reclaim_dead, in the next attach to the server of a channel
 *       with no notice (not with NOTICE):
 *         [vec_slock] slot names cop and links == 0 -> vector_rem [unlock]
 *         then rcu_sched_synchronize; FIX: claim, free. C leaves such a
 *         connection in the slot, and A (or D, or process exit) reaps it.
 *
 * free = connect_soul_free = rcu_sched_synchronize + object_free.
 * rcu_sched_synchronize waits for every hart inside a kernel call to reach a
 * checkpoint, so D's slot iteration, C's connobj_rcu section and R's drop
 * (each with no checkpoint inside) count as readers. S's tail does not: it
 * crosses KSYS_PREEMPT before its free. The claim (connect_reap_claim) is an
 * atomic exchange on cop->reaped; the loser does not free.
 *
 * Spin explores sequentially consistent interleavings only, so the fences are
 * not modelled here: tests/litmus/conn-teardown-sb.litmus checks that D's
 * store/fence/load and L's links--/fence/load cannot both read the old value.
 *
 * Properties, checked on every path:
 *   - no cop access after its free (TOUCH)
 *   - cop freed at most once
 *   - at the end cop was freed, is still published in chancons (process exit
 *     reaps it), or still has a client reference; otherwise it leaked
 *
 * Scenario macros:
 *   -DWITH_D  channel destroy        -DWITH_S  server detach of the scoid
 *   -DWITH_A  the reclaim of the next attach (not with NOTICE)
 *   -DWITH_C  last drop by connect_client_drop
 *   -DWITH_R  last drop by connect_detach (not with WITH_C: one last drop)
 *   -DNOTICE  the channel has RTMUX_FLG_CHF_DISCONNECT
 *   -DCLIENT_GONE  links starts 0 (the last drop already ran)
 *   -DFIX     the fix; -DNO_REREAD, -DNO_CLAIM, -DNO_SLOTOWN each remove one
 *             part of it, to show that part is needed; -DNO_SYNC makes A free
 *             without waiting for the last drop's read section
 */

#define NULLCH 0
#define CHP    1

#ifdef CLIENT_GONE
byte links = 0;
#else
byte links = 1;
#endif
byte channel = CHP;
bool slot = true;        /* chancons[scoid] names cop */
byte freed = 0;          /* object_free count of cop */
bool reaped = false;     /* cop->reaped */
bool rd_l = false, rd_d = false;  /* rcu-sched readers */
byte done = 0;

#if defined(FIX) && !defined(NO_REREAD)
#define REREAD 1
#endif
#if defined(FIX) && !defined(NO_CLAIM)
#define CLAIM 1
#endif
#if defined(FIX) && !defined(NO_SLOTOWN)
#define SLOTOWN 1
#endif

#define TOUCH assert(freed == 0)   /* cop dereference */

/* connect_soul_free: synchronize waits for every other reader, then frees. */
inline soul_free(me) {
    atomic { (me == 1 -> !rd_d : (me == 2 -> !rd_l : (!rd_l && !rd_d))) ->
        freed++ }
    assert(freed <= 1)
}

/* connect_reap_claim: true for exactly one caller. */
inline claim(won) {
#ifdef CLAIM
    atomic { TOUCH; won = !reaped; reaped = true }
#else
    won = true
#endif
}

#if defined(WITH_C) || defined(WITH_R)
active proctype last_drop() {
    byte ch;
    bool reap = false, won;
    rd_l = true;
    atomic { TOUCH; assert(links == 1); links = 0 }
    atomic { TOUCH; ch = channel }
    if
    :: ch == NULLCH ->
        claim(won);
        reap = won
#ifdef NOTICE
    :: ch == CHP -> TOUCH                 /* notice; process = 0 */
#else
    :: ch == CHP ->
#ifdef WITH_R
        atomic {
            TOUCH;
#ifdef SLOTOWN
            if :: slot -> slot = false; reap = true :: else -> skip fi
#else
            slot = false; reap = true
#endif
        }
#else
        skip
#endif
#endif
    fi;
    rd_l = false;
    if :: reap -> soul_free(1) :: else -> skip fi;
    done++
}
#endif

#ifdef WITH_D
active proctype destroyer() {
    bool hit = false, won;
    byte l;
    rd_d = true;
    atomic { if :: slot -> TOUCH; slot = false; hit = true :: else -> skip fi }
    if
    :: hit ->
        atomic { TOUCH; l = links }
        if
        :: l == 0 -> rd_d = false; soul_free(2)
        :: else ->
            atomic { TOUCH; channel = NULLCH }
#ifdef REREAD
            atomic { TOUCH; l = links }
            if
            :: l == 0 ->
                claim(won);
                rd_d = false;
                if :: won -> soul_free(2) :: else -> skip fi
            :: else -> rd_d = false
            fi
#else
            rd_d = false
#endif
        fi
    :: else -> rd_d = false
    fi;
    atomic { !rd_l -> skip }              /* rcu_sched_synchronize; free chp */
    done++
}
#endif

#ifdef WITH_S
active proctype srv_detach() {
    bool got = false;
    atomic {
        if
        :: slot && links == 0 -> TOUCH; slot = false; got = true
        :: else -> skip
        fi
    }
    /* KSYS_PREEMPT: no longer a reader */
    if :: got -> TOUCH; soul_free(3) :: else -> skip fi;
    done++
}
#endif

#ifdef WITH_A
active proctype reclaimer() {
    bool got = false, won;
    atomic {
        if
        :: slot && links == 0 -> TOUCH; slot = false; got = true
        :: else -> skip
        fi
    }
    if
    :: got ->
        /* the claim, then the free after a grace period (rcu_sched_defer) */
        claim(won);
        if
        :: won ->
#ifndef NO_SYNC
            atomic { (!rd_l && !rd_d) -> skip }
#endif
            atomic { TOUCH; freed++ };
            assert(freed <= 1)
        :: else -> skip
        fi
    :: else -> skip
    fi;
    done++
}
#endif

#if defined(WITH_C) || defined(WITH_R)
#define NL 1
#else
#define NL 0
#endif
#ifdef WITH_D
#define ND 1
#else
#define ND 0
#endif
#ifdef WITH_S
#define NS 1
#else
#define NS 0
#endif
#ifdef WITH_A
#define NA 1
#else
#define NA 0
#endif

init {
    (done == NL + ND + NS + NA);
    assert(freed == 1 || slot || links != 0);
}
