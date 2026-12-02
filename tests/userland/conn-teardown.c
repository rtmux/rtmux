/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * A connection's last detach racing its channel's destroy. Needs a
 * CONFIG_DEBUG_INJECT kernel (mode debug-inject) to hold the destroy in its
 * window.
 */

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/rtmux-core.h>

#include "test.h"

/* --conn-teardown-window: a connection whose client detaches while its channel
 * is being destroyed is freed.
 *
 * This process makes a CHF_DISCONNECT channel and attaches to it. A
 * CONFIG_DEBUG_INJECT kernel holds a second thread's ChannelDestroy once it has
 * taken the server connection out of chancons and seen it still linked, before
 * it clears the connection's channel (STALL_CHAN_DESTROY); this thread detaches
 * the coid inside the hold. The detach drops the last link and still sees the
 * channel, so it sends the disconnect notice and leaves the connection to the
 * destroy. A destroy that decided on the links it read before the hold then
 * cleared the channel and freed nothing, and the connection leaked:
 * soul.connect.used stayed one above where it began. The site's status is asked
 * through an inject helper started beforehand: a process spawned or reaped
 * while the hold spins would wait it out.
 * Return value: TC_EXIT_SKIP without two harts and fault injection, else 0.
 */
#define CONN_TEARDOWN_HOLD_MS "2000"
#define CONN_TEARDOWN_MAIN_MASK 1U    /* this thread's hart */
#define CONN_TEARDOWN_HELD_MASK 2U    /* the destroying thread's */

struct conn_teardown {
    int chid;
    int rc, err;
    atomic_int unpinned;
};

static void *conn_teardown_destroy(void *arg)
{
    struct conn_teardown *t = arg;

    if (test_pin_mask(CONN_TEARDOWN_HELD_MASK) != 0)
        atomic_store(&t->unpinned, 1);
    errno = 0;
    t->rc = channel_destroy(t->chid);
    t->err = errno;
    return NULL;
}

int conn_teardown_window(void)
{
    static const char *const used_key = "soul.connect.used";
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    struct conn_teardown t = {.chid = -1, .rc = -1};
    char pidarg[16], detail[192];
    pthread_t destroyer;
    long before = -1, attached = -1, after = -1;
    int coid = -1, held = 0, detach_rc = -1, detach_err = 0;
    bool have_destroyer = false, detached = false;

    if (sysconf(_SC_NPROCESSORS_ONLN) < 2 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    /* Started first, so its own connections are in the baseline. */
    if (inject_serve_start(&srv) != 0) {
        test_fail("conn teardown window fixture",
                  "the inject helper did not start");
        return 0;
    }
    if (test_pin_mask(CONN_TEARDOWN_MAIN_MASK) != 0) {
        test_fail("conn teardown window fixture",
                  "this thread could not be pinned");
        goto out;
    }
    if (kstats_quiet(-1, &used_key, &before, 1) != 0) {
        test_fail("conn teardown window fixture", "no kstats sample");
        goto out;
    }
    if (!test_chan_open(RTMUX_FLG_CHF_DISCONNECT, &t.chid, &coid)) {
        test_fail("conn teardown window fixture", strerror(errno));
        goto out;
    }
    (void) kstats_quiet(-1, &used_key, &attached, 1);
    if (inject_run("stall-chan-destroy", pidarg, CONN_TEARDOWN_HOLD_MS) != 0) {
        test_fail("conn teardown window fixture", "arm failed");
        goto out;
    }
    if (pthread_create(&destroyer, NULL, conn_teardown_destroy, &t) != 0) {
        test_fail("conn teardown window fixture", "pthread_create failed");
        goto out;
    }
    have_destroyer = true;

    /* Detach only once the destroy is seen held: a detach before it would leave
     * links zero for the destroy, which frees at once.
     */
    held = inject_serve_cmd(&srv, "site-wait chan-destroy") == 0;
    if (held) {
        errno = 0;
        detach_rc = __connect_detach((uint64_t) coid);
        detach_err = errno;
        detached = detach_rc == 0;
    }
    (void) inject_serve_cmd(&srv, "site-release chan-destroy");
    (void) pthread_join(destroyer, NULL);
    have_destroyer = false;
    if (t.rc == 0)
        t.chid = -1;
    if (!detached)
        detached = __connect_detach((uint64_t) coid) == 0;
    if (atomic_load(&t.unpinned)) {
        test_fail("conn teardown window fixture",
                  "the destroying thread could not be pinned");
        goto out;
    }
    /* The free may trail the calls' return: wait for the count to settle. */
    (void) kstats_wait(-1, used_key, before, 0, &after);
    snprintf(detail, sizeof detail,
             "%s %ld before, %ld attached, %ld after; hold taken %d, "
             "detach rc %d errno %d, destroy rc %d errno %d",
             used_key, before, attached, after, held, detach_rc, detach_err,
             t.rc, t.err);
    printf("  INFO  conn teardown window: %s\n", detail);
    if (!held) {
        test_fail("conn teardown window fixture",
                  "the channel destroy was not held");
        goto out;
    }
    check(detach_rc == 0 && t.rc == 0 && after == before,
          "a connection closed while its channel is destroyed is freed",
          detail);
out:
    if (have_destroyer) {
        (void) inject_serve_cmd(&srv, "site-release chan-destroy");
        (void) pthread_join(destroyer, NULL);
        if (t.rc == 0)
            t.chid = -1;
    }
    inject_serve_stop(&srv);
    (void) inject_run("stall-chan-destroy", "2147483647", "1"); /* disarm */
    if (!detached && coid != -1)
        (void) __connect_detach((uint64_t) coid);
    if (t.chid != -1)
        (void) channel_destroy(t.chid);
    (void) test_pin_mask(~0U);
    return 0;
}
