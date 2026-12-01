/* Drive roottask's mapped-file cleaner protocol through its failures.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The handler and the request are roottask's (servers/roottask/mem/
 * vm-fd-cleaner.c); this file is the rest of the world: a zombie list, a
 * clock, a queue of notifications and one one-shot timer. A notification is
 * delivered only after a send queued it, and the timer only once it was armed
 * and its second has come; a delivery consumes it. Calls that arrive while a
 * pass is running are made from inside the pass (its scan or its window), the
 * order in which another pool thread could make them.
 *
 * After every step the fixture checks that each zombie left has a call coming
 * that reaches it in time (a queued notification, or the timer armed no later
 * than the zombie falls due), or that the cleaner counted it stranded. Once the
 * failures stop, one request must free everything that is due.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vm-fd-cleaner.h"

#define MAXZ 64
#define STICKY 300

static struct vm_fd_cleaner cl;
static time_t clock_now;
static time_t zdue[MAXZ];
static int zexcused[MAXZ]; /* on the list when the cleaner counted a strand */
static int nz;
static int queued;    /* notifications queued */
static int armed;     /* the timer is armed */
static time_t when;   /* for this second */
static int fail_send, fail_arm, fail_reserve, scan_again; /* failures left */
static int stuck; /* zombies at the head whose free keeps failing */
static int urgent; /* requests are made past the highwater mark */
static void (*in_window)(void);
static void (*in_scan)(void);
static void (*in_arm)(void); /* runs inside the next arm, before it returns */
static unsigned stranded_seen;
static int failures;
static const char *scenario;

#define CHECK(cond, what)                                                \
    do {                                                                 \
        if (!(cond)) {                                                   \
            printf("FAIL %s: %s (line %d)\n", scenario, what, __LINE__); \
            failures++;                                                  \
        }                                                                \
    } while (0)

static int f_send(void)
{
    if (fail_send) {
        fail_send--;
        return -1;
    }
    queued++;
    return 0;
}

static int f_arm(time_t t)
{
    if (in_arm) {
        void (*f)(void) = in_arm;
        int saved = fail_arm;

        in_arm = NULL;
        fail_arm = 0;
        f();
        fail_arm = saved;
    }
    if (fail_arm) {
        fail_arm--;
        return -1;
    }
    armed = 1;
    when = t;
    return 0;
}

static int f_reserve(void)
{
    if (fail_reserve) {
        fail_reserve--;
        return -1;
    }
    return 0;
}

static void f_reserve_done(void) {}

static unsigned f_scan(time_t *due)
{
    unsigned ret = 0;
    int j = 0;

    for (int i = 0; i < nz; i++) {
        if (i < stuck && zdue[i] <= clock_now)
            zdue[i] = clock_now; /* put back, to try again */
        else if (zdue[i] <= clock_now)
            continue; /* freed */
        if (!ret || zdue[i] < *due)
            *due = zdue[i];
        ret = VM_FD_SCAN_DUE;
        zexcused[j] = 0; /* this pass arms for it, or counts a strand */
        zdue[j++] = zdue[i];
    }
    nz = j;
    if (in_scan) {
        void (*f)(void) = in_scan;

        in_scan = NULL;
        f();
    }
    if (scan_again) {
        scan_again--;
        ret |= VM_FD_SCAN_AGAIN;
    }
    return ret;
}

static time_t f_now(void)
{
    return clock_now;
}

static void f_window(void)
{
    if (in_window) {
        void (*f)(void) = in_window;

        in_window = NULL;
        f();
    }
}

static const struct vm_fd_cleaner_ops ops = {
    .send = f_send,
    .arm = f_arm,
    .reserve = f_reserve,
    .reserve_done = f_reserve_done,
    .scan = f_scan,
    .now = f_now,
    .window = f_window,
};

/* A zombie joins the list, and its request is made (fdmem_done). */
static void add(time_t due)
{
    if (nz < MAXZ) {
        zexcused[nz] = 0;
        zdue[nz++] = due;
    }
    vm_fd_cleaner_request(&cl, &ops, urgent);
}

static void add_plain(void)
{
    add(clock_now);
}

static void add_sticky(void)
{
    add(clock_now + STICKY);
}

/* Deliver what is really there: a queued notification, else the timer if its
 * second has come.
 */
static int deliver_notification(void)
{
    if (!queued)
        return 0;
    queued--;
    vm_fd_cleaner_run(&cl, &ops);
    return 1;
}

static int deliver_timer(void)
{
    if (!armed || when > clock_now)
        return 0;
    armed = 0;
    vm_fd_cleaner_run(&cl, &ops);
    return 1;
}

static void deliver_any(void)
{
    if (!deliver_notification())
        (void) deliver_timer();
}

static int due_left(void)
{
    for (int i = 0; i < nz; i++)
        if (zdue[i] <= clock_now)
            return 1;
    return 0;
}

static int live_left(void)
{
    int n = 0;

    for (int i = 0; i < nz; i++)
        n += zdue[i] > clock_now;
    return n;
}

/* Excuse the zombies on the list from coverage when the cleaner has counted a
 * strand since the last look; the next pass that walks them takes the excuse
 * back.
 */
static void note_strands(void)
{
    if (cl.stranded == stranded_seen)
        return;
    stranded_seen = cl.stranded;
    for (int i = 0; i < nz; i++)
        zexcused[i] = 1;
}

/* Every zombie has a call coming in time, or was excused by a strand. */
static int covered(void)
{
    int have = 0;
    time_t first = 0;

    note_strands();
    if (queued)
        return 1;
    for (int i = 0; i < nz; i++) {
        if (zexcused[i])
            continue;
        if (!have || zdue[i] < first)
            first = zdue[i];
        have = 1;
    }
    if (!have)
        return 1;
    /* A future deadline must be armed for; due work an interval on at most. */
    return armed && when <= (first > clock_now ? first : clock_now + VM_FD_RETRY_INTERVAL);
}

/* Deliver everything there is without moving the clock. */
static void settle(void)
{
    for (int i = 0; i < 1000 && (queued || (armed && when <= clock_now)); i++) {
        deliver_any();
        CHECK(covered(), "a zombie has no call coming");
    }
    CHECK(!queued && !(armed && when <= clock_now), "deliveries do not end");
    CHECK(!(cl.state & VM_FD_RUNNING), "the cleaner is still held");
}

/* Let time pass, one second at a time, delivering what falls due. */
static void run_for(int secs)
{
    for (int s = 0; s < secs; s++) {
        settle();
        CHECK(covered(), "a zombie has no call coming");
        clock_now++;
    }
    settle();
}

static void reset(const char *name)
{
    memset(&cl, 0, sizeof cl);
    clock_now = 1000;
    nz = queued = armed = 0;
    when = 0;
    fail_send = fail_arm = fail_reserve = scan_again = stuck = urgent = 0;
    in_window = in_scan = in_arm = NULL;
    stranded_seen = 0;
    scenario = name;
}

/* The timer the pass armed fires before the pass lets the cleaner go. */
static void window_timer_fires(void)
{
    clock_now = when;
    CHECK(deliver_timer(), "the armed timer was not there to fire");
}

/* While a request's fallback arm is under way, the timer armed before runs a
 * pass, and a newer request queues a call of its own.
 */
static void arm_meets_newer_debt(void)
{
    CHECK(deliver_timer(), "the earlier timer was not there to fire");
    add_plain();
}

/* A queued notification is taken by another pool thread during the pass. */
static void window_notification(void)
{
    (void) deliver_notification();
}

static void window_add_then_notification(void)
{
    add_plain();
    (void) deliver_notification();
}

int main(void)
{
    reset("request then pass");
    add_plain();
    CHECK(queued == 1, "the request queued no call");
    settle();
    CHECK(!nz, "the zombie was not freed");

    reset("request folded after the walk");
    add_plain();
    in_window = add_plain;
    settle();
    CHECK(!nz, "the zombie added after the walk was left");
    CHECK(cl.handoffs == 1, "the pass did not send the request on");

    reset("fold after the walk, sticky deadline pending");
    add_sticky();
    settle();
    CHECK(armed && when == clock_now + STICKY, "the sticky deadline is not armed");
    add_plain(); /* a pass for it */
    in_window = add_plain;
    settle();
    CHECK(live_left() == 1 && !due_left(), "a plain zombie waits for the sticky deadline");

    reset("timer consumed before the release");
    add(clock_now + 2);
    settle();
    CHECK(armed && when == clock_now + 2, "the deadline is not armed");
    clock_now += 1;
    add_plain(); /* a pass that arms for +1 and is held in its window */
    in_window = window_timer_fires;
    settle();
    CHECK(cl.busy == 1, "the timer did not meet the running pass");
    CHECK(!nz, "the zombie of the consumed timer was left");

    reset("notification meets the running pass");
    add(clock_now + 1);
    settle();
    clock_now++;
    add_plain(); /* nothing owed: it sends */
    in_window = window_add_then_notification;
    CHECK(deliver_timer(), "the deadline timer was not armed");
    settle();
    CHECK(cl.busy == 1 && cl.handoffs == 1, "the queued call did not meet the pass");
    CHECK(!nz, "a request whose call met the running pass was lost");

    reset("send fails from idle");
    fail_send = 1;
    add_plain();
    CHECK(!queued && armed && when == clock_now + VM_FD_RETRY_INTERVAL,
          "a failed send did not fall back to the timer");
    add_plain(); /* folds into the owed timer call */
    CHECK(!queued, "a request sent past an owed call");
    run_for(2);
    CHECK(!nz, "the retry did not free the zombies");
    CHECK(cl.retries == 1 && !cl.stranded, "retry accounting");

    reset("send and arm fail from idle");
    fail_send = 1;
    fail_arm = 1;
    add_plain();
    CHECK(cl.stranded == 1 && !(cl.state & VM_FD_OWED), "not stranded");
    run_for(3);
    CHECK(nz == 1, "a stranded zombie was freed by an invented call");
    add_plain();
    settle();
    CHECK(!nz, "the next request did not recover the stranded zombie");

    reset("a failed fallback meets a newer debt");
    add(clock_now + 1);
    settle(); /* the timer is armed for it */
    clock_now++;
    fail_send = 1;
    fail_arm = 1;
    in_arm = arm_meets_newer_debt;
    add_plain();
    CHECK(!cl.stranded, "a debt that was not this request's was given back");
    CHECK((cl.state & VM_FD_OWED) && queued == 1, "the newer request's call is not owed");
    add_plain();
    CHECK(queued == 1, "a request sent past the newer owed call");
    settle();
    CHECK(!nz, "the zombies were not freed");

    reset("reserve fails");
    fail_reserve = 1;
    add_plain();
    settle();
    CHECK(nz == 1 && armed && (cl.state & VM_FD_OWED), "no retry owed after reserve");
    add_plain(); /* folds into the owed retry */
    CHECK(!queued, "a request sent past the owed retry");
    run_for(2);
    CHECK(!nz, "the reserve retry did not free the zombies");

    reset("reserve fails, retry fires inside the pass");
    fail_reserve = 1;
    add_plain();
    in_window = window_timer_fires;
    settle();
    CHECK(cl.busy == 1, "the retry timer did not meet the pass");
    CHECK(!nz, "a retry consumed inside the pass was lost");

    reset("reserve and arm fail");
    fail_reserve = 1;
    fail_arm = 1;
    add_plain();
    settle();
    CHECK(cl.stranded == 1 && nz == 1, "not stranded after reserve and arm");
    run_for(2);
    CHECK(nz == 1, "a stranded zombie was freed by an invented call");
    add_plain();
    settle();
    CHECK(!nz, "the next request did not recover");

    reset("deadline arm fails");
    fail_arm = 1;
    add_sticky();
    settle();
    CHECK(cl.stranded == 1 && !armed, "a failed deadline arm was not counted");
    clock_now += STICKY;
    settle();
    CHECK(nz == 1, "a zombie with no timer was freed by an invented call");
    add_plain();
    settle();
    CHECK(!nz, "the next request did not free the overdue zombie");

    reset("handoff send fails");
    add_plain();
    queued = 0; /* delivered by hand: */
    fail_send = 1;
    in_window = add_plain;
    vm_fd_cleaner_run(&cl, &ops);
    CHECK(cl.handoffs == 1 && armed && when == clock_now + VM_FD_RETRY_INTERVAL,
          "a failed handoff owed no retry");
    run_for(2);
    CHECK(!nz, "the handoff retry did not free the zombie");

    reset("handoff send and arm fail");
    add_plain();
    queued = 0;
    fail_send = 1;
    fail_arm = 1;
    in_window = add_plain;
    vm_fd_cleaner_run(&cl, &ops);
    CHECK(cl.stranded == 1 && nz == 1, "a failed handoff was not stranded");
    run_for(2);
    CHECK(nz == 1, "a stranded zombie was freed by an invented call");
    add_plain();
    settle();
    CHECK(!nz, "the next request did not recover the handoff");

    reset("a free that keeps failing");
    add_plain();
    stuck = 1; /* from the first walk on */
    settle();
    CHECK(nz == 1 && armed && when == clock_now + VM_FD_RETRY_INTERVAL,
          "a failed free is not retried an interval later");
    run_for(3);
    CHECK(cl.passes == 4, "a failed free is retried more than once an interval");
    stuck = 0;
    run_for(1);
    CHECK(!nz, "the free did not succeed once it could");

    reset("urgent request past an owed call");
    add_plain();
    CHECK(queued == 1 && (cl.state & VM_FD_OWED), "the first request owes no call");
    urgent = 1;
    add_plain();
    CHECK(queued == 2 && cl.resent == 1, "an urgent request did not send past the owed call");
    settle();
    CHECK(!nz, "the zombies were not freed");

    reset("urgent request meets the running pass");
    urgent = 1;
    add_plain();
    in_window = add_plain;
    CHECK(deliver_notification(), "the first request queued no call");
    CHECK(!cl.resent && cl.handoffs == 1, "an urgent request sent past a running pass");
    settle();
    CHECK(!nz, "the zombie added in the window was left");

    reset("walk stops early");
    scan_again = 1;
    add_plain();
    settle();
    CHECK(cl.handoffs == 1 && cl.passes == 2, "an unfinished walk was not continued");

    /* Random failures and interleavings; then the failures stop and one
     * request must free all that is due.
     */
    srand(1);
    for (int round = 0; round < 20000 && failures < 10; round++) {
        reset("random");
        for (int step = 0; step < 12; step++) {
            int r = rand() % 10;

            urgent = rand() % 4 == 0;
            fail_send = rand() % 4 == 0;
            fail_arm = rand() % 4 == 0;
            fail_reserve = rand() % 5 == 0;
            scan_again = rand() % 6 == 0;
            if (rand() % 3 == 0)
                in_window = rand() % 2 ? add_plain : window_add_then_notification;
            else if (queued && rand() % 3 == 0)
                in_window = window_notification;
            if (rand() % 4 == 0)
                in_scan = add_plain;
            if (r < 4)
                add_plain();
            else if (r < 5)
                add_sticky();
            else if (r < 6)
                add(clock_now + 1 + rand() % 3);
            else if (r < 8)
                deliver_any();
            else
                clock_now++;
            fail_send = fail_arm = fail_reserve = scan_again = urgent = 0;
            in_window = in_scan = NULL;
            CHECK(!(cl.state & VM_FD_RUNNING), "the cleaner is still held");
            CHECK(covered(), "a zombie has no call coming");
        }
        run_for(4);
        CHECK(covered(), "a zombie has no call coming");
        add_plain();
        clock_now += STICKY + 4;
        run_for(2);
        CHECK(!nz, "zombies outlived the failures");
    }

    if (failures) {
        printf("vm-fd-cleaner: %d failures\n", failures);
        return 1;
    }
    printf("vm-fd-cleaner: OK\n");
    return 0;
}
