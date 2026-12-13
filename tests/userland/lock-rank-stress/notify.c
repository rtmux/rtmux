/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * notify.c - a notification delivered to a waiting receiver whose buffer is
 * unmapped, while its receive timeout is armed. The kernel fails the receive
 * with EFAULT, which stops the timeout under the timer lock; that lock ranks
 * below the channel lock the delivery takes, so a CONFIG_LOCK_DEBUG kernel
 * crashes if the two are nested. Both delivery paths are taken: a
 * msg_send_notification() to the receiver, and the disconnect notice of a
 * detach, which goes through notification_deliver(). The latter leaves the
 * copy to the receiver's special return today (its inline copy needs
 * INKERNEL_NOW), so only the former copies under the delivery.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl.h>
#include <devctl/proc.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/procfs.h>
#include <sys/rtmux-core.h>
#include <sys/states.h>

#define TIMEOUT_NS 5000000000ULL

struct faulting {
    int chid;
    void *hole;
    int rc, err;
};

static void *faulting_receiver(void *raw)
{
    struct faulting *f = raw;
    uint64_t ns = TIMEOUT_NS;

    /* Without an armed timeout the fault never takes the timer lock. */
    if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL, &ns,
                        NULL) == -1) {
        f->rc = 0;
        f->err = errno;
        return NULL;
    }
    f->rc = msg_receive(f->chid, f->hole, sizeof(struct _notification), NULL);
    f->err = errno;
    return NULL;
}

/* Only a parked receiver takes the paths under test. */
static bool receive_blocked(pthread_t tid)
{
    const struct timespec tick = {.tv_nsec = 10000000};
    bool found = false;
    char path[32];
    int fd;

    snprintf(path, sizeof path, "/proc/%d", (int) getpid());
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return false;
    for (int i = 0; i < 300 && !found; i++) {
        procfs_status st = {.tid = tid};

        if (devctl(fd, DEVCTL_PROC_TIDSTATUS, &st, sizeof st, NULL) != EOK ||
            st.tid != tid)
            break;
        found = st.state == STATE_RECEIVE;
        if (!found)
            (void) nanosleep(&tick, NULL);
    }
    (void) close(fd);
    return found;
}

/* 0, 1 if the case failed, or -1 if it also left its receiver behind. */
static int faulting_delivery(bool detach, void *hole)
{
    /* Static: a receiver left behind still uses its own. */
    static struct faulting cases[2];
    const char *by = detach ? "detach" : "send";
    /* Past the receive timeout, which ends a receive that is still queued. */
    uint64_t join_ns = 2 * TIMEOUT_NS;
    struct faulting *f = &cases[detach];
    int coid = -1, blocked, joined = EOK, ret = 1;
    pthread_t t;

    f->hole = hole;
    f->chid = channel_create(detach ? RTMUX_FLG_CHF_DISCONNECT : 0);
    if (f->chid != -1)
        coid = connect_attach(0, getpid(), f->chid, RTMUX_SIDE_CHANNEL, 0);
    if (coid == -1 || pthread_create(&t, NULL, faulting_receiver, f) != 0) {
        fprintf(stderr, "lock-rank-stress: fault from a %s: setup failed\n", by);
        if (coid != -1)
            (void) __connect_detach((uint64_t) coid);
        if (f->chid != -1)
            (void) channel_destroy(f->chid);
        return 1;
    }
    blocked = receive_blocked(t);
    if (detach)
        (void) __connect_detach((uint64_t) coid);
    else
        (void) msg_send_notification(coid, -1, _NOTIFICATION_CODE_MINAVAIL, 0);

    /* A receiver taken off the queue and never readied has no timeout left. */
    if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_JOIN, NULL, &join_ns,
                        NULL) == -1)
        joined = errno; /* a join without it may never end */
    if (joined == EOK)
        joined = pthread_join(t, NULL);
    if (joined != EOK) {
        /* The receiver may still run: it keeps the channel and its buffer. */
        fprintf(stderr, "lock-rank-stress: fault from a %s: join=%d\n", by,
                joined);
        return -1;
    }
    if (blocked && f->rc == -1 && f->err == EFAULT) {
        printf("lock-rank-stress: timed receive fault from a %s ok\n", by);
        ret = 0;
    } else {
        fprintf(stderr,
                "lock-rank-stress: fault from a %s: blocked=%d rc=%d errno=%d\n",
                by, blocked, f->rc, f->rc == -1 ? f->err : 0);
    }
    if (!detach)
        (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(f->chid);
    return ret;
}

int notify_fault_stress(void)
{
    size_t len = sizeof(struct _notification);
    void *hole = mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANON, NOFD, 0);
    int sent, detached;

    if (hole == MAP_FAILED) {
        fprintf(stderr, "lock-rank-stress: no unmapped buffer\n");
        return 1;
    }
    sent = faulting_delivery(false, hole);
    detached = faulting_delivery(true, hole);
    if (sent >= 0 && detached >= 0)
        (void) munmap(hole, len);
    return sent != 0 || detached != 0;
}
