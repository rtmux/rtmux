/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Capability-gated global channel conformance.
 *
 * A global channel resolves by chid alone, so before this gate any process
 * could connect to any registered global channel by naming its integer chid.
 * RTMUX_FLG_CHF_CAP_GATED closes that hole: the creator mints a gating cap over
 * the channel, and a connect is admitted only if the caller holds a live cap
 * naming the channel object. Public (required_cap == 0) channels stay open.
 */

#include <errno.h>
#include <devctl.h>
#include <devctl/proc.h>
#include <stddef.h>
#include <pthread.h>
#include <sys/poll.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <semaphore.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/_pthreadtypes.h>
#include <sys/iomsg.h>
#include <sys/memmsg.h>
#include <sys/mman.h>
#include <sys/procmsg.h>
#include <sys/procfs.h>
#include <sys/debug.h>
#include <sys/rtmux-core.h>
#include <sys/states.h>
#include <sys/syspage.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../../kernel/include/private/kstats.h"
#include "../../kernel/include/private/priv-calls.h"
#include "../../kernel/include/query.h"
#include "test.h"

/* Try to connect to a gated global channel from a fresh child that holds no
 * gating cap. Invoked as: syscall_testing --connect-gated <chid>. Exit 0 iff
 * the connect is refused with EPERM (the expected denial), nonzero otherwise.
 */
int capgate_child_connect(const char *chid_arg)
{
    int chid = (int) strtol(chid_arg, NULL, 0);
    int coid;

    errno = 0;
    coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
    if (coid == -1 && errno == EPERM)
        return EXIT_SUCCESS;
    if (coid != -1)
        (void) __connect_detach((uint64_t) coid);
    return EXIT_FAILURE;
}

static void test_debug_flag_status(void)
{
    char *argv[] = {"syscall_testing", "--debug-flags-child", NULL};
    char path[48];
    pid_t pid;
    int fd = -1, status;
    uint32_t flags;
    procfs_status info = {0};
    bool ok = true;

    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL)) {
        test_fail("debug flag fixture", "cannot spawn child");
        return;
    }
    snprintf(path, sizeof path, "/proc/%d/as", (int) pid);
    fd = open(path, O_RDWR);
    if (fd < 0) {
        test_fail("debug flag fixture", "cannot attach to child");
        goto out;
    }
    info.tid = 1;
    ok &= devctl(fd, DEVCTL_PROC_TIDSTATUS, &info, sizeof info, NULL) == EOK;
    ok &= (info.flags & _DEBUG_FLAG_RLC) != 0;
    flags = _DEBUG_FLAG_KLC;
    ok &= devctl(fd, DEVCTL_PROC_SET_FLAG, &flags, sizeof flags, NULL) == EOK;
    flags = _DEBUG_FLAG_RLC;
    ok &= devctl(fd, DEVCTL_PROC_CLEAR_FLAG, &flags, sizeof flags, NULL) == EOK;
    info.tid = 1;
    ok &= devctl(fd, DEVCTL_PROC_TIDSTATUS, &info, sizeof info, NULL) == EOK;
    ok &= (info.flags & _DEBUG_FLAG_MASK) == _DEBUG_FLAG_KLC;
    for (unsigned bit = 0; bit < 32; ++bit) {
        uint32_t flag = 1U << bit;
        if (flag & _DEBUG_FLAG_MASK)
            continue;
        flags = _DEBUG_FLAG_RLC | flag;
        ok &= devctl(fd, DEVCTL_PROC_SET_FLAG, &flags, sizeof flags, NULL) == EINVAL;
        flags = _DEBUG_FLAG_KLC | flag;
        ok &= devctl(fd, DEVCTL_PROC_CLEAR_FLAG, &flags, sizeof flags, NULL) == EINVAL;
    }
    info.tid = 1;
    ok &= devctl(fd, DEVCTL_PROC_TIDSTATUS, &info, sizeof info, NULL) == EOK;
    ok &= (info.flags & _DEBUG_FLAG_MASK) == _DEBUG_FLAG_KLC;
    flags = 0;
    ok &= devctl(fd, DEVCTL_PROC_SET_FLAG, &flags, sizeof flags, NULL) == EOK;
    ok &= devctl(fd, DEVCTL_PROC_CLEAR_FLAG, &flags, sizeof flags, NULL) == EOK;
    check(ok, "debug flags update and reject invalid bits without partial changes",
          "procfs flag return or status mismatch");
    {
        pthread_t tid = 1;
        bool blocked = false;
        bool frozen_ok = true;
        int freeze_rc = -1, thaw_rc = -1, status_rc = -1;
        int frozen_status_rc = -1, thawed_status_rc = -1;
        int frozen_state = -1;
        uint32_t frozen_flags = 0;
        char detail[160];

        for (unsigned i = 0; i < 500; ++i) {
            info.tid = tid;
            status_rc = devctl(fd, DEVCTL_PROC_TIDSTATUS, &info, sizeof info,
                               NULL);
            if (status_rc != EOK || info.tid != tid)
                break;
            if (info.state == STATE_NANOSLEEP) {
                blocked = true;
                break;
            }
            sleep_ms(10);
        }
        frozen_ok &= blocked;
        if (blocked) {
            freeze_rc = devctl(fd, DEVCTL_PROC_FREEZETHREAD, &tid, sizeof tid,
                               NULL);
            frozen_ok &= freeze_rc == EOK;
            info.tid = tid;
            frozen_status_rc = devctl(fd, DEVCTL_PROC_TIDSTATUS, &info,
                                      sizeof info, NULL);
            frozen_ok &= frozen_status_rc == EOK;
            frozen_state = info.state;
            frozen_flags = info.tid_flags;
            frozen_ok &= info.tid == tid && info.state == STATE_NANOSLEEP;
            frozen_ok &= (info.tid_flags & RTMUX_FLG_THR_FROZEN) != 0;
            thaw_rc = devctl(fd, DEVCTL_PROC_THAWTHREAD, &tid, sizeof tid,
                             NULL);
            frozen_ok &= thaw_rc == EOK;
            info.tid = tid;
            thawed_status_rc = devctl(fd, DEVCTL_PROC_TIDSTATUS, &info,
                                      sizeof info, NULL);
            frozen_ok &= thawed_status_rc == EOK;
            frozen_ok &= info.tid == tid && info.state == STATE_NANOSLEEP;
            frozen_ok &= (info.tid_flags & RTMUX_FLG_THR_FROZEN) == 0;
        }
        snprintf(detail, sizeof detail,
                 "status=%d freeze=%d/%d thaw=%d/%d state=%d/%d flags=%#x/%#x",
                 status_rc, freeze_rc, frozen_status_rc, thaw_rc,
                 thawed_status_rc, frozen_state, info.state, frozen_flags,
                 info.tid_flags);
        check(frozen_ok, "debug freeze and thaw update thread flags", detail);
    }
    flags = _DEBUG_FLAG_KLC;
    (void) devctl(fd, DEVCTL_PROC_CLEAR_FLAG, &flags, sizeof flags, NULL);
    flags = _DEBUG_FLAG_RLC;
    (void) devctl(fd, DEVCTL_PROC_SET_FLAG, &flags, sizeof flags, NULL);
out:
    if (fd >= 0)
        (void) close(fd);
    (void) kill(pid, SIGKILL);
    (void) waitpid(pid, &status, 0);
}

static void test_debug_flag_stale_thread(void)
{
    char *argv[] = {"syscall_testing", "--debug-stale-child", NULL};
    int input[2] = {-1, -1}, output[2] = {-1, -1};
    posix_spawn_file_actions_t actions;
    pid_t pid = -1;
    int fd = -1, status;
    pthread_t tid;
    uint32_t flags;
    procfs_status info = {0};
    char path[48], byte = 'X';
    bool ok = false;
    void (*old_sigpipe)(int) = signal(SIGPIPE, SIG_IGN);

    if (old_sigpipe == SIG_ERR)
        goto out;

    if (pipe(input) != 0 || pipe(output) != 0)
        goto out;
    if (posix_spawn_file_actions_init(&actions) != 0)
        goto out;
    if (posix_spawn_file_actions_adddup2(&actions, input[0], STDIN_FILENO) ||
        posix_spawn_file_actions_adddup2(&actions, output[1], STDOUT_FILENO) ||
        posix_spawn_file_actions_addclose(&actions, input[1]) ||
        posix_spawn_file_actions_addclose(&actions, output[0]) ||
        (input[0] > STDERR_FILENO &&
         posix_spawn_file_actions_addclose(&actions, input[0])) ||
        (output[1] > STDERR_FILENO &&
         posix_spawn_file_actions_addclose(&actions, output[1])) ||
        posix_spawn(&pid, "/bin/syscall_testing", &actions, NULL, argv, NULL)) {
        posix_spawn_file_actions_destroy(&actions);
        goto out;
    }
    posix_spawn_file_actions_destroy(&actions);
    (void) close(input[0]); input[0] = -1;
    (void) close(output[1]); output[1] = -1;
    if (!test_read_full(output[0], &tid, sizeof tid, 5000))
        goto out;
    snprintf(path, sizeof path, "/proc/%d/as", (int) pid);
    fd = open(path, O_RDWR);
    if (fd < 0 || devctl(fd, DEVCTL_PROC_CURTHREAD, &tid, sizeof tid, NULL) != EOK)
        goto out;
    if (write(input[1], &byte, 1) != 1 ||
        !test_read_full(output[0], &byte, 1, 5000) || byte != 'D')
        goto out;
    info.tid = tid;
    status = devctl(fd, DEVCTL_PROC_TIDSTATUS, &info, sizeof info, NULL);
    if (status != ESRCH && !(status == EOK && info.tid != tid))
        goto out;
    flags = _DEBUG_FLAG_KLC;
    ok = devctl(fd, DEVCTL_PROC_SET_FLAG, &flags, sizeof flags, NULL) == EOK;
    info.tid = 1;
    ok &= devctl(fd, DEVCTL_PROC_TIDSTATUS, &info, sizeof info, NULL) == EOK;
    ok &= (info.flags & _DEBUG_FLAG_KLC) != 0;
    ok &= devctl(fd, DEVCTL_PROC_CLEAR_FLAG, &flags, sizeof flags, NULL) == EOK;
    info.tid = 1;
    ok &= devctl(fd, DEVCTL_PROC_TIDSTATUS, &info, sizeof info, NULL) == EOK;
    ok &= (info.flags & _DEBUG_FLAG_KLC) == 0;
out:
    if (old_sigpipe != SIG_ERR)
        (void) signal(SIGPIPE, old_sigpipe);
    check(ok, "debug flag updates survive selected thread exit",
          "fixture or process-level flag update failed");
    if (fd >= 0) (void) close(fd);
    if (input[0] >= 0) (void) close(input[0]);
    if (input[1] >= 0) (void) close(input[1]);
    if (output[0] >= 0) (void) close(output[0]);
    if (output[1] >= 0) (void) close(output[1]);
    if (pid > 0) {
        (void) kill(pid, SIGKILL);
        (void) waitpid(pid, &status, 0);
    }
}

static long pool_count_stable(const char *key)
{
    long previous = -1;

    for (unsigned i = 0; i < 20; ++i) {
        long current = kstats_value(key);

        if (current >= 0 && current == previous)
            return current;
        previous = current;
        sleep_ms(5);
    }
    return -1;
}

/* Read all of /sys/kstats into buf as a string; -1 if it does not fit. */
static int kstats_read_all(char *buf, size_t size)
{
    int fd = open("/sys/kstats", O_RDONLY), n;

    if (fd < 0)
        return -1;
    n = kstats_read(fd, buf, size);
    (void) close(fd);
    return n < 0 || (size_t) n == size - 1 ? -1 : 0;
}

static long notification_used_count(void)
{
    static char buf[32768];

    return kstats_read_all(buf, sizeof buf) < 0 ? -1 : kstats_get(buf, "soul.notification.used");
}

static void test_notification_unknown_priority_bits(void)
{
    _Static_assert(RTMUX_NOTIFICATION_PRIORITY_ALL == 0x30ffU,
                   "update the notification priority flag test");
    int chid = channel_create(0), coid = -1;
    bool ok;

    if (chid != -1)
        coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
    if (coid == -1) {
        test_fail("notification priority fixture", "cannot create channel and connection");
        if (chid != -1)
            (void) channel_destroy(chid);
        return;
    }
    long before = notification_used_count();
    errno = 0;
    int rc = msg_send_notification(coid, 5 | RTMUX_NOTIFICATION_REPLACE | 0x100,
                                   42, 1);
    int err = errno;
    long after = notification_used_count();
    check(rc == -1 && err == EINVAL && before >= 0 && before == after,
          "notification send rejects mixed valid and undefined bits",
          "REPLACE with an undefined bit changed the result or object count");
    ok = msg_send_notification(coid, -1, 42, 2) == EOK;
    ok &= msg_send_notification(coid, 5 | RTMUX_NOTIFICATION_IF_UNIQUE,
                                42, 3) == EOK;
    ok &= msg_send_notification(coid, 5 | RTMUX_NOTIFICATION_REPLACE,
                                42, 4) == EOK;
    check(ok, "notification send accepts defined priority bits and sentinel",
          "a defined priority or sentinel was rejected");
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
}

static void *thread_attr_flag_worker(void *arg)
{
    (void) arg;
    return NULL;
}

static void test_thread_unknown_attr_flags(void)
{
    _Static_assert(PTHREAD_ATTR_FLAGS_ALL == 0x37,
                   "update the thread attribute flag test");
    pthread_attr_t attr;

    if (pthread_attr_init(&attr) != EOK) {
        test_fail("thread attribute flag fixture", "attribute initialization failed");
        return;
    }
    attr.flags = PTHREAD_CANCEL_DISABLE | 0x08;
    pthread_t tid;
    long before = pool_count_stable("soul.thread.used");
    int rc = pthread_create(&tid, &attr, thread_attr_flag_worker, NULL);
    if (rc == EOK)
        (void) pthread_join(tid, NULL);
    long after = pool_count_stable("soul.thread.used");
    check(rc == EINVAL && before >= 0 && before == after,
          "thread create rejects mixed attribute flags",
          "mixed flags changed the result or thread count");
    attr.flags = PTHREAD_CANCEL_DISABLE;
    rc = pthread_create(&tid, &attr, thread_attr_flag_worker, NULL);
    if (rc == EOK)
        (void) pthread_join(tid, NULL);
    check(rc == EOK, "thread create accepts defined attribute flags",
          "defined cancellation state was rejected");
    (void) pthread_attr_destroy(&attr);
}

static void test_channel_unknown_flags(void)
{
    _Static_assert(RTMUX_FLG_CHF_ALL == 0x0fffU,
                   "update the channel flag test when adding flags");
    errno = 0;
    int global = channel_create(RTMUX_FLG_CHF_GLOBAL | 0x1000U);
    int global_errno = errno;
    if (global != -1)
        (void) channel_destroy(global);
    check(global == -1 && global_errno == EINVAL,
          "channel_create rejects mixed valid and undefined flags",
          "global channel was accepted with an undefined bit");
}

static void test_interrupt_wait_unknown_flags(void)
{
    _Static_assert(RTMUX_INTR_WAIT_FLAGS_ALL == 3,
                   "update the interrupt wait flag test when adding flags");
    /* Past the flags the non-NULL timeout returns ENOTSUP, not a block. */
    uint64_t timeout = 1;

    errno = 0;
    int rc = interrupt_wait(RTMUX_INTR_WAIT_FLAGS_UNMASK | 0x04, &timeout);
    check(rc == -1 && errno == EINVAL,
          "interrupt_wait rejects mixed valid and undefined flags",
          "unmask request with an undefined bit was accepted");
}

/* Sample without sleeping, so only the timers under test move the count. */
static long timer_count_stable(void)
{
    long previous = -1;

    for (unsigned i = 0; i < 20; ++i) {
        long current = kstats_value("soul.timer.used");

        if (current >= 0 && current == previous)
            return current;
        previous = current;
    }
    return -1;
}

static void test_timer_unknown_flags(void)
{
    _Static_assert(RTMUX_TIMER_INFO_FLAGS_ALL == 3,
                   "update the timer info flag test when adding flags");
    _Static_assert(RTMUX_TIMEOUT_USER_STATES == 0x3fc70U,
                   "update the timeout flag test when adding states");
    struct sigevent ev = {0};
    struct _itimer value = {0};
    uint64_t ns = 1;
    int tid;

    SIGEV_NONE_INIT(&ev);
    tid = __timer_create(CLOCK_MONOTONIC, &ev);
    if (tid < 0) {
        test_fail("timer flag fixture", strerror(errno));
        return;
    }
    errno = 0;
    int rc = __timer_settime((timer_t) tid, TIMER_ABSTIME | 1, &value, NULL);
    check(rc == -1 && errno == EINVAL, "timer_settime rejects mixed flags",
          "undefined bit was accepted with TIMER_ABSTIME");
    errno = 0;
    rc = __timer_info(0, (timer_t) tid, RTMUX_TIMER_SEARCH | 4, NULL);
    check(rc == -1 && errno == EINVAL, "timer_info rejects mixed flags",
          "undefined bit was accepted with SEARCH");
    errno = 0;
    rc = __timer_timeout(CLOCK_MONOTONIC,
                         TIMER_ABSTIME | RTMUX_TIMEOUT_RECEIVE | 1,
                         NULL, &ns, NULL);
    int timeout_errno = errno;
    (void) __timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
    check(rc == -1 && timeout_errno == EINVAL, "timer_timeout rejects mixed flags",
          "undefined bit was accepted with a timeout state");
    check(__timer_settime((timer_t) tid, TIMER_ABSTIME, &value, NULL) == 0,
          "timer_settime accepts defined flags", "TIMER_ABSTIME was rejected");
    check(__timer_info(0, (timer_t) tid, RTMUX_TIMER_RESET_OVERRUNS, NULL) >= 0,
          "timer_info accepts defined flags", "RESET_OVERRUNS was rejected");
    rc = __timer_timeout(CLOCK_MONOTONIC, TIMER_ABSTIME | RTMUX_TIMEOUT_RECEIVE,
                         NULL, &ns, NULL);
    (void) __timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
    check(rc >= 0, "timer_timeout accepts defined flags",
          "TIMER_ABSTIME with RECEIVE was rejected");
    /* NANOSLEEP blocks in __timer_timeout itself; the nanosleep suite covers
     * that defined state separately. */
    static const unsigned states[] = {
        RTMUX_TIMEOUT_SEND, RTMUX_TIMEOUT_RECEIVE, RTMUX_TIMEOUT_REPLY,
        RTMUX_TIMEOUT_SIGSUSPEND, RTMUX_TIMEOUT_SIGWAITINFO,
        RTMUX_TIMEOUT_MUTEX, RTMUX_TIMEOUT_CONDVAR, RTMUX_TIMEOUT_JOIN,
        RTMUX_TIMEOUT_INTR, RTMUX_TIMEOUT_SEM,
    };
    bool states_ok = true;
    uint64_t future_ns = 10000000000ULL;
    for (unsigned i = 0; i < sizeof states / sizeof states[0]; ++i) {
        int previous;

        rc = __timer_timeout(CLOCK_MONOTONIC, (int) states[i], NULL,
                             &future_ns, NULL);
        previous = __timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
        if (rc < 0 || previous < 0 ||
            ((unsigned) previous & RTMUX_FLG_TIMEOUT_MASK) != states[i]) {
            states_ok = false;
            break;
        }
    }
    check(states_ok, "timer_timeout preserves defined wait states",
          "a defined state was rejected or not installed");
    rc = __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL,
                         &future_ns, NULL);
    errno = 0;
    int rejected = __timer_timeout(CLOCK_MONOTONIC, 1, NULL, &future_ns, NULL);
    int rejected_errno = errno;
    int previous = __timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
    check(rc >= 0 && rejected == -1 && rejected_errno == EINVAL &&
              previous >= 0 &&
              ((unsigned) previous & RTMUX_FLG_TIMEOUT_MASK) == RTMUX_TIMEOUT_REPLY,
          "timer_timeout rejects without changing prior state",
          "invalid flags replaced the existing timeout state");
    check(__timer_destroy((timer_t) tid) == 0, "timer flag fixture cleanup",
          "could not destroy timer");
}

static void test_timeout_unknown_notify_bits(void)
{
    _Static_assert((SIGEV_TYPE_MASK | SIGEV_FLAG_CRITICAL) == 0x1ff,
                   "update the timeout notify-bit test");
    uint64_t ns = 10000000000ULL;
    struct sigevent ev = {0};
    long before, after;
    char detail[96] = "";
    bool ok = true;
    int rc, previous;

    ev.sigev_notify = SIGEV_UNBLOCK;
    (void) __timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
    before = timer_count_stable();
    rc = __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_REPLY, NULL, &ns, NULL);
    for (unsigned bit = 0; bit < 32; bit++) {
        unsigned flag = 1u << bit;
        int err;

        if (flag & (SIGEV_TYPE_MASK | SIGEV_FLAG_CRITICAL))
            continue;
        ev.sigev_notify = (int) (SIGEV_UNBLOCK | flag);
        errno = 0;
        int rejected = __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE,
                                       &ev, &ns, NULL);
        err = errno;
        if (rejected != -1 || err != EINVAL) {
            if (ok)
                snprintf(detail, sizeof detail, "bit %u rc=%d errno=%d", bit,
                         rejected, err);
            ok = false;
        }
    }
    previous = __timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
    after = timer_count_stable();
    check(rc >= 0 && ok && before >= 0 && before == after && previous >= 0 &&
              ((unsigned) previous & RTMUX_FLG_TIMEOUT_MASK) == RTMUX_TIMEOUT_REPLY,
          "timer timeout rejects undefined event notify bits", detail);
    ev.sigev_notify = SIGEV_UNBLOCK | 0x200;
    before = timer_count_stable();
    errno = 0;
    rc = __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_INTR, &ev, &ns, NULL);
    int err = errno;
    after = timer_count_stable();
    (void) __timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
    snprintf(detail, sizeof detail, "rc=%d errno=%d timers=%ld/%ld", rc, err,
             before, after);
    check(rc == -1 && err == EINVAL && before >= 0 && before == after,
          "invalid timeout event does not allocate a timer", detail);
    ev.sigev_notify = SIGEV_UNBLOCK | SIGEV_FLAG_CRITICAL;
    rc = __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, &ev, &ns, NULL);
    previous = __timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
    check(rc >= 0 && previous >= 0 &&
              ((unsigned) previous & RTMUX_FLG_TIMEOUT_MASK) == RTMUX_TIMEOUT_RECEIVE,
          "timer timeout accepts defined event notify bits", "expected success");
}

static void test_capgate_flag_requires_global(void)
{
    int rc;

    errno = 0;
    rc = channel_create(RTMUX_FLG_CHF_CAP_GATED);
    check(rc == -1 && errno == EINVAL,
          "cap-gate flag without global is rejected",
          "RTMUX_FLG_CHF_CAP_GATED only applies to a global channel");
}

static void test_readiov_unknown_flags(void)
{
    _Static_assert(RTMUX_READIOV_FLAGS_ALL == 3,
                   "update the readiov flag test when adding flags");
    /* The invalid receive ID makes a call past the flags fail ESRCH. */
    struct iovec part = {0};

    errno = 0;
    int rc = msg_readiov(-1, &part, 1, 0, RTMUX_READIOV_REPLY | 4, NULL);
    check(rc == -1 && errno == EINVAL,
          "msg_readiov rejects mixed valid and undefined flags",
          "undefined bit was accepted with REPLY");
    struct _iov_cursor cursor = {0};
    errno = 0;
    rc = msg_readiov(-1, &part, 1, 0, RTMUX_READIOV_REPLY, &cursor);
    check(rc == -1 && errno == ESRCH, "msg_readiov accepts defined flags",
          "REPLY and CURSOR did not reach the receive-ID lookup");
}

static void test_keydata_unknown_op(void)
{
    _Static_assert(RTMUX_KEYDATA_VERIFY == 0 && RTMUX_KEYDATA_CALCULATE == 1,
                   "update the keydata op test when adding operations");
    static const int invalid_ops[] = {
        -1, -2, -100, 2, 3, 4, 100, 0x7fffffff, (int) 0x80000000,
    };
    uint32_t out = 0xdeadbeef;
    char detail[80] = "";
    bool ok = true;

    for (size_t i = 0; i < sizeof(invalid_ops) / sizeof(invalid_ops[0]); ++i) {
        int op = invalid_ops[i];
        out = 0xdeadbeef;
        errno = 0;
        int rc = msg_key_data(-1, op, 0, &out, NULL, 0);
        int err = errno;

        if (rc != -1 || err != EINVAL || out != 0xdeadbeef) {
            snprintf(detail, sizeof detail, "op %d: rc=%d errno=%d out=0x%x",
                     op, rc, err, (unsigned) out);
            ok = false;
            break;
        }

        /* Early EINVAL must occur before probe/slice init on output pointer. */
        int raw_rc = msg_key_data_r(-1, op, 0, NULL, NULL, 0);
        if (raw_rc != -EINVAL) {
            snprintf(detail, sizeof detail, "op %d with NULL out: raw_rc=%d",
                     op, raw_rc);
            ok = false;
            break;
        }
    }
    check(ok, "msg_key_data rejects each invalid operation selector", detail);

    /* Positive controls */
    out = 0xdeadbeef;
    errno = 0;
    int rc = msg_key_data(-1, RTMUX_KEYDATA_VERIFY, 0, &out, NULL, 0);
    check(rc == -1 && errno == ESRCH,
          "msg_key_data VERIFY reaches connection lookup",
          "VERIFY did not reach receive-ID lookup");

    /* CALCULATE without IPC cap returns EPERM, not EINVAL */
    out = 0xdeadbeef;
    errno = 0;
    rc = msg_key_data(-1, RTMUX_KEYDATA_CALCULATE, 0, &out, NULL, 0);
    check(rc == -1 && errno == EPERM,
          "msg_key_data CALCULATE without cap returns EPERM",
          "CALCULATE did not reach cap gate");

    /* Confirm NULL output with valid VERIFY fails with EFAULT, unlike invalid
     * op */
    int fault_rc = msg_key_data_r(-1, RTMUX_KEYDATA_VERIFY, 0, NULL, NULL, 0);
    check(fault_rc == -EFAULT,
          "msg_key_data VERIFY with NULL output returns EFAULT",
          "slice init failure was not reported");
}

/* The only way a process in the guest comes to hold RTMUX_PRIV_CAP_IPC is the
 * debug fault-injection grant (/bin/inject grant-cap PID ipc, as remote-ipc
 * does): a started process has priv_caps 0 and the manifest hands this cap to
 * no test fixture. The grant is process-wide and permanent, so the cap holder
 * runs in a child of its own and the rest of this suite stays cap-less. The
 * client's send outlasts every step, a held VERIFY and its helpers included,
 * and still ends within CAP_CHILD_REAP_MS.
 */
#define KEYDATA_WAIT_NS 20000000000ULL
#define CAP_CHILD_REAP_MS 30000
#define CAP_CHILD_KILL_REAP_MS 5000

struct keydata_fx {
    int coid;
    int send_rc;
    int send_errno;
    char req[24];
};

/* The send is bounded so a child that never replies cannot leave pthread_join
 * hanging.
 */
static void *keydata_client(void *arg)
{
    struct keydata_fx *fx = arg;
    uint64_t ns = KEYDATA_WAIT_NS;

    (void) __timer_timeout(CLOCK_MONOTONIC,
                           RTMUX_TIMEOUT_SEND | RTMUX_TIMEOUT_REPLY, NULL, &ns,
                           NULL);
    fx->send_rc = msg_send(fx->coid, fx->req, sizeof fx->req, 0, 0);
    fx->send_errno = fx->send_rc == -1 ? errno : 0;
    return NULL;
}

/* msg_key_data over the original message every time: a key only verifies
 * against the bytes it was minted over, so one stray iov would turn each
 * "preserved" probe below into a trivial mismatch.
 */
static int keydata_call(int rcvid,
                        int op,
                        uint32_t key,
                        uint32_t *out,
                        const void *msg,
                        size_t len)
{
    iov_t iov;

    SETIOV(&iov, (void *) msg, len);
    return msg_key_data_r(rcvid, op, key, out, &iov, 1);
}

static int keydata_child_fail(const char *what, int a, unsigned b)
{
    printf("keydata cap child: %s (%d/%#x)\n", what, a, b);
    return EXIT_FAILURE;
}

/* What a wrong key differs from the minted one by. */
#define KEYDATA_WRONG_BITS 0x5a5a5a5au

/* VERIFY a wrong key one time short of the budget of the secret that minted
 * key.
 *
 * Returns EXIT_SUCCESS, or EXIT_FAILURE after printing the failing call.
 */
static int keydata_spend_budget(int rcvid,
                                uint32_t key,
                                const void *msg,
                                size_t len)
{
    for (int i = 0; i < KEYDATA_MAX_FAILS - 1; i++) {
        uint32_t out = 0;
        int rc = keydata_call(rcvid, RTMUX_KEYDATA_VERIFY,
                              key ^ KEYDATA_WRONG_BITS, &out, msg, len);

        if (rc != EOK || out == 0)
            return keydata_child_fail("wrong key accepted", rc, out);
    }
    return EXIT_SUCCESS;
}

/* Arguments and result of the held VERIFY. */
struct keydata_stale {
    int rcvid, rc;
    uint32_t key, out;
    const char *rx;
    size_t len;
};

/* The hart the held VERIFY spins on, away from the threads that release it. */
#define KEYDATA_HOLD_HART 2

static bool keydata_can_hold(void)
{
    return sysconf(_SC_NPROCESSORS_ONLN) > KEYDATA_HOLD_HART;
}

static void *keydata_stale_verify(void *arg)
{
    struct keydata_stale *v = arg;

    if (test_pin_mask(1u << KEYDATA_HOLD_HART) != 0) {
        v->rc = -errno;
        return NULL;
    }
    v->rc = keydata_call(v->rcvid, RTMUX_KEYDATA_VERIFY, v->key, &v->out, v->rx,
                         v->len);
    return NULL;
}

/* A VERIFY with a wrong key is held (STALL_KEYDATA) after it compared against
 * one secret; the secret is re-minted; the VERIFY goes on. The new secret must
 * still survive one wrong key short of its budget.
 *
 * Returns EXIT_SUCCESS, also when there are too few harts for the hold (the
 * parent reports that as a skip), or EXIT_FAILURE after printing the failing
 * step.
 */
static int keydata_stale_charge(int rcvid,
                                const char *pidarg,
                                char *rx,
                                size_t len)
{
    struct keydata_stale v;
    struct stall_watch w;
    uint32_t k = 0, out = 0;
    pthread_t th;
    int rc, entered, released;

    if (!keydata_can_hold())
        return EXIT_SUCCESS;
    if (test_pin_mask(1u) != 0)
        return keydata_child_fail("pin away from the hold", errno, 0);
    rc = keydata_call(rcvid, RTMUX_KEYDATA_CALCULATE, 0, &k, rx, len);
    if (rc != EOK)
        return keydata_child_fail("CALCULATE before the held VERIFY", rc, 0);
    if (inject_run("stall-keydata", pidarg, "10000") != 0)
        return keydata_child_fail("arm of the VERIFY hold", 0, 0);
    /* Watched with a spin: the hold may be on the hart that expires timers. */
    if (stall_watch_start_spin(&w, "keydata") != 0)
        return keydata_child_fail("watcher", 0, 0);
    v = (struct keydata_stale) {
        .rcvid = rcvid, .key = k ^ KEYDATA_WRONG_BITS, .rx = rx, .len = len};
    if (pthread_create(&th, NULL, keydata_stale_verify, &v) != 0) {
        stall_watch_finish(&w);
        return keydata_child_fail("verifier thread", 0, 0);
    }
    entered = stall_watch_go(&w) == 0 && stall_watch_entered(&w);
    rc = keydata_call(rcvid, RTMUX_KEYDATA_CALCULATE, 0, &k, rx, len);
    stall_watch_finish(&w);
    (void) pthread_join(th, NULL);
    /* The release after the re-mint ended the hold, not its time. */
    released = inject_run("site-status", "keydata-released", NULL) == 0;
    if (!entered || !released || rc != EOK || v.rc != EOK || v.out == 0) {
        printf(
            "keydata cap child: held VERIFY (entered %d, released %d, "
            "re-mint %d, VERIFY %d/%#x)\n",
            entered, released, rc, v.rc, (unsigned) v.out);
        return EXIT_FAILURE;
    }
    if (keydata_spend_budget(rcvid, k, rx, len) != EXIT_SUCCESS)
        return EXIT_FAILURE;
    rc = keydata_call(rcvid, RTMUX_KEYDATA_VERIFY, k, &out, rx, len);
    if (rc != EOK || out != 0)
        return keydata_child_fail("a stale failure spent the new budget", rc,
                                  out);
    return EXIT_SUCCESS;
}

/* Child fixture for test_keydata_cap_holder. Returns EXIT_SUCCESS, TC_EXIT_SKIP
 * when fault injection is unavailable, or EXIT_FAILURE after printing the first
 * failing step. The first failure ends the run: later checks depend on the key
 * and the connection set up before them.
 */
int capgate_child_keydata(void)
{
    static const int invalid_ops[] = {
        -1, 2, 3, 100, 0x7fffffff, (int) 0x80000000,
    };
    struct keydata_fx fx;
    char rx[sizeof fx.req], pidarg[16];
    uint32_t k1 = 0, out = 0;
    pthread_t th;
    bool started = false;
    int chid = -1, rcvid = -1, rc, ret = EXIT_FAILURE;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    rc = inject_run("grant-cap", pidarg, "ipc");
    if (rc != 0)
        return keydata_child_fail("cap grant refused", rc, 0);

    memset(&fx, 0, sizeof fx);
    fx.coid = -1;
    fx.send_rc = -1;
    memcpy(fx.req, "keydata-original-message", sizeof fx.req);
    if ((chid = channel_create(0)) == -1 ||
        (fx.coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0)) ==
            -1) {
        ret = keydata_child_fail("channel setup", errno, 0);
        goto out;
    }
    rc = pthread_create(&th, NULL, keydata_client, &fx);
    if (rc != 0) {
        ret = keydata_child_fail("client thread", rc, 0);
        goto out;
    }
    started = true;
    test_receive_within(KEYDATA_WAIT_NS);
    if ((rcvid = msg_receive(chid, rx, sizeof rx, NULL)) <= 0) {
        ret = keydata_child_fail("receive", errno, 0);
        rcvid = -1;
        goto out;
    }

    /* Mint a key over the message: the cap holder reaches CALCULATE. */
    rc = keydata_call(rcvid, RTMUX_KEYDATA_CALCULATE, 0, &k1, rx, sizeof rx);
    if (rc != EOK) {
        ret = keydata_child_fail("CALCULATE with the cap", rc, 0);
        goto out;
    }
    out = ~0u;
    rc = keydata_call(rcvid, RTMUX_KEYDATA_VERIFY, k1, &out, rx, sizeof rx);
    if (rc != EOK || out != 0) {
        ret = keydata_child_fail("VERIFY of the minted key", rc, out);
        goto out;
    }

    /* Spend all but one of the wrong-key budget. */
    if (keydata_spend_budget(rcvid, k1, rx, sizeof rx) != EXIT_SUCCESS)
        goto out;

    /* Undefined operations must be refused before anything is touched. If one
     * were treated as CALCULATE, this caller would get EOK with a fresh key
     * written to out, the secret replaced (so k1 stops verifying) and the
     * failure count zeroed.
     */
    for (size_t i = 0; i < sizeof invalid_ops / sizeof invalid_ops[0]; i++) {
        out = 0xbeefcafe;
        rc = keydata_call(rcvid, invalid_ops[i], k1, &out, rx, sizeof rx);
        if (rc != -EINVAL || out != 0xbeefcafe) {
            ret = keydata_child_fail("invalid op accepted or output written",
                                     invalid_ops[i], out);
            goto out;
        }
    }
    out = ~0u;
    rc = keydata_call(rcvid, RTMUX_KEYDATA_VERIFY, k1, &out, rx, sizeof rx);
    if (rc != EOK || out != 0) {
        ret = keydata_child_fail("minted key lost after invalid ops", rc, out);
        goto out;
    }

    /* The budget is still one short of retiring the secret: one more wrong key
     * retires it, so k1 stops verifying.
     */
    out = 0;
    rc = keydata_call(rcvid, RTMUX_KEYDATA_VERIFY, k1 ^ KEYDATA_WRONG_BITS,
                      &out, rx, sizeof rx);
    if (rc != EOK || out == 0) {
        ret = keydata_child_fail("last wrong key accepted", rc, out);
        goto out;
    }
    out = 0;
    rc = keydata_call(rcvid, RTMUX_KEYDATA_VERIFY, k1, &out, rx, sizeof rx);
    if (rc != EOK || out == 0) {
        ret = keydata_child_fail("failure budget was reset by invalid ops", rc,
                                 out);
        goto out;
    }
    ret = keydata_stale_charge(rcvid, pidarg, rx, sizeof rx);

out:
    /* Release the client on every path; its bounded send covers the case
     * where no message was ever received.
     */
    if (rcvid != -1 && msg_error(rcvid, EOK) != EOK && ret == EXIT_SUCCESS)
        ret = keydata_child_fail("msg_error", errno, 0);
    if (started) {
        (void) pthread_join(th, NULL);
        if (ret == EXIT_SUCCESS && fx.send_rc != EOK)
            ret = keydata_child_fail("client send", fx.send_rc,
                                     (unsigned) fx.send_errno);
    }
    if (fx.coid != -1)
        (void) __connect_detach((uint64_t) fx.coid);
    if (chid != -1)
        (void) channel_destroy(chid);
    return ret;
}

/* Kill pid and reap it within CAP_CHILD_KILL_REAP_MS: 0 once reaped, -1 on
 * wait error, -2 if it was not reaped in time.
 */
static int cap_child_kill_reap(pid_t pid, int *status)
{
    (void) kill(pid, SIGKILL);
    for (int ms = 0; ms < CAP_CHILD_KILL_REAP_MS; ms += 10) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid)
            return 0;
        if (r == -1 && errno != EINTR)
            return -1;
        sleep_ms(10);
    }
    return -2;
}

/* Wait for pid for at most CAP_CHILD_REAP_MS, then kill it and make a bounded
 * attempt to reap it. Return 1 on normal reap, 0 on reap after timeout, -1 on
 * wait error, and -2 if the killed child could not be reaped within the bound.
 */
static int cap_child_reap(pid_t pid, int *status)
{
    for (int ms = 0; ms < CAP_CHILD_REAP_MS; ms += 10) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid)
            return 1;
        if (r == -1 && errno != EINTR)
            return -1;
        sleep_ms(10);
    }
    return cap_child_kill_reap(pid, status);
}

/* This private ABI mirrors the kernel's physical-memory size query. */
struct pa_sizes_test_args {
    uint64_t used, free_unreserved, reserved, total, largest_free_run;
    unsigned flags;
};
_Static_assert(offsetof(struct pa_sizes_test_args, largest_free_run) == 32 &&
               offsetof(struct pa_sizes_test_args, flags) == 40,
               "physical-size query ABI layout changed");

int capgate_child_pa_sizes(void)
{
    struct pa_sizes_test_args a, before;
    char pidarg[16];
    long rc;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    if (inject_run("grant-cap", pidarg, "pa") != 0)
        return 2;
    for (unsigned bit = 1; bit < sizeof(unsigned) * 8; ++bit) {
        for (unsigned mixed = 0; mixed < 2; ++mixed) {
            memset(&a, 0x5a, sizeof a);
            a.flags = (1u << bit) | mixed;
            before = a;
            rc = syscall_priv(__KSYS_PRIV_PA_GET_SIZES, &a);
            if (rc != -EINVAL || memcmp(&a, &before, sizeof a) != 0) {
                printf("pa sizes: bit %u mixed %u returned %ld or changed "
                       "output\n", bit, mixed, rc);
                return 3;
            }
        }
    }
    memset(&a, 0x5a, sizeof a);
    a.flags = 0;
    if (syscall_priv(__KSYS_PRIV_PA_GET_SIZES, &a) != 0 ||
        a.total == 0 || a.used > a.total || a.free_unreserved > a.total ||
        a.reserved > a.total || a.largest_free_run != 0)
        return 4;
    a.flags = 1;
    if (syscall_priv(__KSYS_PRIV_PA_GET_SIZES, &a) != 0 ||
        a.largest_free_run == 0 || a.largest_free_run > a.total ||
        a.largest_free_run % (uint64_t) getpagesize() != 0)
        return 5;
    return EXIT_SUCCESS;
}

static void test_pa_sizes_flags(void)
{
    char *argv[] = {"syscall_testing", "--pa-sizes-cap-child", NULL};
    pid_t pid;
    int status, result;

    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL)) {
        test_fail("pa sizes flags fixture", "child did not start");
        return;
    }
    result = cap_child_reap(pid, &status);
    if (result != 1) {
        test_fail("pa sizes flags fixture",
                  result == 0 ? "child timed out" :
                  result == -1 ? "waitpid failed" : "killed child not reaped");
        return;
    }
    if (!WIFEXITED(status)) {
        test_fail("pa sizes flags fixture", "child did not exit normally");
        return;
    }
    if (WEXITSTATUS(status) == TC_EXIT_SKIP) {
        test_skip("pa sizes flags", "fault injection unavailable");
        return;
    }
    switch (WEXITSTATUS(status)) {
    case EXIT_SUCCESS:
        check(true, "pa sizes flags", "");
        break;
    case 2:
        test_fail("pa sizes flags", "PA capability grant failed");
        break;
    case 3:
        test_fail("pa sizes flags", "invalid flags or unchanged output check");
        break;
    case 4:
        test_fail("pa sizes flags", "zero-option query failed");
        break;
    case 5:
        test_fail("pa sizes flags", "largest-run query failed");
        break;
    default:
        test_fail("pa sizes flags", "child returned unexpected status");
    }
}

/* PA_PQ_OP range ops, run by a child that fault injection gives the physical
 * memory capability. The child allocates a contiguous run of quanta, so it has
 * quanta of the kernel's array to name, and uses the run for every case.
 */
#include "../../kernel/include/private/pa-pq-op.h"

/* These private ABIs mirror roottask's pa_alloc and pa_free calls. */
struct pa_alloc_test_args {
    uint64_t size, resv_size, align;
    unsigned color, flags, status;
    void *restriction;
    void *alloc;
    unsigned state, retries, quantum_flags_or;
};
_Static_assert(offsetof(struct pa_alloc_test_args, alloc) == 48 &&
                   sizeof(struct pa_alloc_test_args) == 72,
               "physical allocation call ABI layout changed");
/* The restriction list the allocator walks (the kernel takes it from the
 * caller): one entry that holds all memory.
 */
struct pa_restrict_test {
    void *next, *checker;
    uint64_t start, end;
};
struct pa_free_test_args {
    void *paq;
    size_t num;
    uint64_t resv_size;
};

/* A flag no mapping reads on a page nobody maps (PAQ_FLAG_HAS_INSTRS), and the
 * contiguous-run allocation flag (PAA_FLAG_CONTIG).
 */
#define PQT_SIZE PA_PQ_SIZE
#define PQT_FLAG 0x0800u
#define PQT_FLAG_ALT 0x0400u
#define PQT_CONTIG 0x01u
#define PQT_NONE_COLOUR 0x0fu

static int pqt_err(long rc)
{
    return (int) (rc < 0 ? -rc : rc);
}

static long pqt_range(void *pq,
                      unsigned op,
                      size_t n,
                      void *buf,
                      unsigned set,
                      unsigned clr,
                      unsigned tmask,
                      unsigned tval,
                      uintptr_t *result)
{
    struct kcall_args_pa_pq_op k;
    long rc;

    memset(&k, 0, sizeof k);
    k.pq = (struct pa_quantum *) pq;
    k.op = op;
    k.set = set;
    k.clr = clr;
    k.n = n;
    k.buf = buf;
    k.tmask = tmask;
    k.tval = tval;
    rc = syscall_priv(__KSYS_PRIV_PA_PQ_OP, &k);
    if (result)
        *result = k.result;
    return pqt_err(rc);
}

/* The flags of quantum i of the run, by the single-quantum op. */
static unsigned pqt_flags(char *pq, size_t i)
{
    struct kcall_args_pa_pq_op k;

    memset(&k, 0, sizeof k);
    k.pq = (struct pa_quantum *) (pq + i * PQT_SIZE);
    k.op = PA_PQ_GET_FLAGS;
    return syscall_priv(__KSYS_PRIV_PA_PQ_OP, &k) == 0 ? (unsigned) k.result
                                                       : ~0u;
}

/* One single-quantum op on pq; *node takes the fields it gives back. */
static long pqt_one(void *pq,
                    unsigned op,
                    uintptr_t set,
                    uintptr_t clr,
                    struct pa_pq_node *node)
{
    struct kcall_args_pa_pq_op k;
    long rc;

    memset(&k, 0, sizeof k);
    k.pq = (struct pa_quantum *) pq;
    k.op = op;
    k.set = set;
    k.clr = clr;
    rc = syscall_priv(__KSYS_PRIV_PA_PQ_OP, &k);
    *node = k.node;
    return pqt_err(rc);
}

/* Setting the position of quantum pq (its next is NULL and its run is run)
 * gives the fields from before, and links it to the quantum named with it only
 * while it has no next. Leaves its next NULL.
 */
static bool pqt_place_ok(void *pq, int run, uintptr_t link)
{
    struct pa_pq_node nd;

    return pqt_one(pq, PA_PQ_SET_INUSE_QPOS, 7, 0, &nd) == 0 && nd.next == 0 &&
           nd.run == run && pqt_one(pq, PA_PQ_GET_NODE, 0, 0, &nd) == 0 &&
           nd.next == 0 && nd.qpos == 7 &&
           pqt_one(pq, PA_PQ_SET_INUSE_QPOS, 8, link, &nd) == 0 &&
           nd.next == 0 && nd.qpos == 7 && nd.run == run &&
           pqt_one(pq, PA_PQ_SET_INUSE_QPOS, 9, link + PQT_SIZE, &nd) == 0 &&
           nd.next == link && nd.qpos == 8 &&
           pqt_one(pq, PA_PQ_GET_NODE, 0, 0, &nd) == 0 && nd.next == link &&
           nd.qpos == 9 && nd.run == run &&
           pqt_one(pq, PA_PQ_SET_INUSE_NEXT, 0, 0, &nd) == 0;
}

int capgate_child_pa_pq_range(void)
{
    enum { N = PA_PQ_RANGE_MAX };
    struct pa_alloc_test_args a;
    struct pa_restrict_test all = {NULL, NULL, 0, ~(uint64_t) 0};
    struct pa_free_test_args f;
    uint16_t got[N + 1];
    unsigned before[N], i;
    uintptr_t res;
    char pidarg[16];
    char *pq, *map, *edge;
    int ret = EXIT_FAILURE;
    long rc;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    if (inject_run("grant-cap", pidarg, "pa") != 0)
        return 2;

    memset(&a, 0, sizeof a);
    a.size = (uint64_t) N * (uint64_t) getpagesize();
    a.color = PQT_NONE_COLOUR;
    a.flags = PQT_CONTIG;
    a.restriction = &all;
    if (syscall_priv(__KSYS_PRIV_PA_ALLOC_FULL, &a) != 0 || !a.alloc)
        return 3;
    pq = a.alloc;

    /* A read of the whole run is what the single reads give, one by one. */
    memset(got, 0xa5, sizeof got);
    if (pqt_range(pq, PA_PQ_GET_FLAGS_RANGE, N, got, 0, 0, 0, 0, NULL) != 0) {
        ret = 4;
        goto out;
    }
    for (i = 0; i < N; i++) {
        before[i] = pqt_flags(pq, i);
        if (got[i] != before[i]) {
            ret = 5;
            goto out;
        }
    }
    if (got[N] != 0xa5a5) { /* one past the count is not written */
        ret = 6;
        goto out;
    }

    /* A change of all of it, the test matching all, and the count it reports. */
    if (pqt_range(pq, PA_PQ_MODIFY_FLAGS_RANGE, N, NULL, PQT_FLAG, 0, 0, 0,
                  &res) != 0 ||
        res != N) {
        ret = 7;
        goto out;
    }
    for (i = 0; i < N; i++)
        if (pqt_flags(pq, i) != (before[i] | PQT_FLAG)) {
            ret = 8;
            goto out;
        }

    /* A test that holds for one quantum changes that one. Clear the flag on
     * quantum 5 and 9, then ask for the quanta that lack it, to set the other.
     */
    for (i = 5; i <= 9; i += 4)
        if (pqt_range(pq + i * PQT_SIZE, PA_PQ_MODIFY_FLAGS_RANGE, 1, NULL, 0,
                      PQT_FLAG, 0, 0, NULL) != 0) {
            ret = 9;
            goto out;
        }
    if (pqt_range(pq, PA_PQ_MODIFY_FLAGS_RANGE, 16, NULL, PQT_FLAG_ALT, 0,
                  PQT_FLAG, 0, &res) != 0 ||
        res != 2 || !(pqt_flags(pq, 5) & PQT_FLAG_ALT) ||
        !(pqt_flags(pq, 9) & PQT_FLAG_ALT) || (pqt_flags(pq, 6) & PQT_FLAG_ALT)) {
        ret = 10;
        goto out;
    }

    /* A change with a buffer gives the flags from before it, for the quanta the
     * test leaves alone too: only 5 and 9 have the other flag.
     */
    memset(got, 0xa5, sizeof got);
    if (pqt_range(pq, PA_PQ_MODIFY_FLAGS_RANGE, 16, got, 0, PQT_FLAG_ALT,
                  PQT_FLAG_ALT, PQT_FLAG_ALT, &res) != 0 ||
        res != 2 || got[16] != 0xa5a5) {
        ret = 20;
        goto out;
    }
    for (i = 0; i < 16; i++) {
        unsigned was =
            before[i] | (i == 5 || i == 9 ? PQT_FLAG_ALT : PQT_FLAG);

        if (got[i] != was || pqt_flags(pq, i) != (was & ~PQT_FLAG_ALT)) {
            ret = 21;
            goto out;
        }
    }
    /* That does twice the work for each quantum, so its cap is lower. */
    if (pqt_range(pq, PA_PQ_MODIFY_FLAGS_RANGE, PA_PQ_RANGE_BOTH_MAX, got, 0, 0,
                  0, 0, &res) != 0 ||
        res != PA_PQ_RANGE_BOTH_MAX ||
        pqt_range(pq, PA_PQ_MODIFY_FLAGS_RANGE, PA_PQ_RANGE_BOTH_MAX + 1, got,
                  PQT_FLAG, 0, 0, 0, &res) != EINVAL ||
        res != 0) {
        ret = 23;
        goto out;
    }

    /* Restore, and put the run in the state the refusals below must leave. */
    if (pqt_range(pq, PA_PQ_MODIFY_FLAGS_RANGE, N, NULL, 0,
                  PQT_FLAG | PQT_FLAG_ALT, 0, 0, NULL) != 0) {
        ret = 11;
        goto out;
    }
    for (i = 0; i < N; i++)
        if (pqt_flags(pq, i) != (before[i] & ~(PQT_FLAG | PQT_FLAG_ALT))) {
            ret = 12;
            goto out;
        }
    for (i = 0; i < N; i++)
        before[i] = pqt_flags(pq, i);

    /* Refusals: EINVAL, and not one flag changed. A count of 0, over the cap,
     * or so large that the start plus the count wraps; a start that is no
     * quantum of the array (NULL, mid-quantum, a user address, which only the
     * single-quantum ops take as a fake quantum, one far from the array).
     */
    {
        static const size_t counts[] = {0, N + 1, (size_t) -1, (size_t) 1 << 62,
                                        ((size_t) 1 << 63) + 1};
        char stack_quantum[64];
        void *starts[] = {NULL, pq + 1, pq + PQT_SIZE / 2, stack_quantum,
                          (void *) ~(uintptr_t) 0,
                          (void *) ((uintptr_t) pq ^ ((uintptr_t) 1 << 40))};
        unsigned c, st;

        for (c = 0; c < sizeof counts / sizeof counts[0]; c++) {
            if (pqt_range(pq, PA_PQ_MODIFY_FLAGS_RANGE, counts[c], NULL,
                          PQT_FLAG, 0, 0, 0, &res) != EINVAL || res != 0 ||
                pqt_range(pq, PA_PQ_GET_FLAGS_RANGE, counts[c], got, 0, 0, 0,
                          0, NULL) != EINVAL) {
                ret = 13;
                goto out;
            }
        }
        for (st = 0; st < sizeof starts / sizeof starts[0]; st++) {
            memset(got, 0xa5, sizeof got);
            if (pqt_range(starts[st], PA_PQ_MODIFY_FLAGS_RANGE, 4, NULL,
                          PQT_FLAG, 0, 0, 0, &res) != EINVAL || res != 0 ||
                pqt_range(starts[st], PA_PQ_GET_FLAGS_RANGE, 4, got, 0, 0, 0,
                          0, NULL) != EINVAL || got[0] != 0xa5a5) {
                ret = 14;
                goto out;
            }
        }
    }

    /* An unwritable destination is EFAULT before anything is written: NULL, an
     * address of the kernel, and a buffer whose end crosses into an unmapped
     * page.
     */
    map = mmap(NULL, 2 * (size_t) getpagesize(), PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANON, -1, 0);
    if (map == MAP_FAILED) {
        ret = 15;
        goto out;
    }
    if (munmap(map + getpagesize(), (size_t) getpagesize()) != 0) {
        ret = 15;
        goto out;
    }
    edge = map + getpagesize() - 2; /* room for one uint16_t, not four */
    memset(edge, 0x5a, 2);
    if (pqt_range(pq, PA_PQ_GET_FLAGS_RANGE, 4, NULL, 0, 0, 0, 0, NULL) !=
            EFAULT ||
        pqt_range(pq, PA_PQ_GET_FLAGS_RANGE, 4, (void *) ~(uintptr_t) 0, 0, 0,
                  0, 0, NULL) != EFAULT ||
        pqt_range(pq, PA_PQ_GET_FLAGS_RANGE, 4, (void *) ((uintptr_t) 1 << 63),
                  0, 0, 0, 0, NULL) != EFAULT ||
        pqt_range(pq, PA_PQ_GET_FLAGS_RANGE, 4, edge, 0, 0, 0, 0, NULL) !=
            EFAULT ||
        pqt_range(pq, PA_PQ_MODIFY_FLAGS_RANGE, 4, edge, PQT_FLAG, 0, 0, 0,
                  NULL) != EFAULT ||
        (unsigned char) edge[0] != 0x5a || (unsigned char) edge[1] != 0x5a) {
        ret = 16;
        munmap(map, (size_t) getpagesize());
        goto out;
    }
    /* The same buffer takes the one flag that fits. */
    rc = pqt_range(pq, PA_PQ_GET_FLAGS_RANGE, 1, edge, 0, 0, 0, 0, NULL);
    memcpy(got, edge, 2);
    munmap(map, (size_t) getpagesize());
    if (rc != 0 || got[0] != before[0]) {
        ret = 17;
        goto out;
    }

    /* The refusals changed nothing. */
    for (i = 0; i < N; i++)
        if (pqt_flags(pq, i) != before[i]) {
            ret = 18;
            goto out;
        }

    /* A quantum of the array, and a fake one in this process's memory. */
    {
        struct {
            uintptr_t next;
            uint32_t qpos;
            int32_t pad, run;
            uint16_t blk, flags;
        } fake = {.run = 3};
        _Static_assert(sizeof fake == PA_PQ_SIZE, "struct pa_quantum changed");

        if (!pqt_place_ok(pq, (int) N, (uintptr_t) (pq + PQT_SIZE)) ||
            !pqt_place_ok(&fake, 3, (uintptr_t) pq)) {
            ret = 22;
            goto out;
        }
    }

    /* An unknown op is refused. */
    if (pqt_range(pq, 0x7fff, 1, NULL, 0, 0, 0, 0, NULL) != EINVAL) {
        ret = 19;
        goto out;
    }
    ret = EXIT_SUCCESS;
out:
    f.paq = pq;
    f.num = N;
    f.resv_size = 0;
    (void) syscall_priv(__KSYS_PRIV_PA_FREE, &f);
    return ret;
}

/* Run syscall_testing child arg, a fault-injection child that takes the
 * physical memory capability, and report it as name.
 */
static void pa_cap_child_run(const char *arg, const char *name)
{
    char *argv[] = {"syscall_testing", (char *) arg, NULL};
    char fixture[64], why[48];
    pid_t pid;
    int status, result;

    snprintf(fixture, sizeof fixture, "%s fixture", name);
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL)) {
        test_fail(fixture, "child did not start");
        return;
    }
    result = cap_child_reap(pid, &status);
    if (result != 1) {
        test_fail(fixture,
                  result == 0 ? "child timed out" :
                  result == -1 ? "waitpid failed" : "killed child not reaped");
        return;
    }
    if (!WIFEXITED(status)) {
        test_fail(fixture, "child did not exit normally");
        return;
    }
    if (WEXITSTATUS(status) == TC_EXIT_SKIP) {
        test_skip(name, "fault injection unavailable");
        return;
    }
    if (WEXITSTATUS(status) != EXIT_SUCCESS) {
        snprintf(why, sizeof why, "child step %d failed", WEXITSTATUS(status));
        test_fail(name, why);
        return;
    }
    check(true, name, "");
}

void test_pa_pq_range(void)
{
    pa_cap_child_run("--pa-pq-range-cap-child", "pa pq range");
}

/* PA_ALLOC_FULL and PA_SYSRAM_OVERLAP take a restriction list from the caller.
 * The kernel copies it in: NULL or a list longer than the cap (a cycle is one)
 * is EINVAL, an entry the caller cannot read EFAULT, and nothing is allocated.
 */
#define PRT_MAX 32 /* PA_RESTRICT_MAX */

static long prt_alloc(void *restriction, uint64_t size, void **alloc)
{
    struct pa_alloc_test_args a;
    long rc;

    memset(&a, 0, sizeof a);
    a.size = size;
    a.color = PQT_NONE_COLOUR;
    a.restriction = restriction;
    a.alloc = (void *) 1; /* the call must clear it if it refuses */
    rc = syscall_priv(__KSYS_PRIV_PA_ALLOC_FULL, &a);
    *alloc = a.alloc;
    return rc;
}

static void prt_free(void *pq)
{
    struct pa_free_test_args f = {pq, 1, 0};

    (void) syscall_priv(__KSYS_PRIV_PA_FREE, &f);
}

int capgate_child_pa_alloc_restrict(void)
{
    struct pa_restrict_test all = {NULL, NULL, 0, ~(uint64_t) 0};
    struct pa_restrict_test list[PRT_MAX + 1], hole, loop;
    uint64_t page = (uint64_t) getpagesize();
    char pidarg[16];
    char *map;
    void *pq;
    unsigned i;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    if (inject_run("grant-cap", pidarg, "pa") != 0)
        return 2;

    /* A NULL restriction is refused, and the kernel is still here after. */
    if (prt_alloc(NULL, page, &pq) != EINVAL || pq)
        return 3;

    /* An unreadable head: an unmapped page, and addresses outside user space
     * (a kernel one, and one past the user half).
     */
    map = mmap(NULL, (size_t) page, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANON, -1, 0);
    if (map == MAP_FAILED || munmap(map, (size_t) page) != 0)
        return 4;
    if (prt_alloc(map, page, &pq) != EFAULT || pq ||
        prt_alloc((void *) (~(uintptr_t) 0 << 12), page, &pq) !=
            EFAULT ||
        pq ||
        prt_alloc((void *) ((uintptr_t) 1 << 63), page, &pq) !=
            EFAULT ||
        pq)
        return 5;

    /* An unreadable entry past a good one. */
    hole = all;
    hole.next = map;
    if (prt_alloc(&hole, page, &pq) != EFAULT || pq)
        return 6;

    /* A cycle of entries above all memory, and a list one longer than the cap
     * whose last entry would fit.
     */
    loop.next = &loop;
    loop.checker = NULL;
    loop.start = (uint64_t) 1 << 62;
    loop.end = ~(uint64_t) 0;
    if (prt_alloc(&loop, page, &pq) != EINVAL || pq)
        return 7;
    for (i = 0; i < PRT_MAX + 1; i++) {
        list[i] = loop;
        list[i].next = &list[i + 1];
    }
    list[PRT_MAX] = all;
    if (prt_alloc(list, page, &pq) != EINVAL || pq)
        return 8;

    /* At the cap the list is taken, and the last entry gives the page. */
    list[PRT_MAX - 1] = all;
    if (prt_alloc(list, page, &pq) != 0 || !pq)
        return 9;
    prt_free(pq);

    /* A size of 0 reads no restriction. */
    if (prt_alloc(NULL, 0, &pq) != 0 || !pq)
        return 10;

    /* The overlap query reads one entry the same way. */
    if (syscall_priv(__KSYS_PRIV_PA_SYSRAM_OVERLAP, NULL) != -EINVAL ||
        syscall_priv(__KSYS_PRIV_PA_SYSRAM_OVERLAP, map) != -EFAULT ||
        syscall_priv(__KSYS_PRIV_PA_SYSRAM_OVERLAP, &all) != 1 ||
        syscall_priv(__KSYS_PRIV_PA_SYSRAM_OVERLAP, &loop) != 0)
        return 11;
    return EXIT_SUCCESS;
}

void test_pa_alloc_restrict(void)
{
    pa_cap_child_run("--pa-alloc-restrict-cap-child", "pa alloc restriction");
}

/* This private ABI mirrors roottask's query_object call. */
struct query_object_test_args {
    unsigned type;
    unsigned index1;
    int subtype;
    unsigned index2;
    unsigned *next;
    void *objbuf;
    size_t objsize;
    unsigned restarts;
};

static long query_object_call(unsigned type,
                              unsigned index1,
                              int subtype,
                              unsigned *next,
                              void *buf,
                              size_t size)
{
    struct query_object_test_args a = {
        .type = type,
        .index1 = index1,
        .subtype = subtype,
        .next = next,
        .objbuf = buf,
        .objsize = size,
    };

    return syscall_priv(__KSYS_PRIV_QUERY_OBJECT, &a);
}

/* Child fixture for test_query_object_buffer. Returns EXIT_SUCCESS,
 * TC_EXIT_SKIP without fault injection, 2 if the grant failed, 3 if a short
 * buffer for an interrupt snapshot did not fail with ERANGE, 4 if a whole one
 * found no attachment, 5 if a thread copy wrote past the thread.
 */
int capgate_child_query_buffer(void)
{
    static unsigned char buf[16384];
    char pidarg[16];
    unsigned id = 0;
    long rc;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    if (inject_run("grant-cap", pidarg, "process") != 0)
        return 2;

    /* The clock's attachment is always there. A buffer too small for its
     * snapshot is an error, not the end of the list.
     */
    rc = query_object_call(_QUERY_INTERRUPT, 0, 0, &id, buf, 8);
    if (rc != -ERANGE) {
        printf("query short buffer: returned %ld, not -ERANGE\n", rc);
        return 3;
    }
    id = 0;
    rc = query_object_call(_QUERY_INTERRUPT, 0, 0, &id, buf, 1024);
    if (rc == 0 || (rc < 0 && rc >= -4095)) {
        printf("query whole buffer: returned %ld\n", rc);
        return 4;
    }

    /* A copy takes no more than the object has, whatever the buffer size. */
    memset(buf, 0x5a, sizeof buf);
    rc = query_object_call(_QUERY_PROCESS, (unsigned) getpid(),
                           _QUERY_PROCESS_THREADS, NULL, buf, sizeof buf);
    if (rc == 0 || (rc < 0 && rc >= -4095)) {
        printf("query own thread: returned %ld\n", rc);
        return 5;
    }
    /* The thread's first word, its list link or flags, is not the canary in
     * every byte: something was copied. Its size is not known here, so the
     * canary is checked past 8 KiB, which no thread_t reaches.
     */
    if (buf[0] == 0x5a && buf[1] == 0x5a && buf[2] == 0x5a && buf[3] == 0x5a &&
        buf[4] == 0x5a && buf[5] == 0x5a && buf[6] == 0x5a && buf[7] == 0x5a) {
        printf("query own thread: nothing copied\n");
        return 5;
    }
    for (size_t i = sizeof buf / 2; i < sizeof buf; ++i) {
        if (buf[i] != 0x5a) {
            printf("query own thread: byte %zu of %zu written\n", i,
                   sizeof buf);
            return 5;
        }
    }
    return EXIT_SUCCESS;
}

/* query_object, the private call roottask's procfs reads interrupt snapshots
 * through, in a child given the process capability. With require_private, a
 * child that cannot get it fails instead of skipping.
 */
void test_query_object_buffer(bool require_private)
{
    char *argv[] = {"syscall_testing", "--query-buffer-cap-child", NULL};
    int status, result;
    pid_t pid;

    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL)) {
        test_fail("query object buffer", "child did not start");
        return;
    }
    result = cap_child_reap(pid, &status);
    if (result != 1 || !WIFEXITED(status)) {
        test_fail("query object buffer", "child did not exit normally");
        return;
    }
    switch (WEXITSTATUS(status)) {
    case EXIT_SUCCESS:
        check(true, "query object buffer", "");
        break;
    case TC_EXIT_SKIP:
        if (require_private)
            test_fail("query object buffer", "fault injection unavailable");
        else
            test_skip("query object buffer", "fault injection unavailable");
        break;
    case 2:
        test_fail("query object buffer", "process capability grant failed");
        break;
    case 3:
        test_fail("query object buffer",
                  "short interrupt snapshot buffer not refused with ERANGE");
        break;
    case 4:
        test_fail("query object buffer", "whole snapshot buffer found nothing");
        break;
    case 5:
        test_fail("query object buffer", "thread copy wrote past the thread");
        break;
    default:
        test_fail("query object buffer", "child returned unexpected status");
    }
}

/* This private ABI mirrors the kernel's debug-attach call. */
struct debug_attach_test_args {
    pid_t pid;
    unsigned flags;
};

/* No process has this pid: lookup compares the whole pid, and the pid space
 * stays far below it in a test boot.
 */
#define DEBUG_ATTACH_NO_PID ((pid_t) INT32_MAX)

static long debug_attach_call(pid_t pid, unsigned flags)
{
    struct debug_attach_test_args a = {.pid = pid, .flags = flags};

    return syscall_priv(__KSYS_PRIV_DEBUG_ATTACH, &a);
}

static long debug_detach_call(pid_t pid)
{
    return syscall_priv(__KSYS_PRIV_DEBUG_DETACH, &pid);
}

/* The first undefined flag bit that, ORed into base, does not make an attach
 * to pid fail with EINVAL, or -1 if there is none. *rc gets its result.
 */
static int debug_attach_bad_bit(pid_t pid, unsigned base, long *rc)
{
    for (unsigned bit = 0; bit < sizeof(unsigned) * 8; ++bit) {
        unsigned flag = 1u << bit;

        if (!(flag & _DEBUG_FLAG_MASK) &&
            (*rc = debug_attach_call(pid, base | flag)) != -EINVAL)
            return (int) bit;
    }
    return -1;
}

/* Without the DEBUG capability every attach is EPERM, whatever its flags and
 * pid: the capability check comes before the flag check.
 */
static bool debug_attach_all_eperm(pid_t target)
{
    static const unsigned flags[] = {0, _DEBUG_FLAG_RLC, 1u,
                                     _DEBUG_FLAG_RLC | 1u << 31};
    bool ok = true;

    for (size_t i = 0; i < sizeof flags / sizeof flags[0]; ++i) {
        ok &= debug_attach_call(target, flags[i]) == -EPERM;
        ok &= debug_attach_call(DEBUG_ATTACH_NO_PID, flags[i]) == -EPERM;
    }
    return ok;
}

/* The debugger flags the TIDSTATUS of target reports, read through a
 * descriptor that does not attach.
 */
static long debug_status_flags(pid_t target)
{
    procfs_status info = {.tid = 1};
    char path[48];
    int fd, rc;

    snprintf(path, sizeof path, "/proc/%d/as", (int) target);
    if ((fd = open(path, O_RDONLY)) < 0)
        return -1;
    rc = devctl(fd, DEVCTL_PROC_TIDSTATUS, &info, sizeof info, NULL);
    (void) close(fd);
    return rc == EOK ? (long) (info.flags & _DEBUG_FLAG_MASK) : -1;
}

/* Child fixture for test_debug_attach_flags, run against the target pid that
 * the parent spawned (the parent kills the target, so a child that hangs while
 * attached leaves nothing behind). Returns EXIT_SUCCESS, TC_EXIT_SKIP without
 * fault injection, or the number of the step that failed.
 */
int capgate_child_debug_attach(const char *target_arg)
{
    static const unsigned valid[] = {0, _DEBUG_FLAG_RLC, _DEBUG_FLAG_KLC,
                                     _DEBUG_FLAG_RLC | _DEBUG_FLAG_KLC};
    pid_t target = (pid_t) strtol(target_arg, NULL, 0);
    char pidarg[16];
    long base, rc;
    int bit;

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    if (target <= 0)
        return 2;
    if ((base = pool_count_stable("soul.debug.used")) < 0)
        return 3;

    /* No capability at all, then only an unrelated one. */
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    if (!debug_attach_all_eperm(target))
        return 4;
    if (inject_run("grant-cap", pidarg, "pa") != 0)
        return 5;
    if (!debug_attach_all_eperm(target))
        return 6;
    if (inject_run("grant-cap", pidarg, "debug") != 0)
        return 7;

    /* A valid attach to a missing pid is ESRCH; with an undefined bit it is
     * EINVAL, since the flags are checked before the pid.
     */
    if (debug_attach_call(DEBUG_ATTACH_NO_PID, _DEBUG_FLAG_RLC) != -ESRCH)
        return 8;
    if ((bit = debug_attach_bad_bit(DEBUG_ATTACH_NO_PID, _DEBUG_FLAG_RLC,
                                    &rc)) >= 0) {
        printf("debug attach: missing pid bit %d returned %ld\n", bit, rc);
        return 9;
    }
    for (size_t v = 0; v < sizeof valid / sizeof valid[0]; ++v) {
        if ((bit = debug_attach_bad_bit(target, valid[v], &rc)) >= 0) {
            printf("debug attach: bit %d with %#x returned %ld\n", bit,
                   valid[v], rc);
            if (rc == 0)
                (void) debug_detach_call(target);
            return 10;
        }
    }
    if (pool_count_stable("soul.debug.used") != base)
        return 11;

    /* Each valid value attaches and is reported as given. While attached, an
     * undefined bit is still EINVAL rather than EBUSY, and leaves the
     * attachment as it was.
     */
    for (size_t v = 0; v < sizeof valid / sizeof valid[0]; ++v) {
        bool ok;

        if ((rc = debug_attach_call(target, valid[v])) != 0) {
            printf("debug attach: valid %#x returned %ld\n", valid[v], rc);
            return 12;
        }
        ok = pool_count_stable("soul.debug.used") == base + 1 &&
             debug_status_flags(target) == (long) valid[v] &&
             debug_attach_call(target, _DEBUG_FLAG_RLC) == -EBUSY &&
             debug_attach_bad_bit(target, valid[v], &rc) < 0 &&
             debug_status_flags(target) == (long) valid[v];
        if (debug_detach_call(target) != 0 || !ok) {
            printf("debug attach: attached state with %#x wrong\n", valid[v]);
            return 13;
        }
        if (pool_count_stable("soul.debug.used") != base)
            return 14;
    }

    /* A debugger attached without procfs leaves no procfs writer, so only
     * the kernel's EBUSY can refuse a procfs write open of the target; had the
     * open succeeded, its close would detach the debugger it did not attach.
     */
    if (debug_attach_call(target, _DEBUG_FLAG_RLC) != 0)
        return 12;
    {
        char path[48];
        int fd, err;
        bool kept;

        snprintf(path, sizeof path, "/proc/%d/as", (int) target);
        fd = open(path, O_RDWR);
        err = errno;
        if (fd >= 0)
            (void) close(fd);
        kept = debug_attach_call(target, _DEBUG_FLAG_RLC) == -EBUSY &&
               pool_count_stable("soul.debug.used") == base + 1;
        /* Detach whichever debugger the probe found or attached. */
        (void) debug_detach_call(target);
        if (fd >= 0 || err != EBUSY)
            return 15;
        if (!kept)
            return 16;
    }
    if (pool_count_stable("soul.debug.used") != base)
        return 14;
    return EXIT_SUCCESS;
}

void test_debug_attach_flags(void)
{
    static const char *const steps[] = {
        [2] = "target pid argument invalid",
        [3] = "debug soul count unreadable",
        [4] = "attach without capabilities was not EPERM",
        [5] = "PA capability grant failed",
        [6] = "attach with an unrelated capability was not EPERM",
        [7] = "DEBUG capability grant failed",
        [8] = "valid attach to a missing pid was not ESRCH",
        [9] = "undefined bit with a missing pid was not EINVAL",
        [10] = "undefined bit on a live target was not EINVAL",
        [11] = "refused attach left a debugger object",
        [12] = "valid flags were refused",
        [13] = "attached flags, EBUSY or EINVAL precedence wrong",
        [14] = "detach left a debugger object",
        [15] = "procfs write open beside a direct attach was not EBUSY",
        [16] = "a refused procfs write open detached the debugger",
    };
    char *target_argv[] = {"syscall_testing", "--debug-flags-child", NULL};
    char target_arg[16];
    char *argv[] = {"syscall_testing", "--debug-attach-cap-child", target_arg,
                    NULL};
    pid_t pid, target;
    int status, result, code;

    if (posix_spawn(&target, "/bin/syscall_testing", NULL, NULL, target_argv,
                    NULL)) {
        test_fail("debug attach flags fixture", "target did not start");
        return;
    }
    snprintf(target_arg, sizeof target_arg, "%d", (int) target);
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL))
        pid = -1;
    result = pid > 0 ? cap_child_reap(pid, &status) : -3;
    /* Kill the target whatever the child did: a child killed while attached
     * leaves the debugger on it, which the target's teardown frees.
     */
    if (cap_child_kill_reap(target, NULL) != 0) {
        test_fail("debug attach flags fixture", "killed target not reaped");
        return;
    }
    if (result == -3) {
        test_fail("debug attach flags fixture", "child did not start");
        return;
    }
    if (result != 1) {
        test_fail("debug attach flags fixture",
                  result == 0 ? "child timed out" :
                  result == -1 ? "waitpid failed" : "killed child not reaped");
        return;
    }
    if (!WIFEXITED(status)) {
        test_fail("debug attach flags fixture", "child did not exit normally");
        return;
    }
    code = WEXITSTATUS(status);
    if (code == TC_EXIT_SKIP) {
        test_skip("debug attach flags", "fault injection unavailable");
        return;
    }
    check(code == EXIT_SUCCESS,
          "debug attach rejects undefined flags after the capability check "
          "and before the pid, without leaving a debugger",
          code > 0 && (size_t) code < sizeof steps / sizeof steps[0] &&
                  steps[code]
              ? steps[code]
              : "child returned unexpected status");
}

void test_keydata_cap_holder(void)
{
    char *argv[] = {"syscall_testing", "--keydata-cap-child", NULL};
    pid_t pid;
    int status, reap_rc;

    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) !=
        0) {
        test_fail("msg_key_data cap holder fixture", "child did not start");
        return;
    }
    reap_rc = cap_child_reap(pid, &status);
    if (reap_rc != 1) {
        test_fail("msg_key_data cap holder fixture",
                  reap_rc == 0 ? "child timed out" :
                  reap_rc == -1 ? "waitpid failed" : "killed child not reaped");
        return;
    }
    if (!WIFEXITED(status)) {
        test_fail("msg_key_data cap holder fixture", "child did not exit");
        return;
    }
    if (WEXITSTATUS(status) == TC_EXIT_SKIP) {
        test_skip("msg_key_data invalid op as an IPC cap holder",
                  "fault injection unavailable");
        return;
    }
    check(WEXITSTATUS(status) == EXIT_SUCCESS,
          "msg_key_data invalid op as an IPC cap holder is refused and "
          "preserves the key, output and failure budget",
          "child reported a failed step above");
    if (!keydata_can_hold())
        test_skip("msg_key_data wrong key checked before a re-mint",
                  "three harts required");
}

/* A side-channel connect takes the first free side-channel id, so its index
 * holds no bit but RTMUX_SIDE_CHANNEL; another one, such as a flag passed in
 * the wrong argument, is refused before a connection is made.
 */
static void test_connect_side_index_bits(void)
{
    int chid = channel_create(0), coid;
    long before = pool_count_stable("soul.connect.used");
    char detail[96] = "";
    bool ok = chid != -1 && before >= 0;

    for (unsigned bit = 0; ok && bit < 32; ++bit) {
        uint32_t extra = 1U << bit;
        int err;

        if (extra == RTMUX_SIDE_CHANNEL)
            continue;
        errno = 0;
        coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL | extra, 0);
        err = errno;
        if (coid != -1 || err != EINVAL) {
            snprintf(detail, sizeof detail, "bit %u: coid=%d errno=%d", bit,
                     coid, err);
            if (coid != -1)
                (void) __connect_detach((uint64_t) coid);
            ok = false;
        }
    }
    if (ok) {
        /* System-wide count: let another process's brief connection go. A
         * refused attach can only leak, so only a rise counts.
         */
        long now = kstats_value("soul.connect.used");

        for (int i = 0; i < 100 && now > before; ++i) {
            sleep_ms(10);
            now = kstats_value("soul.connect.used");
        }
        if (now < 0 || now > before) {
            snprintf(detail, sizeof detail, "connections %ld -> %ld", before,
                     now);
            ok = false;
        }
    }
    check(ok, "connect_attach rejects other index bits beside a side channel",
          chid == -1 || before < 0 ? "fixture setup failed" : detail);
    coid = chid == -1 ? -1
                      : connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL,
                                       RTMUX_FLG_COF_CLOEXEC);
    check(coid != -1 && ((unsigned) coid & RTMUX_SIDE_CHANNEL),
          "connect_attach takes a plain side-channel index",
          coid == -1 ? strerror(errno) : "coid lacks the side-channel bit");
    if (coid != -1)
        (void) __connect_detach((uint64_t) coid);
    if (chid != -1)
        (void) channel_destroy(chid);
}

static void test_connect_flags_unknown_bits(void)
{
    _Static_assert(RTMUX_CONNECT_FLAGS_ALL == 0x0801U,
                   "update the connect flag test when adding flags");
    int chid = channel_create(0), coid = -1, original;
    char detail[96] = "";
    bool ok = true;

    if (chid == -1 ||
        (coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0)) == -1 ||
        (original = connect_flags(0, (uint64_t) coid, 0, 0)) == -1) {
        test_fail("connect_flags fixture", "channel or connection setup failed");
        goto out;
    }
    for (unsigned bit = 0; bit < 32 && ok; ++bit) {
        uint32_t flag = 1U << bit;

        if (flag & RTMUX_CONNECT_FLAGS_ALL)
            continue;
        for (unsigned field = 0; field < 2; ++field) {
            int rc, err;

            errno = 0;
            rc = connect_flags(0, (uint64_t) coid, field ? 0 : flag,
                               field ? flag : 0);
            err = errno;
            if (rc != -1 || err != EINVAL ||
                connect_flags(0, (uint64_t) coid, 0, 0) != original) {
                snprintf(detail, sizeof detail, "bit %u field %u rc=%d errno=%d",
                         bit, field, rc, err);
                ok = false;
                break;
            }
        }
    }
    check(ok, "connect_flags rejects undefined mask and value bits", detail);
    errno = 0;
    int rc = connect_flags(0, (uint64_t) coid,
                           RTMUX_FLG_COF_REVOKE_SEND | 0x02U, 0);
    int err = errno;
    check(rc == -1 && err == EINVAL &&
              msg_send_notification(coid, 5, 42, 1) == 0,
          "connect_flags rejects mixed bits before revocation",
          "bad mask was accepted or the send right was changed");
out:
    if (coid != -1)
        (void) __connect_detach((uint64_t) coid);
    if (chid != -1)
        (void) channel_destroy(chid);
}

static void test_capgate_public_still_open(void)
{
    int chid, coid;

    chid = channel_create(RTMUX_FLG_CHF_GLOBAL);
    if (chid == -1) {
        test_fail("public global channel_create", strerror(errno));
        return;
    }
    check((unsigned) chid & RTMUX_GLOBAL_CHANNEL,
          "public global channel carries the global chid bit", "");

    coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
    check(coid != -1, "public global channel connects without a cap",
          strerror(errno));
    if (coid != -1)
        (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
}

static void test_capgate_holder_and_stranger(void)
{
    uint64_t cap = 0;
    int chid, coid;
    char chid_str[24];
    char *argv[] = {"syscall_testing", "--connect-gated", chid_str, NULL};
    pid_t pid;
    int status, rc;

    chid = channel_create_cap(0, &cap);
    if (chid == -1) {
        test_fail("gated global channel_create_cap", strerror(errno));
        return;
    }
    check(((unsigned) chid & RTMUX_GLOBAL_CHANNEL) && cap != 0,
          "gated create returns a global chid and a nonzero gating cap", "");

    /* The creator holds the minted cap over the channel object, so the same
     * object-identity gate a delegated client hits admits it.
     */
    coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
    check(coid != -1, "cap holder connects to the gated channel",
          strerror(errno));
    if (coid != -1)
        (void) __connect_detach((uint64_t) coid);

    /* A fresh process inherits no caps, so it must be refused. */
    snprintf(chid_str, sizeof chid_str, "%d", chid);
    rc = posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL);
    if (rc != EOK) {
        test_fail("gated-connect child fixture", strerror(rc));
        (void) channel_destroy(chid);
        return;
    }
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
              WEXITSTATUS(status) == EXIT_SUCCESS,
          "process without the cap is refused (EPERM)",
          "name-only connect to a gated global channel must fail");

    (void) channel_destroy(chid);
}

/* A global channel belongs to its creator: syscall_testing
 * --global-destroy-child <chid> is a second process, holding no
 * RTMUX_PRIV_CAP_IPC, that tries to destroy the parent's channel. Exit 0 iff
 * the destroy is refused with EPERM.
 */
int capgate_child_global_destroy(const char *chid_arg)
{
    int chid = (int) strtol(chid_arg, NULL, 0);

    errno = 0;
    if (channel_destroy(chid) == -1 && errno == EPERM)
        return EXIT_SUCCESS;
    return EXIT_FAILURE;
}

/* syscall_testing --global-leak-child: create global channels, one of them
 * gated, and exit without destroying them, for the parent to see them reaped.
 */
int capgate_child_global_leak(void)
{
    uint64_t cap = 0;

    if (channel_create(RTMUX_FLG_CHF_GLOBAL) == -1 ||
        channel_create_cap(0, &cap) == -1)
        return EXIT_FAILURE;
    return EXIT_SUCCESS;
}

static int capgate_spawn_wait(char *const argv[])
{
    pid_t pid;
    int status;

    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) != 0)
        return -1;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
        return -1;
    return WEXITSTATUS(status);
}

/* A second process may not destroy a global channel it did not create, and the
 * refused destroy leaves the channel whole: the creator still connects to it
 * and destroys it.
 */
static void test_global_channel_foreign_destroy(void)
{
    char chid_str[24];
    char *argv[] = {"syscall_testing", "--global-destroy-child", chid_str, NULL};
    int chid, coid, rc;

    chid = channel_create(RTMUX_FLG_CHF_GLOBAL);
    if (chid == -1) {
        test_fail("global channel foreign destroy", strerror(errno));
        return;
    }
    snprintf(chid_str, sizeof chid_str, "%d", chid);
    rc = capgate_spawn_wait(argv);
    check(rc == EXIT_SUCCESS,
          "a non-creator destroy of a global channel fails with EPERM",
          "the second process destroyed it or got another error");

    coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
    check(coid != -1, "the global channel survives a refused destroy",
          strerror(errno));
    if (coid != -1)
        (void) __connect_detach((uint64_t) coid);
    errno = 0;
    rc = channel_destroy(chid);
    check(rc == 0, "the creator destroys its global channel", strerror(errno));
}

/* A creator's global channels do not outlive it: its exit destroys them, so
 * the global channel pool returns to where it was before the child ran.
 */
static void test_global_channel_exit_reap(void)
{
    static const char *const key = "soul.global_channel.used";
    char *argv[] = {"syscall_testing", "--global-leak-child", NULL};
    char detail[128];
    long before = -1, after = -1;
    int rc, settled;

    if (kstats_quiet(-1, &key, &before, 1) != 0) {
        test_fail("global channels reaped at creator exit", "no kstats sample");
        return;
    }
    rc = capgate_spawn_wait(argv);
    settled = kstats_wait(-1, key, before, 0, &after);
    snprintf(detail, sizeof detail, "child exit %d; %s %ld before, %ld after", rc,
             key, before, after);
    check(rc == EXIT_SUCCESS && settled == 0 && after == before,
          "global channels are reaped when their creator exits", detail);
}

static void capgate_thread_stub(union sigval v)
{
    (void) v;
}

/* Creating a thread in another process is reserved to holders of
 * RTMUX_PRIV_CAP_PROCESS (roottask and any server the bootstrap manifest grants
 * it), no longer to the literal roottask pid. This test process is an ordinary
 * child with priv_caps 0, so the kernel must refuse the cross-process create
 * with EPERM. Target pid 1 exists, so the call reaches the authority guard
 * rather than failing the process lookup.
 */
static void test_capgate_cross_process_thread_denied(void)
{
    int rc;

    errno = 0;
    rc = __thread_create(1, (void *) capgate_thread_stub, NULL, NULL);
    check(rc == -1 && errno == EPERM,
          "cross-process thread create is refused without the capability",
          strerror(errno));
}

static void test_manifest_priv_caps_denied(void)
{
    static const struct {
        int id;
        const char *name;
    } cases[] = {
#define PRIV_DENY_CASE(token) {.id = __KSYS_PRIV_##token, .name = #token}
        PRIV_DENY_CASE(MMAP_PHYS_USER),
        PRIV_DENY_CASE(TRACE),
        PRIV_DENY_CASE(CLOCK_START),
        PRIV_DENY_CASE(PROCESS_CREATE),
        PRIV_DENY_CASE(THREAD_CTL),
        PRIV_DENY_CASE(PROC_REGISTER_SYSCHAN),
        PRIV_DENY_CASE(CHANNEL_HAS_RECEIVERS),
        PRIV_DENY_CASE(PA_GET_SIZES),
        PRIV_DENY_CASE(DEBUG_INJECT),
        PRIV_DENY_CASE(SOUL_STATS),
#undef PRIV_DENY_CASE
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        long rc = syscall_priv(cases[i].id, NULL);
        char detail[96];

        snprintf(detail, sizeof(detail), "%s missing cap must be EPERM",
                 cases[i].name);
        check(rc == -EPERM, detail,
              "unlisted process must not pass private-cap dispatch");
    }
}

/* The remote IPC paths of the kernel (a COF_NETCON connection, and a send
 * through one on behalf of a virtual thread) are for the process that owns
 * the remote IPC channel. A process without the IPC capability can neither
 * register that channel nor make such a connection, so it cannot reach them.
 */
static void test_netcon_refused(void)
{
    char detail[64];
    int chid, coid, err;

    chid = channel_create(RTMUX_FLG_CHF_NET_MSG);
    err = errno;
    snprintf(detail, sizeof(detail), "chid=%d errno=%d", chid,
             chid == -1 ? err : 0);
    check(chid == -1 && err == EPERM,
          "remote IPC channel is refused without the IPC capability", detail);
    if (chid != -1)
        (void) channel_destroy(chid);

    chid = channel_create(0);
    if (chid == -1) {
        test_fail("netcon refused", "channel_create");
        return;
    }
    coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL,
                          RTMUX_FLG_COF_NETCON);
    err = errno;
    snprintf(detail, sizeof(detail), "coid=%d errno=%d", coid,
             coid == -1 ? err : 0);
    check(coid == -1 && err == EINVAL,
          "NETCON connection is refused outside the remote IPC service",
          detail);
    if (coid != -1)
        (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
}

/* rtmux_spawn_cap (SPAWN_PROC_CAP) delivers a process capability over the child
 * to the parent in the spawn reply. The child fixture just exits; the parent
 * only checks it received a nonzero cap handle and the spawn still returns the
 * child pid. A plain spawn (no flag), exercised elsewhere, is unaffected.
 */
static void test_proc_cap_spawn(void)
{
    char *argv[] = {"syscall_testing", "--proc-cap-child", NULL};
    int fd_map[] = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO};
    struct inheritance inherit = {.flags = 0};
    uint64_t cap = 0;
    pid_t pid;
    int status;

    pid = rtmux_spawn_cap("/bin/syscall_testing", 3, fd_map, &inherit, argv,
                          NULL, &cap);
    check(pid > 0, "spawn with SPAWN_PROC_CAP returns a child pid",
          strerror(errno));
    check(cap != 0, "parent receives a process cap over the child",
          "the spawn reply must carry a minted process cap");
    /* Reap by the returned pid: this also proves the pid is the real child, not
     * a value clamped by the reply payload.
     */
    if (pid > 0)
        check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
                  WEXITSTATUS(status) == EXIT_SUCCESS,
              "proc-cap child reaps by the reply-carried pid",
              "the pid returned with the cap must identify the real child");
}

/* A held process cap authorizes cross-process thread create. The parent spawns
 * a child with rtmux_spawn_cap (so it holds a MAKE_THREAD cap over the child),
 * keeps the child alive on a named semaphore, then creates a thread in it. A
 * deliberately tiny stack makes thread_create fail with EINVAL after the
 * authority gate, so no real cross-process thread runs; the point is that the
 * result is EINVAL (past the gate) and not EPERM (denied). The mirror deny
 * case, a caller with neither the priv cap nor a process cap, is
 * test_capgate_cross_process_thread_denied above.
 */
static void test_proc_cap_thread_authorized(void)
{
    char *argv[] = {"syscall_testing", "--proc-cap-hold", NULL};
    int fd_map[] = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO};
    struct inheritance inherit = {.flags = 0};
    /* The kernel copies the attr in this caller's context, so a stack object
     * is fine: the target's address space is never consulted.
     */
    struct _thread_attr tattr = {.stackaddr = (void *) 1, .stacksize = 1};
    uint64_t cap = 0;
    sem_t *ready, *release;
    pid_t pid;
    int status, rc;

    /* Clear any stale state a crashed prior run may have left, so the counts
     * start at zero and the ready/release handshake is not pre-satisfied.
     */
    (void) sem_unlink("/proccap-ready");
    (void) sem_unlink("/proccap-release");
    ready = sem_open("/proccap-ready", O_CREAT, 0600, 0);
    release = sem_open("/proccap-release", O_CREAT, 0600, 0);
    if (ready == SEM_FAILED || release == SEM_FAILED) {
        test_fail("proc-cap thread sem_open", strerror(errno));
        return;
    }

    pid = rtmux_spawn_cap("/bin/syscall_testing", 3, fd_map, &inherit, argv,
                          NULL, &cap);
    if (pid <= 0 || cap == 0) {
        test_fail("proc-cap thread spawn", strerror(errno));
        sem_close(ready);
        sem_close(release);
        sem_unlink("/proccap-ready");
        sem_unlink("/proccap-release");
        return;
    }

    /* Wait until the child is alive and blocked, so it is a live target. */
    sem_wait(ready);

    errno = 0;
    rc = __thread_create((int) pid, (void *) capgate_thread_stub, NULL, &tattr);
    {
        char why[64];

        /* Past the gate, and the errno is the caller's attr verdict: the tiny
         * stack is EINVAL.
         */
        snprintf(why, sizeof why, "rc=%d errno=%d (want -1/EINVAL)", rc, errno);
        check(rc == -1 && errno == EINVAL,
              "process-cap holder passes the cross-process thread-create gate",
              why);
    }

    /* The unsupported-scope bit outranks the stack check, in any target. */
    tattr.flags = PTHREAD_SCOPE_PROCESS;
    errno = 0;
    rc = __thread_create((int) pid, (void *) capgate_thread_stub, NULL, &tattr);
    {
        char why[64];

        snprintf(why, sizeof why, "rc=%d errno=%d (want -1/ENOTSUP)", rc, errno);
        check(rc == -1 && errno == ENOTSUP,
              "cross-process thread-create validates the caller's attr",
              why);
    }

    sem_post(release);
    (void) waitpid(pid, &status, 0);
    sem_close(ready);
    sem_close(release);
    sem_unlink("/proccap-ready");
    sem_unlink("/proccap-release");
}

/* Reopen another process's descriptor through /proc/<pid>/fd/<n>. libc has no
 * key for a foreign connection, so roottask (servers/roottask/path/procfs.c)
 * mints one for the opener's thread and returns it in a message link. Only a
 * root-euid caller is admitted; the reopen cannot exceed the source's access;
 * two reopens in a row by one thread both work (each key is minted for one
 * link and the link is followed before the next open can start).
 */
static void test_procfs_foreign_reopen(void)
{
    char *argv[] = {"syscall_testing", "--proc-cap-hold", NULL};
    struct inheritance inherit = {.flags = 0};
    uint64_t cap = 0;
    sem_t *ready, *release;
    char path[64], buf[8];
    uid_t olduid = geteuid();
    int fd_map[4], nullfd, fd1, fd2, status;
    pid_t pid;

    nullfd = open("/dev/null", O_RDWR);
    (void) sem_unlink("/proccap-ready");
    (void) sem_unlink("/proccap-release");
    ready = sem_open("/proccap-ready", O_CREAT, 0600, 0);
    release = sem_open("/proccap-release", O_CREAT, 0600, 0);
    if (nullfd == -1 || ready == SEM_FAILED || release == SEM_FAILED) {
        test_fail("procfs foreign reopen setup", strerror(errno));
        return;
    }
    fd_map[0] = STDIN_FILENO;
    fd_map[1] = STDOUT_FILENO;
    fd_map[2] = STDERR_FILENO;
    fd_map[3] = nullfd;
    pid = rtmux_spawn_cap("/bin/syscall_testing", 4, fd_map, &inherit, argv,
                          NULL, &cap);
    if (pid <= 0) {
        test_fail("procfs foreign reopen spawn", strerror(errno));
        goto out;
    }
    sem_wait(ready);

    snprintf(path, sizeof path, "/proc/%d/fd/3", (int) pid);
    fd1 = open(path, O_RDWR);
    fd2 = open(path, O_RDONLY);
    check(fd1 != -1 && fd2 != -1 && write(fd1, "x", 1) == 1 &&
              read(fd2, buf, sizeof buf) == 0,
          "procfs_foreign_reopen_root: root reopens a foreign fd, twice in turn",
          strerror(errno));
    if (fd1 != -1)
        close(fd1);
    if (fd2 != -1)
        close(fd2);

    snprintf(path, sizeof path, "/proc/%d/fd/99", (int) pid);
    errno = 0;
    check(open(path, O_RDONLY) == -1 && errno == EBADF,
          "procfs_foreign_reopen_badfd: a closed foreign fd is EBADF", "");

    snprintf(path, sizeof path, "/proc/%d/fd/3", (int) pid);
    if (seteuid(1000) != 0) {
        test_fail("procfs_foreign_reopen_nonroot", "seteuid(1000)");
    } else {
        errno = 0;
        fd1 = open(path, O_RDONLY);
        check(fd1 == -1 && errno == EACCES,
              "procfs_foreign_reopen_nonroot: a non-root caller is EACCES", "");
        if (fd1 != -1)
            close(fd1);
        (void) seteuid(olduid);
    }

    sem_post(release);
    (void) waitpid(pid, &status, 0);
out:
    close(nullfd);
    sem_close(ready);
    sem_close(release);
    sem_unlink("/proccap-ready");
    sem_unlink("/proccap-release");
}

/* ---- _IO_DUP / _IO_OPENFD carry no ambient authority --------------------
 *
 * A dup or openfd of another process's handle is allowed only for the sender's
 * own connection, for roottask, or with a key the proc/path service minted for
 * that thread over those exact bytes. Matching uids (or a root sender) is not
 * possession of the handle.
 */

/* Model of the first (FNV-style) keygen, which was a bijection of its seed:
 * one (bytes, key) pair recovered the seed, after which keys for any other
 * target could be forged. Kept to prove the current keyed PRF resists that.
 */
static uint32_t old_keygen(const void *p, size_t n, uint32_t seed)
{
    const unsigned char *cp = p;
    uint32_t h = 0x811c9dc5u ^ seed;

    while (n--)
        h = (h ^ *cp++) * 0x01000193u;
    h ^= h >> 15;
    h *= 0x2c1b3c6du;
    h ^= h >> 12;
    return h ? h : 1;
}

static uint32_t inv_mul(uint32_t a)
{
    uint32_t x = a;

    for (int i = 0; i < 5; i++)
        x *= 2 - a * x;
    return x;
}

static uint32_t inv_xorshift(uint32_t y, int s)
{
    uint32_t x = y;

    for (int i = 0; i < 32 / s + 1; i++)
        x = y ^ (x >> s);
    return x;
}

static uint32_t old_recover_seed(const void *p, size_t n, uint32_t key)
{
    const unsigned char *cp = p;
    uint32_t h = inv_xorshift(key, 12);

    h *= inv_mul(0x2c1b3c6du);
    h = inv_xorshift(h, 15);
    while (n--)
        h = (h * inv_mul(0x01000193u)) ^ cp[n];
    return h ^ 0x811c9dc5u;
}

/* Send a dup and an openfd of the victim's handle with wrong keys (none, a
 * guess, and the checksum under thread key 0); each must be refused EACCES.
 * Returns nonzero if any was admitted.
 */
static int dup_attack_one(pid_t spid,
                          int chid,
                          int32_t scoid,
                          int32_t coid,
                          pid_t vpid,
                          int openfd_only)
{
    io_dup_t d;
    io_openfd_t o;
    int fd, bad = 0;

    fd = connect_attach(0, spid, chid, RTMUX_SIDE_CHANNEL, 0);
    if (fd == -1)
        return 1;
    for (int n = 0; n < (openfd_only ? 0 : 3); n++) {
        memset(&d, 0, sizeof d);
        d.i.type = _IO_DUP;
        d.i.combine_len = sizeof d.i;
        d.i.info.pid = vpid;
        d.i.info.chid = chid;
        d.i.info.scoid = scoid;
        d.i.info.coid = coid;
        d.i.key = n == 0 ? 0
                         : n == 1 ? 0x5eed1234u
                                  : old_keygen(&d, offsetof(struct _io_dup, key), 0);
        errno = 0;
        if (msg_send(fd, &d.i, sizeof d.i, 0, 0) != -1 || errno != EACCES) {
            printf("dup attack %d not refused (errno %d)\n", n, errno);
            bad = 1;
        }
    }
    memset(&o, 0, sizeof o);
    o.i.type = _IO_OPENFD;
    o.i.combine_len = sizeof o.i;
    o.i.ioflag = _IO_FLAG_RD | _IO_FLAG_WR;
    o.i.info.pid = vpid;
    o.i.info.chid = chid;
    o.i.info.scoid = scoid;
    o.i.info.coid = coid;
    errno = 0;
    if (msg_send(fd, &o.i, sizeof o.i, 0, 0) != -1 || errno != EACCES) {
        printf("openfd_foreign_pid not refused (errno %d)\n", errno);
        bad = 1;
    }
    (void) __connect_detach((uint64_t) fd);
    return bad;
}

/* Attacker fixture. argv: --dup-attack <same_uid|root|openfd> <victim pid> then
 * {server-pid chid scoid coid}... for each victim handle. It waits for the
 * parent to drop its own euid (so the old uid rules would have matched), then
 * exits 0 iff every attempt was refused.
 */
int capgate_child_dup_attack(int argc, char **argv)
{
    char c;
    int bad = 0;

    if (argc < 8 || (argc - 4) % 4 != 0)
        return EXIT_FAILURE;
    if (read(STDIN_FILENO, &c, 1) != 1)
        return EXIT_FAILURE;
    if (!strcmp(argv[2], "same_uid") && seteuid(1000) != 0)
        return EXIT_FAILURE;
    for (int i = 4; i + 3 < argc; i += 4)
        bad |= dup_attack_one((pid_t) atoi(argv[i]), atoi(argv[i + 1]),
                              (int32_t) atoi(argv[i + 2]),
                              (int32_t) atoi(argv[i + 3]),
                              (pid_t) atoi(argv[3]), !strcmp(argv[2], "openfd"));
    return bad ? EXIT_FAILURE : EXIT_SUCCESS;
}

/* Replay fixture: after loading, resend the loader's captured dup (bytes and
 * key, passed as hex) on inherited fd 3. The key was minted for the loader
 * thread, so this thread must be refused.
 */
int capgate_child_dup_replay(const char *hex)
{
    io_dup_t d;
    unsigned char *b = (unsigned char *) &d;

    if (strlen(hex) != 2 * sizeof d)
        return EXIT_FAILURE;
    for (size_t i = 0; i < sizeof d; i++) {
        char t[3] = {hex[2 * i], hex[2 * i + 1], 0};

        b[i] = (unsigned char) strtoul(t, NULL, 16);
    }
    errno = 0;
    if (msg_send(3, &d.i, sizeof d.i, 0, 0) == -1 && errno == EACCES)
        return EXIT_SUCCESS;
    return EXIT_FAILURE;
}

static int dup_victim_args(char **av, int n, int fd, char (*buf)[24])
{
    struct _server_info si;

    if (connect_server_info(0, (uint64_t) fd, &si) != fd)
        return n;
    snprintf(buf[0], 24, "%d", si.pid);
    snprintf(buf[1], 24, "%d", si.chid);
    snprintf(buf[2], 24, "%d", si.scoid);
    snprintf(buf[3], 24, "%d", si.coid);
    for (int i = 0; i < 4; i++)
        av[n++] = buf[i];
    return n;
}

/* Spawn the attacker as role (same_uid | root) against the victim fds while
 * the parent's euid is 1000, then restore.
 */
static void dup_attack_role(const char *role,
                            const char *name,
                            int fd1,
                            int fd2)
{
    char *argv[16] = {"syscall_testing", "--dup-attack", (char *) role};
    char vpid[24], b1[4][24], b2[4][24];
    int pfd[2], fd_map[3], n, status;
    struct inheritance inherit = {.flags = 0};
    uint64_t cap = 0;
    uid_t olduid = geteuid();
    pid_t pid;

    if (pipe(pfd) != 0) {
        test_fail(name, "pipe");
        return;
    }
    snprintf(vpid, sizeof vpid, "%d", (int) getpid());
    argv[3] = vpid;
    n = dup_victim_args(argv, 4, fd1, b1);
    n = dup_victim_args(argv, n, fd2, b2);
    argv[n] = NULL;
    fd_map[0] = pfd[0];
    fd_map[1] = STDOUT_FILENO;
    fd_map[2] = STDERR_FILENO;
    pid = rtmux_spawn_cap("/bin/syscall_testing", 3, fd_map, &inherit, argv,
                          NULL, &cap);
    if (pid <= 0) {
        test_fail(name, "spawn attacker");
        close(pfd[0]);
        close(pfd[1]);
        return;
    }
    if (seteuid(1000) != 0)
        test_fail(name, "seteuid(1000) for the victim");
    (void) write(pfd[1], "g", 1);
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
              WEXITSTATUS(status) == EXIT_SUCCESS,
          name, "dup/openfd of another process's handle must be EACCES");
    (void) seteuid(olduid);
    close(pfd[0]);
    close(pfd[1]);
}

struct dupsrv {
    int chid;
    io_dup_t cap;
    volatile int have, altered_rejected, verify_rc, calc_rc, alt_rc;
    volatile int forge_rejected, efault_rc, einval_rc;
    volatile int forge_rc;
    volatile unsigned forge_k2;
    volatile unsigned alt_k2;
    volatile int retire_rc;
    volatile unsigned retire_k2;
    /* Abandoned-load watch: after replying to the loader's dup, keep verifying
     * the same key against the same rcvid. OK (key accepted) turning into a
     * mismatch proves the loader's revoke scrambled its thread secret; the
     * thread vanishing first (ESRCH) proves nothing. watch arms one watch;
     * watch_done is set when it ends either way.
     */
    atomic_int watch, watch_done;
    volatile int watch_revoked, watch_gone;
};

/* Stand-in server for a parent fd: verifies each dup's key with msg_key_data
 * exactly as _ioserv_access does, from a process holding no IPC cap.
 */
static void *dupsrv_thread(void *arg)
{
    struct dupsrv *s = arg;

    for (;;) {
        io_dup_t m, alt;
        iov_t iov;
        unsigned k2 = ~0u, nk;
        int rcvid, rc, ok, watching, had;

        memset(&m, 0, sizeof m);
        if ((rcvid = msg_receive(s->chid, &m, sizeof m, NULL)) <= 0)
            continue;
        if (m.i.type == 0xFFFF) {
            (void) msg_error(rcvid, EOK);
            return NULL;
        }
        SETIOV(&iov, &m, offsetof(struct _io_dup, key));
        rc = msg_key_data_r(rcvid, RTMUX_KEYDATA_VERIFY, m.i.key, &k2, &iov, 1);
        ok = rc == EOK && k2 == 0;
        had = s->have;
        if (!s->have && ok) {
            s->verify_rc = rc;
            s->cap = m;
            alt = m;
            alt.i.info.coid ^= 1;
            SETIOV(&iov, &alt, offsetof(struct _io_dup, key));
            k2 = 0;
            s->alt_rc = msg_key_data_r(rcvid, RTMUX_KEYDATA_VERIFY, m.i.key,
                                       &k2, &iov, 1);
            s->alt_k2 = k2;
            s->altered_rejected = s->alt_rc == EOK && k2 != 0;
            s->calc_rc = msg_key_data_r(rcvid, RTMUX_KEYDATA_CALCULATE, 0, &nk,
                                        &iov, 1);
            /* Attack: invert the old hash from this pair to get a "seed",
             * then forge keys for a different target (and the same one).
             */
            {
                uint32_t seed = old_recover_seed(
                    &m, offsetof(struct _io_dup, key), m.i.key);
                unsigned f2 = 0;
                io_dup_t forged = alt;

                forged.i.key = old_keygen(&alt, offsetof(struct _io_dup, key),
                                          seed);
                SETIOV(&iov, &alt, offsetof(struct _io_dup, key));
                s->forge_rc = msg_key_data_r(rcvid, RTMUX_KEYDATA_VERIFY,
                                             forged.i.key, &f2, &iov, 1);
                s->forge_k2 = f2;
                s->forge_rejected = s->forge_rc == EOK && f2 != 0;
            }
            /* An unmapped part and an oversized part count fail closed. */
            {
                void *pg = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANON, NOFD, 0);
                iov_t bad[5];
                unsigned f4 = 0;

                if (pg != MAP_FAILED) {
                    munmap(pg, 4096);
                    SETIOV(&bad[0], pg, 64);
                    s->efault_rc = msg_key_data_r(
                        rcvid, RTMUX_KEYDATA_VERIFY, 1, &f4, bad, 1);
                }
                for (int b = 0; b < 5; b++)
                    SETIOV(&bad[b], &m, 8);
                s->einval_rc = msg_key_data_r(rcvid, RTMUX_KEYDATA_VERIFY, 1,
                                              &f4, bad, 5);
            }
            /* KEYDATA_MAX_FAILS wrong keys retire the secret: the correct
             * key then no longer verifies. The budget is per client thread
             * and is already partly spent: the altered-bytes and forged-key
             * probes above each counted one wrong key (the EFAULT and
             * EINVAL probes fail before counting), so the secret retires
             * before this loop ends. Looping the full constant keeps the
             * test independent of how many earlier probes count.
             */
            {
                unsigned r2 = 0;

                SETIOV(&iov, &m, offsetof(struct _io_dup, key));
                for (int b = 0; b < KEYDATA_MAX_FAILS; b++)
                    (void) msg_key_data_r(rcvid, RTMUX_KEYDATA_VERIFY,
                                          m.i.key ^ KEYDATA_WRONG_BITS, &r2, &iov, 1);
                r2 = 0;
                s->retire_rc = msg_key_data_r(rcvid, RTMUX_KEYDATA_VERIFY,
                                              m.i.key, &r2, &iov, 1);
                s->retire_k2 = r2;
            }
            s->have = 1;
        }
        /* The key just verified, so any later mismatch is the revoke. The
         * first verified dup's probes above retire its secret, which a watch
         * would mistake for the revoke, so only a later dup is watched.
         */
        watching = ok && had && atomic_exchange(&s->watch, 0);
        (void) msg_error(rcvid, ok ? EOK : EACCES);
        if (watching) {
            SETIOV(&iov, &m, offsetof(struct _io_dup, key));
            for (int n = 0; n < 50000 && !s->watch_revoked && !s->watch_gone;
                 n++) {
                unsigned w = 0;

                rc = msg_key_data_r(rcvid, RTMUX_KEYDATA_VERIFY, m.i.key, &w,
                                    &iov, 1);
                if (rc != EOK)
                    s->watch_gone = 1;
                else if (w != 0)
                    s->watch_revoked = 1;
                sched_yield();
            }
            atomic_store(&s->watch_done, 1);
        }
    }
}

static void test_dup_key_flow(void)
{
    struct dupsrv s;
    pthread_t th;
    char *argv_a[] = {"syscall_testing", "--proc-cap-child", NULL};
    char hex[2 * sizeof(io_dup_t) + 1];
    char *argv_b[] = {"syscall_testing", "--dup-replay-child", hex, NULL};
    int fd_map[4] = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO, -1};
    struct inheritance inherit = {.flags = 0};
    uint64_t cap = 0;
    io_dup_t f;
    int coid, status;
    pid_t pid;

    memset(&s, 0, sizeof s);
    if ((s.chid = channel_create(0)) == -1 ||
        (coid = connect_attach(0, getpid(), s.chid, 10, 0)) == -1 ||
        pthread_create(&th, NULL, dupsrv_thread, &s) != 0) {
        test_fail("dup key flow setup", strerror(errno));
        return;
    }
    fd_map[3] = coid;

    /* The loader sends the child's inherited dup with a minted key. */
    pid = rtmux_spawn_cap("/bin/syscall_testing", 4, fd_map, &inherit, argv_a,
                          NULL, &cap);
    check(pid > 0 && s.have, "spawn inheritance dup carries a verifiable key",
          "the loader's _IO_DUP must verify against its own thread key");
    if (pid > 0)
        (void) waitpid(pid, &status, 0);
    check(s.have && s.verify_rc == EOK,
          "msg_key_data VERIFY without the IPC cap returns EOK", "");
    snprintf(hex, sizeof hex,
             "calc=%d alt=%d efault=%d einval=%d forge=%d/%x", s.calc_rc,
             s.alt_rc, s.efault_rc, s.einval_rc, s.forge_rc, s.forge_k2);
    check(s.have && s.calc_rc == -EPERM,
          "msg_key_data CALCULATE without the IPC cap returns EPERM", hex);
    check(s.have && s.altered_rejected,
          "dup_altered_bytes: valid key over changed io_dup_t is refused", hex);

    check(s.have && s.retire_rc == EOK && s.retire_k2 != 0,
          "msg_key_data secret is retired after KEYDATA_MAX_FAILS wrong keys",
          "the correct key must stop verifying once the budget is spent");
    check(s.have && s.forge_rejected,
          "dup key forged by inverting the old hash from a minted pair is "
          "refused",
          hex);
    check(s.have && s.efault_rc == -EFAULT && s.einval_rc == -EINVAL,
          "msg_key_data unmapped part is refused, too many parts EINVAL", hex);

    if (s.have) {
        /* The key belongs to the loader thread; this thread must not pass. */
        errno = 0;
        check(msg_send(coid, &s.cap.i, sizeof s.cap.i, 0, 0) == -1 &&
                  errno == EACCES,
              "dup_wrong_thread: key minted for another thread is refused", "");
        f = s.cap;
        f.i.info.coid += 1;
        f.i.key = old_keygen(&f, offsetof(struct _io_dup, key), 0);
        errno = 0;
        check(msg_send(coid, &f.i, sizeof f.i, 0, 0) == -1 && errno == EACCES,
              "dup_unset_key: checksum under key 0 never verifies", "");

        for (size_t i = 0; i < sizeof s.cap; i++)
            snprintf(hex + 2 * i, 3, "%02x", ((unsigned char *) &s.cap)[i]);
        pid = rtmux_spawn_cap("/bin/syscall_testing", 4, fd_map, &inherit,
                              argv_b, NULL, &cap);
        check(pid > 0 && waitpid(pid, &status, 0) == pid &&
                  WIFEXITED(status) && WEXITSTATUS(status) == EXIT_SUCCESS,
              "dup_replay_after_load: captured key replayed post-load refused",
              "");
    }

    /* Abandoned load: fd 3 is inherited (the loader mints a key and sends the
     * dup), then the next listed fd is dead, so loader_fd fails and the loader
     * revokes its key (_PROC_SPAWN_FD_REVOKE) before exiting. The spawn must
     * fail with EBADF, and the proc service must stay usable afterwards.
     *
     * The revoke is a synchronous call the loader makes before it exits, but
     * the watcher polls, and the loader can revoke and exit between two of its
     * probes; it then sees only the exit, which is no evidence either way.
     * Retry the abandoned spawn until one watch sees the revoke: without the
     * revoke every attempt sees only the exit and the check still fails.
     */
    {
        int bad_map[5] = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO, coid,
                          0x7fff};
        int tries = 0, ebadf = 1, revoked = 0, gone = 0, timedout = 0;
        int bad_pid = 0, bad_errno = 0;

        while (tries < 8 && !revoked) {
            tries++;
            s.watch_revoked = s.watch_gone = 0;
            atomic_store(&s.watch_done, 0);
            errno = 0;
            atomic_store(&s.watch, 1);
            pid = rtmux_spawn("/bin/syscall_testing", 5, bad_map, &inherit,
                              argv_a, NULL);
            if (pid != -1 || errno != EBADF) {
                if (ebadf) {
                    bad_pid = pid;
                    bad_errno = errno;
                }
                ebadf = 0;
                if (pid > 0)
                    while (waitpid(pid, &status, 0) == -1 && errno == EINTR)
                        ;
            }
            if (!test_wait_flag(&s.watch_done, 1, 2000)) {
                atomic_store(&s.watch, 0);
                timedout = 1;
                break;
            }
            revoked = s.watch_revoked;
            gone += s.watch_gone;
        }
        snprintf(hex, sizeof hex, "pid=%d errno=%d", bad_pid, bad_errno);
        check(ebadf,
              "spawn_fd_abandon: a dead listed fd fails the spawn with EBADF",
              hex);
        snprintf(hex, sizeof hex, "tries=%d revoked=%d gone=%d timedout=%d",
                 tries, revoked, gone, timedout);
        check(revoked,
              "spawn_fd_abandon: the loader's revoke scrambles its minted key",
              hex);
        pid = rtmux_spawn_cap("/bin/syscall_testing", 4, fd_map, &inherit,
                              argv_a, NULL, &cap);
        check(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
                  WEXITSTATUS(status) == EXIT_SUCCESS,
              "spawn_fd_abandon: a spawn after the abandoned load still works",
              "");
    }

    memset(&f, 0, sizeof f);
    f.i.type = 0xFFFF;
    (void) msg_send(coid, &f.i, sizeof f.i, 0, 0);
    pthread_join(th, NULL);
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(s.chid);
}

/* The key service answers only a child's own loader: an ordinary process asking
 * for a key (or fd info) about its own or any other pid is refused.
 */
static void test_spawn_fd_not_loader(void)
{
    proc_spawn_fd_t m;
    struct _proc_spawn_fd_info ent;
    int32_t list = 0;
    iov_t siov[2], riov[2];
    int rc;

    memset(&m, 0, sizeof m);
    m.i.type = _PROC_SPAWN;
    m.i.subtype = _PROC_SPAWN_FD;
    m.i.flags = _PROC_SPAWN_FD_LIST;
    m.i.nfds = 1;
    m.i.ppid = getppid();
    SETIOV(siov + 0, &m.i, sizeof m.i);
    SETIOV(siov + 1, &list, sizeof list);
    SETIOV(riov + 0, &m.o, sizeof m.o);
    SETIOV(riov + 1, &ent, sizeof ent);
    errno = 0;
    rc = msg_sendv(ROOTTASK_COID, siov, 2, riov, 2);
    check(rc == -1 && errno == EACCES,
          "spawn_fd_not_loader: _PROC_SPAWN_FD from a non-loader is EACCES",
          "the key service must not mint or reveal fd info for non-loaders");
}

static void test_dup_ambient_authority(void)
{
    test_spawn_fd_not_loader();
    int nullfd = open("/dev/null", O_RDWR);
    int pfd[2];

    if (nullfd == -1 || pipe(pfd) != 0) {
        test_fail("dup ambient authority fixtures", strerror(errno));
        return;
    }
    /* The parent's euid becomes 1000 while a root attacker, and one that
     * dropped to 1000, each guess the parent's handles: both matched the old
     * uid rules. A third attacker sends only a foreign-pid _IO_OPENFD.
     */
    dup_attack_role("same_uid", "dup_guessed_scoid_same_uid", nullfd, pfd[0]);
    dup_attack_role("root", "dup_guessed_scoid_root", nullfd, pfd[0]);
    dup_attack_role("openfd", "openfd_foreign_pid", nullfd, pfd[0]);
    close(nullfd);
    close(pfd[0]);
    close(pfd[1]);
    test_dup_key_flow();
}

/* Native-cap reply parsing is opt-in by the client (RTMUX_TCTL_NATIVE_REPLY),
 * never inferred from the reply bytes. An in-process server replies with a
 * well-formed native header (nxfers > 0) naming an endpoint cap it holds. The
 * kernel rewrites xfers[0].id to the installed handle when it parses the reply,
 * so "bytes unchanged" proves the reply was treated as opaque data.
 */
#define NATREPLY_MAX 4096
#define NATREPLY_STOP 0xFFFFU

struct natreply_req {
    uint32_t len;
    uint32_t kind; /* 0: native header, 1: exec-crash bytes, 2: bad-version header */
};

static const unsigned char natreply_exec_prefix[8] = {0x13, 0x01, 0xb8, 0x00,
                                                      0x17, 0x00, 0x07, 0x00};

static void natreply_fill(unsigned char *buf,
                          uint32_t len,
                          uint32_t kind,
                          uint64_t cap)
{
    struct _io_native_hdr hdr;
    uint32_t n;

    memset(buf, 0xAB, len);
    if (kind == 1) {
        memcpy(buf, natreply_exec_prefix, len < 8 ? len : 8);
        return;
    }
    memset(&hdr, 0, sizeof hdr);
    hdr.msg.type = _IO_MSG;
    hdr.msg.protocol = _IOMSG_RTMUX_NATIVE;
    hdr.version = kind == 2 ? _IO_NATIVE_VERSION + 1 : _IO_NATIVE_VERSION;
    hdr.nxfers = 1;
    hdr.xfers[0].id = cap;
    hdr.xfers[0].rights = RTMUX_CAP_ENDPOINT_SEND;
    n = len < sizeof hdr ? len : (uint32_t) sizeof hdr;
    memcpy(buf, &hdr, n);
}

static uint64_t natreply_cap;
static int natreply_ctl_fail; /* thread_ctl(NATIVE_REPLY) calls that returned != 0 */

static void *natreply_server(void *arg)
{
    int chid = (int) (intptr_t) arg;
    static unsigned char out[NATREPLY_MAX];

    for (;;) {
        struct natreply_req req;
        struct _msg_info info;
        int rcvid = msg_receive(chid, &req, sizeof req, &info);

        if (rcvid == -1)
            return NULL;
        if (req.len == NATREPLY_STOP) {
            (void) msg_reply(rcvid, 0, NULL, 0);
            return NULL;
        }
        natreply_fill(out, req.len, req.kind, natreply_cap);
        (void) msg_reply(rcvid, 0, out, (int) req.len);
    }
}

/* Send one request; the reply lands in rbuf. */
static int natreply_call(int coid,
                         uint32_t len,
                         uint32_t kind,
                         int armed,
                         unsigned char *rbuf)
{
    struct natreply_req req = {.len = len, .kind = kind};
    int n;

    memset(rbuf, 0, NATREPLY_MAX);
    if (armed && thread_ctl(RTMUX_TCTL_NATIVE_REPLY, (void *) 1) != 0)
        natreply_ctl_fail++;
    n = msg_send(coid, &req, sizeof req, rbuf, len);
    if (armed && thread_ctl(RTMUX_TCTL_NATIVE_REPLY, (void *) 0) != 0)
        natreply_ctl_fail++;
    return n;
}

static void test_native_reply_opt_in(void)
{
    static const uint32_t sizes[] = {8, 100, sizeof(struct _io_native_hdr), 512,
                                     NATREPLY_MAX};
    static unsigned char want[NATREPLY_MAX], got[NATREPLY_MAX];
    struct _server_info info;
    pthread_t th;
    int chid, coid, n;
    char name[96];

    chid = channel_create(0);
    if (chid == -1) {
        test_fail("native-reply channel_create", strerror(errno));
        return;
    }
    coid = connect_attach(0, getpid(), chid, RTMUX_SIDE_CHANNEL, 0);
    memset(&info, 0, sizeof info);
    if (coid == -1 || connect_server_info(0, (uint64_t) coid, &info) != coid ||
        info.endpoint_cap == 0) {
        test_fail("native-reply connect", strerror(errno));
        goto out;
    }
    natreply_cap = info.endpoint_cap;
    if (pthread_create(&th, NULL, natreply_server, (void *) (intptr_t) chid)) {
        test_fail("native-reply server thread", "pthread_create");
        goto out;
    }

    /* (1) A non-opted-in client must receive a valid-looking native header
     * with nxfers > 0 byte for byte, at every reply size (short-buffer and
     * long-message paths), and gain no capability.
     */
    for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        uint32_t len = sizes[i];

        natreply_fill(want, len, 0, natreply_cap);
        n = natreply_call(coid, len, 0, 0, got);
        snprintf(name, sizeof name,
                 "native-looking reply to a plain request is data (%u bytes)",
                 len);
        check(n == 0 && memcmp(got, want, len) == 0, name,
              "reply bytes were altered: caps were parsed from the payload");
    }

    /* The earlier regression: a read reply that opens `13 01 b8 00 17 00 07
     * 00` (two instruction words) must arrive unchanged.
     */
    natreply_fill(want, 512, 1, natreply_cap);
    n = natreply_call(coid, 512, 1, 0, got);
    check(n == 0 && memcmp(got, want, 512) == 0,
          "512-byte reply opening 13 01 b8 00 17 00 07 00 arrives unchanged",
          "exec-image byte pattern was mangled");

    /* (2) An opted-in client still gets the caps: the kernel installs the cap
     * and rewrites the transfer id to the receiver's handle.
     */
    for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        uint32_t len = sizes[i];
        const struct _io_native_hdr *hdr = (const void *) got;

        if (len < sizeof(struct _io_native_hdr))
            continue;
        n = natreply_call(coid, len, 0, 1, got);
        snprintf(name, sizeof name,
                 "opted-in client still receives the native cap (%u bytes)",
                 len);
        check(n == 0 && hdr->nxfers == 1 && hdr->xfers[0].id != 0 &&
                  hdr->xfers[0].id != natreply_cap,
              name, "the transferred cap id was not installed/rewritten");
    }

    /* (3) An opted-in reply shorter than the header is plain data. */
    for (unsigned i = 0; i < 2; i++) {
        uint32_t len = sizes[i];

        natreply_fill(want, len, 0, natreply_cap);
        n = natreply_call(coid, len, 0, 1, got);
        snprintf(name, sizeof name,
                 "opted-in reply shorter than the header is data (%u bytes)",
                 len);
        check(n == 0 && memcmp(got, want, len) == 0, name,
              "short reply must pass through unparsed");
    }

    /* (4) An opted-in client whose reply opens like a native header but has a
     * wrong version is data: the look-alike must arrive byte for byte with no
     * cap installed (the kernel would rewrite xfers[0].id if it parsed it).
     */
    for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        uint32_t len = sizes[i];

        if (len < sizeof(struct _io_native_hdr))
            continue;
        natreply_fill(want, len, 2, natreply_cap);
        n = natreply_call(coid, len, 2, 1, got);
        snprintf(name, sizeof name,
                 "opted-in header look-alike with a bad version is data (%u bytes)",
                 len);
        check(n == 0 && memcmp(got, want, len) == 0, name,
              "a wrong-version native header was parsed or altered");
    }
    check(natreply_ctl_fail == 0,
          "thread_ctl(RTMUX_TCTL_NATIVE_REPLY) set and clear both return 0",
          "the opt-in call failed, so the opted-in cases above proved nothing");

    /* The opt-in is scoped to one request: it is clear again afterwards. */
    natreply_fill(want, 512, 0, natreply_cap);
    n = natreply_call(coid, 512, 0, 0, got);
    check(n == 0 && memcmp(got, want, 512) == 0,
          "opt-in does not leak into the next request",
          "a later plain request had its reply parsed");

    (void) natreply_call(coid, NATREPLY_STOP, 0, 0, got);
    pthread_join(th, NULL);
out:
    if (coid != -1)
        (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
}

/* A gating cap delegated to another process must die with its channel.
 *
 * The parent serves a private channel. A child connects, is handed the gating
 * cap of a gated global channel in a native reply, and proves the cap is live
 * twice: a connect to the gated chid succeeds, and the cap transfers back in a
 * native request. It then asks the parent to destroy the gated channel and
 * tries the transfer again, which must fail ESTALE: the destroy revoked the
 * child's copy. Destroy finds the child through the channel's holder record,
 * so a transfer that skipped the record would leave this copy live.
 */
enum gate_req_kind {
    GATE_REQ_GIVE = 1,
    GATE_REQ_CHECK,
    GATE_REQ_DESTROY,
    GATE_REQ_STOP,
    GATE_REQ_WAIT,
};

struct gate_req {
    struct _io_native_hdr hdr; /* native only for GATE_REQ_CHECK */
    uint32_t kind;
    uint32_t zero;
};

static void gate_native_hdr(struct _io_native_hdr *hdr, uint64_t cap)
{
    memset(hdr, 0, sizeof *hdr);
    hdr->msg.type = _IO_MSG;
    hdr->msg.protocol = _IOMSG_RTMUX_NATIVE;
    hdr->version = _IO_NATIVE_VERSION;
    hdr->nxfers = 1;
    hdr->xfers[0].id = cap;
    hdr->xfers[0].rights = RTMUX_CAP_ENDPOINT_SEND;
}

/* The most holders gate_record_case keeps waiting at once. */
#define GATE_RECORD_LIVE_MAX 12
#define GATE_RECORD_REAP_MS 60000 /* every holder exits well before this */

/* The parent's server: it hands out the gating cap of gchid, destroys gchid on
 * GATE_REQ_DESTROY, and on GATE_REQ_WAIT holds each waiter until want are in,
 * then destroys gchid and frees them all.
 */
struct gate_srv {
    int chid;
    int gchid;
    uint64_t gcap;
    unsigned want; /* GATE_REQ_WAIT holders to wait for before the destroy */
    unsigned nwait;
    int rcvids[GATE_RECORD_LIVE_MAX];
    int destroyed;
};

static void *gate_server(void *arg)
{
    struct gate_srv *gs = arg;

    for (;;) {
        struct gate_req req;
        struct _io_native_hdr out;
        int rcvid = msg_receive(gs->chid, &req, sizeof req, NULL);

        if (rcvid == -1)
            return NULL;
        switch (req.kind) {
        case GATE_REQ_GIVE:
            gate_native_hdr(&out, gs->gcap);
            (void) msg_reply(rcvid, 0, &out, sizeof out);
            break;
        case GATE_REQ_DESTROY:
            gs->destroyed = channel_destroy(gs->gchid) == 0;
            (void) msg_reply(rcvid, 0, NULL, 0);
            break;
        case GATE_REQ_WAIT:
            /* Hold every waiter until all are in, then destroy and free them,
             * so the destroy runs with every holder alive.
             */
            if (gs->nwait == GATE_RECORD_LIVE_MAX) {
                (void) msg_error(rcvid, ENOSPC);
                break;
            }
            gs->rcvids[gs->nwait++] = rcvid;
            if (gs->nwait == gs->want) {
                gs->destroyed = channel_destroy(gs->gchid) == 0;
                for (unsigned i = 0; i < gs->nwait; i++)
                    (void) msg_reply(gs->rcvids[i], 0, NULL, 0);
            }
            break;
        case GATE_REQ_STOP:
            (void) msg_reply(rcvid, 0, NULL, 0);
            return NULL;
        default:
            (void) msg_reply(rcvid, 0, NULL, 0);
            break;
        }
    }
}

static int gate_call(int coid, uint32_t kind, uint64_t cap, void *rbuf,
                     size_t rlen)
{
    struct gate_req req;

    memset(&req, 0, sizeof req);
    if (kind == GATE_REQ_CHECK)
        gate_native_hdr(&req.hdr, cap);
    req.kind = kind;
    return msg_send(coid, &req, sizeof req, rbuf, rlen);
}

/* Stop the server thread th and join it. With no connection to ask it (or its
 * channel already gone), destroying its channel fails its receive instead, so
 * the join cannot hang.
 */
static void gate_server_stop(struct gate_srv *gs, pthread_t th)
{
    int coid = gs->chid == -1 ? -1 : connect_attach(0, getpid(), gs->chid, RTMUX_SIDE_CHANNEL, 0);

    if (coid != -1) {
        (void) gate_call(coid, GATE_REQ_STOP, 0, NULL, 0);
        (void) __connect_detach((uint64_t) coid);
    } else if (gs->chid != -1) {
        (void) channel_destroy(gs->chid);
        gs->chid = -1;
    }
    pthread_join(th, NULL);
}

/* Spawn a child of the server gs: --capgate-holder, or with mode
 * --capgate-record in that mode. posix_spawn's result, the child in *pid.
 */
static int gate_spawn(const struct gate_srv *gs, const char *mode, pid_t *pid)
{
    char pid_str[24], chid_str[24], gchid_str[24];
    char *argv[] = {"syscall_testing",
                    mode ? "--capgate-record" : "--capgate-holder",
                    pid_str,
                    chid_str,
                    gchid_str,
                    (char *) mode,
                    NULL};

    snprintf(pid_str, sizeof pid_str, "%d", (int) getpid());
    snprintf(chid_str, sizeof chid_str, "%d", gs->chid);
    snprintf(gchid_str, sizeof gchid_str, "%d", gs->gchid);
    return posix_spawn(pid, "/bin/syscall_testing", NULL, NULL, argv, NULL);
}

/* What a child of the server holds once it has taken the gating cap. */
struct gate_child {
    pid_t ppid;
    int gchid;
    int coid; /* to the server's channel */
    uint64_t cap;
};

/* A child's first steps, from its <pid> <chid> <gated chid> arguments: connect
 * to the server, take the gating cap in a native reply, and prove it live (a
 * connect to the gated chid succeeds, and the cap transfers back). 0, or the
 * exit status (10 to 14) of the step that failed.
 */
static int gate_child_take(const char *pid_arg,
                           const char *chid_arg,
                           const char *gchid_arg,
                           struct gate_child *gc)
{
    struct _io_native_hdr hdr;
    int gcoid, rc;

    gc->ppid = (pid_t) strtol(pid_arg, NULL, 0);
    gc->gchid = (int) strtol(gchid_arg, NULL, 0);
    gc->coid = connect_attach(0, gc->ppid, (int) strtol(chid_arg, NULL, 0), RTMUX_SIDE_CHANNEL, 0);
    if (gc->coid == -1)
        return 10;
    memset(&hdr, 0, sizeof hdr);
    if (thread_ctl(RTMUX_TCTL_NATIVE_REPLY, (void *) 1) != 0)
        return 11;
    rc = gate_call(gc->coid, GATE_REQ_GIVE, 0, &hdr, sizeof hdr);
    (void) thread_ctl(RTMUX_TCTL_NATIVE_REPLY, (void *) 0);
    if (rc != 0 || hdr.nxfers != 1 || hdr.xfers[0].id == 0)
        return 12;
    gc->cap = hdr.xfers[0].id;

    gcoid = connect_attach(0, gc->ppid, gc->gchid, RTMUX_SIDE_CHANNEL, 0);
    if (gcoid == -1)
        return 13; /* the delegated cap must admit the connect */
    (void) __connect_detach((uint64_t) gcoid);
    if (gate_call(gc->coid, GATE_REQ_CHECK, gc->cap, NULL, 0) != 0)
        return 14; /* the live cap must transfer */
    return 0;
}

/* syscall_testing --capgate-holder <pid> <chid> <gated chid>: exit 0 iff the
 * delegated cap works before the destroy and is revoked after it.
 */
int capgate_child_holder(const char *pid_arg, const char *chid_arg, const char *gchid_arg)
{
    struct gate_child gc;
    int rc = gate_child_take(pid_arg, chid_arg, gchid_arg, &gc);

    if (rc)
        return rc;
    if (gate_call(gc.coid, GATE_REQ_DESTROY, 0, NULL, 0) != 0)
        return 15;
    errno = 0;
    if (gate_call(gc.coid, GATE_REQ_CHECK, gc.cap, NULL, 0) != -1 || errno != ESTALE)
        return 16; /* the destroy must have revoked this copy */
    (void) __connect_detach((uint64_t) gc.coid);
    return 0;
}

static void test_capgate_delegated_revoked(void)
{
    struct gate_srv gs = {.chid = -1, .gchid = -1};
    char detail[48];
    pthread_t th;
    pid_t pid;
    int status = 0, rc;

    gs.gchid = channel_create_cap(0, &gs.gcap);
    gs.chid = channel_create(0);
    if (gs.gchid == -1 || gs.chid == -1) {
        test_fail("delegated gate fixture", strerror(errno));
        goto out;
    }
    if (pthread_create(&th, NULL, gate_server, &gs)) {
        test_fail("delegated gate fixture", "pthread_create");
        goto out;
    }
    rc = gate_spawn(&gs, NULL, &pid);
    if (rc == EOK && test_waitpid(pid, &status) != pid)
        status = -1;
    gate_server_stop(&gs, th);

    /* gs.destroyed is the server thread's: read it only after the join. */
    snprintf(detail, sizeof detail, "spawn %d, child status %#x", rc, status);
    check(rc == EOK && WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
              gs.destroyed,
          "a delegated gating cap is revoked when its channel is destroyed",
          detail);
out:
    if (gs.chid != -1)
        (void) channel_destroy(gs.chid);
    if (gs.gchid != -1 && !gs.destroyed)
        (void) channel_destroy(gs.gchid);
}

/* syscall_testing --capgate-record <pid> <chid> <gated chid> <e|w>: take the
 * gating cap and prove it live; then exit (e), or wait for the destroy and
 * prove it revoked (w). Exit 0 on success.
 */
int capgate_child_record(const char *pid_arg,
                         const char *chid_arg,
                         const char *gchid_arg,
                         const char *mode)
{
    struct gate_child gc;
    int gcoid, rc = gate_child_take(pid_arg, chid_arg, gchid_arg, &gc);

    if (rc)
        return rc;
    if (mode[0] == 'e')
        return 0;

    if (gate_call(gc.coid, GATE_REQ_WAIT, 0, NULL, 0) != 0)
        return 15;
    errno = 0;
    if (gate_call(gc.coid, GATE_REQ_CHECK, gc.cap, NULL, 0) != -1 || errno != ESTALE)
        return 16; /* the destroy must have revoked this copy */
    gcoid = connect_attach(0, gc.ppid, gc.gchid, RTMUX_SIDE_CHANNEL, 0);
    if (gcoid != -1) {
        (void) __connect_detach((uint64_t) gcoid);
        return 17;
    }
    (void) __connect_detach((uint64_t) gc.coid);
    return 0;
}

/* The holder record over many processes. A server hands the gating cap of a
 * gated global channel to child processes; every child proves its copy live (a
 * connect to the gated chid, and the cap transfers back). With ten live holders
 * and the creator the record overflows, and channel.gate_overflows counts it;
 * with eight holders that exit first, the record drops them when it fills, so
 * two more live ones fit and nothing overflows. Either way the destroy must
 * revoke the copy of every live holder: its transfer fails ESTALE and its
 * connect to the chid fails.
 *
 * Spawn nexit holders that exit, one at a time, then nlive that wait for the
 * destroy; report whether every child succeeded and how far
 * channel.gate_overflows moved.
 */
static void gate_record_case(const char *name,
                             unsigned nexit,
                             unsigned nlive,
                             long want_overflows)
{
    struct gate_srv gs = {.chid = -1, .gchid = -1, .want = nlive};
    pid_t pids[GATE_RECORD_LIVE_MAX];
    char detail[160], stuck[48] = "";
    unsigned bad = 0, spawned = 0;
    long before, after;
    pthread_t th;
    int status;

    before = kstats_value("channel.gate_overflows");
    gs.gchid = channel_create_cap(0, &gs.gcap);
    gs.chid = channel_create(0);
    if (gs.gchid == -1 || gs.chid == -1) {
        test_fail(name, strerror(errno));
        goto out;
    }
    if (pthread_create(&th, NULL, gate_server, &gs)) {
        test_fail(name, "pthread_create");
        goto out;
    }
    for (unsigned i = 0; i < nexit; i++) {
        pid_t pid;

        status = -1;
        if (gate_spawn(&gs, "e", &pid) != EOK || test_waitpid(pid, &status) != pid ||
            !WIFEXITED(status) || WEXITSTATUS(status) != 0)
            bad++;
    }
    for (unsigned i = 0; i < nlive; i++) {
        if (gate_spawn(&gs, "w", &pids[i]) != EOK)
            break;
        spawned++;
    }
    if (spawned < nlive) {
        /* The waiters already in would wait for the missing ones forever;
         * destroying the server's channel fails their sends and its receive.
         */
        bad += nlive - spawned;
        (void) channel_destroy(gs.chid);
        gs.chid = -1;
    }
    /* A waiter that fails before it reaches GATE_REQ_WAIT leaves the others
     * waiting for it forever: on the first failure, destroy the server's
     * channel as above, so the rest fail their sends instead of hanging. A
     * holder that still has not exited after GATE_RECORD_REAP_MS fails the
     * case with its pid and is killed, so one stuck holder cannot hang the
     * suite.
     */
    {
        int reaped[GATE_RECORD_LIVE_MAX] = {0};
        unsigned left = spawned;
        struct timespec t0;

        (void) clock_gettime(CLOCK_MONOTONIC, &t0);
        while (left > 0) {
            if (ms_since(&t0) > GATE_RECORD_REAP_MS) {
                /* Kill every stuck holder and fail the server's channel first,
                 * then reap within a bound: a holder whose teardown never ends
                 * must not hang the suite either.
                 */
                for (unsigned i = 0; i < spawned; i++) {
                    if (reaped[i])
                        continue;
                    size_t n = strlen(stuck);

                    snprintf(stuck + n, sizeof stuck - n, " stuck %d",
                             (int) pids[i]);
                    (void) kill(pids[i], SIGKILL);
                    bad++;
                }
                if (gs.chid != -1) {
                    (void) channel_destroy(gs.chid);
                    gs.chid = -1;
                }
                (void) clock_gettime(CLOCK_MONOTONIC, &t0);
                while (left > 0 && ms_since(&t0) < GATE_RECORD_REAP_MS) {
                    for (unsigned i = 0; i < spawned; i++) {
                        if (!reaped[i] &&
                            waitpid(pids[i], &status, WNOHANG) == pids[i]) {
                            reaped[i] = 1;
                            left--;
                        }
                    }
                    if (left > 0)
                        sleep_ms(10);
                }
                break;
            }
            for (unsigned i = 0; i < spawned; i++) {
                pid_t got;
                int failed;

                if (reaped[i])
                    continue;
                status = -1;
                got = waitpid(pids[i], &status, WNOHANG);
                if (got == 0 || (got == -1 && errno == EINTR))
                    continue;
                reaped[i] = 1;
                left--;
                failed = got != pids[i] || !WIFEXITED(status) || WEXITSTATUS(status) != 0;
                bad += (unsigned) failed;
                if (failed && left > 0 && gs.chid != -1) {
                    (void) channel_destroy(gs.chid);
                    gs.chid = -1;
                }
            }
            if (left > 0)
                sleep_ms(10);
        }
    }
    gate_server_stop(&gs, th);

    after = kstats_value("channel.gate_overflows");
    snprintf(detail, sizeof detail,
             "%u failed of %u, gate_overflows %ld -> %ld (want +%ld)%s", bad,
             nexit + nlive, before, after, want_overflows, stuck);
    check(bad == 0 && gs.destroyed && before >= 0 &&
              after - before == want_overflows,
          name, detail);
out:
    if (gs.chid != -1)
        (void) channel_destroy(gs.chid);
    if (gs.gchid != -1 && !gs.destroyed)
        (void) channel_destroy(gs.gchid);
}

static void test_capgate_holder_record(void)
{
    gate_record_case(
        "ten live holders overflow the gate record and are all "
        "revoked",
        0, 10, 1);
    gate_record_case("holders that exit are dropped from a full gate record", 8,
                     2, 0);
}

/* One table over every kcall argument that carries flags, options or a
 * reserved field. Each undefined bit, set alone, must fail with EINVAL and
 * leave every /sys/kstats object count as it was; the call with no undefined
 * bit must not fail with EINVAL, so the rejection is the bit's doing. A call
 * returns 0 or an errno, and undoes whatever it made when it succeeds,
 * returning FLAG_CLEANUP_FAILED if that fails.
 * Enumerated operands (message key operations, thread_ctl commands) are tested
 * by value elsewhere.
 */
#define FLAG_CLEANUP_FAILED (-1)

struct flag_souls {
    long used[KSTAT_SOUL_COUNT];
};

struct flag_row {
    const char *name;
    uint32_t defined;
    int (*call)(uint32_t bits);
    bool (*undo)(void); /* after the counts are read, if set */
};

static struct {
    int chid, coid, timer;
} flag_fx = {-1, -1, -1};

/* One numeric value for each pool KSTAT_SOUL_LIST names, or false. */
static bool flag_souls_read(struct flag_souls *s)
{
    static const char *const names[KSTAT_SOUL_COUNT] = {
#define FLAG_SOUL_NAME(name, var) [KSTAT_SOUL_##name] = #name,
        KSTAT_SOUL_LIST(FLAG_SOUL_NAME)
#undef FLAG_SOUL_NAME
    };
    static char buf[32768];
    char key[48], *p, *end;

    if (kstats_read_all(buf, sizeof buf) < 0)
        return false;
    for (unsigned i = 0; i < KSTAT_SOUL_COUNT; ++i) {
        snprintf(key, sizeof key, "soul.%s.used=", names[i]);
        p = strstr(buf, key);
        if (!p || (p != buf && p[-1] != '\n') || strstr(p + 1, key))
            return false; /* missing, not at a line start, or twice */
        p += strlen(key);
        if (*p < '0' || *p > '9')
            return false;
        s->used[i] = strtol(p, &end, 10);
        if (s->used[i] > (long) UINT32_MAX || (*end && *end != '\n'))
            return false;
    }
    return true;
}

static bool flag_souls_equal(const struct flag_souls *a,
                             const struct flag_souls *b)
{
    return !memcmp(a->used, b->used, sizeof a->used);
}

/* Two equal reads in a row. Yields rather than sleeps between reads: a sleep
 * arms this thread's timeout timer, one of the counts being compared.
 */
static bool flag_souls_stable(struct flag_souls *s)
{
    struct flag_souls prev;

    if (!flag_souls_read(&prev))
        return false;
    for (unsigned i = 0; i < 20; ++i) {
        if (!flag_souls_read(s))
            return false;
        if (flag_souls_equal(s, &prev))
            return true;
        prev = *s;
        (void) sched_yield();
    }
    return false;
}

static int flag_errno(int rc)
{
    return rc < 0 ? errno : EOK;
}

static int flag_channel_create(uint32_t bits)
{
    int chid = channel_create(bits);

    if (chid == -1)
        return errno;
    return channel_destroy(chid) == -1 ? FLAG_CLEANUP_FAILED : EOK;
}

static int flag_attach(unsigned index, uint32_t bits)
{
    int coid = connect_attach(0, getpid(), flag_fx.chid, index, (int) bits);

    if (coid == -1)
        return errno;
    return __connect_detach((uint64_t) coid) == -1 ? FLAG_CLEANUP_FAILED : EOK;
}

static int flag_connect_attach(uint32_t bits)
{
    return flag_attach(RTMUX_SIDE_CHANNEL, bits);
}

static int flag_connect_index(uint32_t bits)
{
    return flag_attach(RTMUX_SIDE_CHANNEL | bits, 0);
}

static int flag_connect_mask(uint32_t bits)
{
    return flag_errno(connect_flags(0, (uint64_t) flag_fx.coid, bits, 0));
}

static int flag_connect_value(uint32_t bits)
{
    return flag_errno(connect_flags(0, (uint64_t) flag_fx.coid, 0, bits));
}

/* The low byte is the priority, and priority 0 is refused on its own, so
 * every probe carries priority 5: without it each one would fail for that.
 */
static int flag_notification(uint32_t bits)
{
    return flag_errno(
        msg_send_notification(flag_fx.coid, (int) (5U | bits), 42, 1));
}

/* Receive what a send queued, so the next refused send cannot fold into it
 * unseen. A short timeout ends the receive once the channel is empty.
 */
static bool flag_notification_drain(void)
{
    (void) test_drain_notifications(flag_fx.chid, 1000000, NULL);
    return errno == ETIMEDOUT;
}

static int flag_thread_create(uint32_t bits)
{
    pthread_attr_t attr;
    pthread_t tid;
    int rc;

    if ((rc = pthread_attr_init(&attr)) != EOK)
        return rc;
    attr.flags = (int) bits;
    rc = pthread_create(&tid, &attr, thread_attr_flag_worker, NULL);
    if (rc == EOK && pthread_join(tid, NULL) != EOK)
        rc = FLAG_CLEANUP_FAILED;
    (void) pthread_attr_destroy(&attr);
    return rc;
}

static int flag_intr_attach_thread(uint32_t bits)
{
    int id = interrupt_attach_thread(0, bits);

    if (id == -1)
        return errno;
    return interrupt_detach(id) == -1 ? FLAG_CLEANUP_FAILED : EOK;
}

static int flag_intr_attach_event(uint32_t bits)
{
    struct sigevent ev = {0};
    int id;

    SIGEV_NONE_INIT(&ev);
    if ((id = __interrupt_attach_event(0, &ev, bits)) == -1)
        return errno;
    return interrupt_detach(id) == -1 ? FLAG_CLEANUP_FAILED : EOK;
}

/* A timeout makes the wait return ENOTSUP, not block, once past the flags. */
static int flag_interrupt_wait(uint32_t bits)
{
    uint64_t timeout = 1;

    return flag_errno(interrupt_wait((int) bits, &timeout));
}

static int flag_sync_create(uint32_t bits)
{
    sync_attr_t attr = {.flags = bits,
                        .protocol = PTHREAD_PRIO_NONE};
    sync_t s = {0};

    if (sync_type_create(RTMUX_SYNC_MUTEX_FREE, &s, &attr) == -1)
        return errno;
    return __sync_destroy(&s) == -1 ? FLAG_CLEANUP_FAILED : EOK;
}

static int flag_clock_period(uint32_t bits)
{
    struct _clockperiod old;

    return flag_errno(__clock_period(CLOCK_REALTIME, NULL, &old, (int) bits));
}

static int flag_timer_create(uint32_t bits)
{
    struct sigevent ev = {.sigev_notify = (int) (SIGEV_NONE | bits)};
    int id = __timer_create(CLOCK_MONOTONIC, &ev);

    if (id == -1)
        return errno;
    return __timer_destroy((timer_t) id) == -1 ? FLAG_CLEANUP_FAILED : EOK;
}

static int flag_timer_settime(uint32_t bits)
{
    struct _itimer value = {0};

    return flag_errno(
        __timer_settime((timer_t) flag_fx.timer, (int) bits, &value, NULL));
}

static int flag_timer_info(uint32_t bits)
{
    return flag_errno(__timer_info(0, (timer_t) flag_fx.timer, (int) bits, NULL));
}

/* The timeout rows leave what they armed until the counts are read, so a
 * timer a refused call allocated stays visible.
 */
static bool flag_timeout_clear(void)
{
    return __timer_timeout(CLOCK_MONOTONIC, 0, NULL, NULL, NULL) >= 0;
}

static int flag_timer_timeout(uint32_t bits)
{
    uint64_t ns = 1;

    return flag_errno(
        __timer_timeout(CLOCK_MONOTONIC, (int) bits, NULL, &ns, NULL));
}

static int flag_timeout_event(uint32_t bits)
{
    struct sigevent ev = {.sigev_notify = (int) bits};
    uint64_t ns = 10000000000ULL;

    return flag_errno(__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE,
                                      &ev, &ns, NULL));
}

/* The invalid receive ID makes a valid call fail with ESRCH. */
static int flag_readiov(uint32_t bits)
{
    struct iovec part = {0};

    return flag_errno(msg_readiov(-1, &part, 1, 0, (int) bits, NULL));
}

/* Private calls, run by a child that fault injection gives the capabilities.
 * Each names a missing pid, so a call that got past its flags would fail with
 * ESRCH and change nothing.
 */
struct proc_flags_test_args {
    pid_t pid;
    uint32_t flags_set, flags_clear, flags_after;
};
_Static_assert(offsetof(struct proc_flags_test_args, flags_after) == 12 &&
                   sizeof(struct proc_flags_test_args) == 16,
               "process flags call ABI layout changed");

static int flag_priv(int id, void *args)
{
    long rc = syscall_priv(id, args);

    return rc < 0 ? (int) -rc : EOK;
}

static int flag_debug_attach(uint32_t bits)
{
    long rc = debug_attach_call(DEBUG_ATTACH_NO_PID, bits);

    if (rc == 0)
        return debug_detach_call(DEBUG_ATTACH_NO_PID) != 0 ? FLAG_CLEANUP_FAILED
                                                           : EOK;
    return (int) -rc;
}

static int flag_proc_set(uint32_t bits)
{
    return flag_priv(__KSYS_PRIV_PROC_FLAGS_OP,
                     &(struct proc_flags_test_args){
                         .pid = DEBUG_ATTACH_NO_PID, .flags_set = bits});
}

static int flag_proc_clear(uint32_t bits)
{
    return flag_priv(__KSYS_PRIV_PROC_FLAGS_OP,
                     &(struct proc_flags_test_args){
                         .pid = DEBUG_ATTACH_NO_PID, .flags_clear = bits});
}

static int flag_pa_sizes(uint32_t bits)
{
    return flag_priv(__KSYS_PRIV_PA_GET_SIZES,
                     &(struct pa_sizes_test_args){.flags = bits});
}

static const struct flag_row flag_public_rows[] = {
    {"channel_create flags", RTMUX_FLG_CHF_ALL, flag_channel_create},
    {"connect_attach flags", RTMUX_CONNECT_ATTACH_FLAGS_ALL,
     flag_connect_attach},
    {"connect_attach side-channel index", RTMUX_SIDE_CHANNEL,
     flag_connect_index},
    {"connect_flags mask", RTMUX_CONNECT_FLAGS_ALL, flag_connect_mask},
    {"connect_flags value", RTMUX_CONNECT_FLAGS_ALL, flag_connect_value},
    {"notification priority", RTMUX_NOTIFICATION_PRIORITY_ALL,
     flag_notification, flag_notification_drain},
    {"thread_create attribute flags", PTHREAD_ATTR_FLAGS_ALL,
     flag_thread_create},
    {"interrupt_attach_thread flags", RTMUX_INTR_FLAGS_ALL,
     flag_intr_attach_thread},
    {"interrupt_attach_event flags", RTMUX_INTR_FLAGS_ALL,
     flag_intr_attach_event},
    {"interrupt_wait flags", RTMUX_INTR_WAIT_FLAGS_ALL, flag_interrupt_wait},
    {"sync_create attribute flags", RTMUX_SYNC_ATTR_FLAGS_ALL,
     flag_sync_create},
    {"clock_period reserved", 0, flag_clock_period},
    {"timer_create notify", SIGEV_TYPE_MASK | SIGEV_FLAG_CRITICAL,
     flag_timer_create},
    {"timer_settime flags", (uint32_t) TIMER_ABSTIME, flag_timer_settime},
    {"timer_info flags", RTMUX_TIMER_INFO_FLAGS_ALL, flag_timer_info},
    {"timer_timeout flags", RTMUX_TIMEOUT_USER_STATES | (uint32_t) TIMER_ABSTIME,
     flag_timer_timeout, flag_timeout_clear},
    {"timer_timeout notify", SIGEV_TYPE_MASK | SIGEV_FLAG_CRITICAL,
     flag_timeout_event, flag_timeout_clear},
    {"msg_readiov flags", RTMUX_READIOV_FLAGS_ALL, flag_readiov},
};

static const struct flag_row flag_priv_rows[] = {
    {"debug attach flags", _DEBUG_FLAG_MASK, flag_debug_attach},
    {"process flags set", RTMUX_PRIV_PROC_FLAGS_SET, flag_proc_set},
    {"process flags clear", RTMUX_PRIV_PROC_FLAGS_CLEAR, flag_proc_clear},
    {"pa sizes flags", 1, flag_pa_sizes},
};

/* One call of row with bits, its counts read around it: *same is 1 if they
 * matched, 0 if they differed, -1 if they could not be read steadily. Returns
 * the call's result, or FLAG_CLEANUP_FAILED if its undo failed.
 */
static int flag_probe(const struct flag_row *row, uint32_t bits, int *same)
{
    struct flag_souls before, after;
    bool counted = flag_souls_stable(&before);
    int rc = row->call(bits);

    if (!counted || !flag_souls_stable(&after))
        *same = -1;
    else
        *same = flag_souls_equal(&after, &before);
    return row->undo && !row->undo() ? FLAG_CLEANUP_FAILED : rc;
}

/* Whether row rejects each undefined bit as the table says; detail gets the
 * first bit that does not. The counts are system-wide, and another process
 * can grow a pool for good (roottask's thread pool does) between the reads,
 * so a bit whose counts moved is probed up to three times and passes if one
 * probe leaves them alone: a call that keeps an object on every refusal still
 * fails, one that allocates once and then reuses it is not seen.
 */
static bool flag_row_check(const struct flag_row *row, char *detail,
                           size_t len)
{
    int same, rc = row->call(0);

    if (row->undo && !row->undo())
        rc = FLAG_CLEANUP_FAILED;
    if (rc == EINVAL || rc == FLAG_CLEANUP_FAILED) {
        snprintf(detail, len, "%s: %s", row->name,
                 rc == EINVAL ? "defined bits alone gave EINVAL"
                              : "cleanup failed");
        return false;
    }
    for (unsigned bit = 0; bit < 32; ++bit) {
        uint32_t flag = 1U << bit;

        if (flag & row->defined)
            continue;
        same = 0;
        for (unsigned probe = 0; probe < 3 && same != 1; ++probe) {
            if ((rc = flag_probe(row, flag, &same)) != EINVAL) {
                if (rc == FLAG_CLEANUP_FAILED)
                    snprintf(detail, len, "%s: bit %u cleanup failed",
                             row->name, bit);
                else
                    snprintf(detail, len, "%s: bit %u gave %d, not EINVAL",
                             row->name, bit, rc);
                return false;
            }
        }
        if (same != 1) {
            snprintf(detail, len, "%s: bit %u %s", row->name, bit,
                     same ? "left /sys/kstats unreadable or unsteady"
                          : "changed an object count");
            return false;
        }
    }
    return true;
}

/* Child fixture for test_kcall_flag_table: the private rows. Returns
 * EXIT_SUCCESS, TC_EXIT_SKIP without fault injection, 2 if a grant failed, or
 * 3 plus the index of the failing row.
 */
int capgate_child_flag_table(void)
{
    static const char *const grants[] = {"debug", "pa", "process"};
    char pidarg[16], detail[128];

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    for (size_t i = 0; i < sizeof grants / sizeof grants[0]; ++i)
        if (inject_run("grant-cap", pidarg, grants[i]) != 0)
            return 2;
    for (size_t i = 0; i < sizeof flag_priv_rows / sizeof flag_priv_rows[0];
         ++i) {
        if (!flag_row_check(&flag_priv_rows[i], detail, sizeof detail)) {
            printf("kcall flag table: %s\n", detail);
            return 3 + (int) i;
        }
    }
    return EXIT_SUCCESS;
}

void test_kcall_flag_table(void)
{
    struct sigevent ev = {0};
    char what[96], detail[128];
    bool clean = true;

    SIGEV_NONE_INIT(&ev);
    flag_fx.chid = channel_create(0);
    if (flag_fx.chid != -1)
        flag_fx.coid =
            connect_attach(0, getpid(), flag_fx.chid, RTMUX_SIDE_CHANNEL, 0);
    flag_fx.timer = __timer_create(CLOCK_MONOTONIC, &ev);
    if (flag_fx.coid == -1 || flag_fx.timer == -1) {
        test_fail("kcall flag table fixture",
                  "cannot create channel, connection and timer");
    } else {
        for (size_t i = 0;
             i < sizeof flag_public_rows / sizeof flag_public_rows[0]; ++i) {
            const struct flag_row *row = &flag_public_rows[i];

            detail[0] = '\0';
            snprintf(what, sizeof what, "%s reject each undefined bit",
                     row->name);
            check(flag_row_check(row, detail, sizeof detail), what, detail);
        }
    }
    if (flag_fx.timer != -1)
        clean &= __timer_destroy((timer_t) flag_fx.timer) == 0;
    if (flag_fx.coid != -1)
        clean &= __connect_detach((uint64_t) flag_fx.coid) == 0;
    if (flag_fx.chid != -1)
        clean &= channel_destroy(flag_fx.chid) == 0;
    flag_fx.chid = flag_fx.coid = flag_fx.timer = -1;
    check(clean, "kcall flag table fixture cleanup",
          "timer, connection or channel was not removed");
    test_kcall_flag_table_private(false);
}

/* The private rows, in a child; with require_private, a child that cannot
 * get its capabilities fails instead of skipping.
 */
void test_kcall_flag_table_private(bool require_private)
{
    char *argv[] = {"syscall_testing", "--flag-table-cap-child", NULL};
    char detail[128];
    int status, result, code;
    pid_t pid;

    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL)) {
        test_fail("kcall flag table private rows", "child did not start");
        return;
    }
    result = cap_child_reap(pid, &status);
    if (result != 1 || !WIFEXITED(status)) {
        test_fail("kcall flag table private rows",
                  result == 0    ? "child timed out"
                  : result == -1 ? "waitpid failed"
                  : result == -2 ? "killed child not reaped"
                                 : "child did not exit normally");
        return;
    }
    code = WEXITSTATUS(status);
    if (code == TC_EXIT_SKIP && !require_private) {
        test_skip("kcall flag table private rows",
                  "fault injection unavailable");
        return;
    }
    snprintf(detail, sizeof detail, "%s",
             code == TC_EXIT_SKIP ? "fault injection unavailable" :
             code == 2 ? "capability grant failed" :
             code >= 3 && (size_t) (code - 3) <
                              sizeof flag_priv_rows / sizeof flag_priv_rows[0]
                 ? flag_priv_rows[code - 3].name
                 : "child returned unexpected status");
    check(code == EXIT_SUCCESS,
          "private kcalls reject each undefined flag bit", detail);
}

/* MAP_PHYS over RAM: uncontained root without the physical memory authority is
 * refused every way of naming a frame.
 */
#define PHYS_SHM_NAME "/rtmux-capgate-phys"
#define PHYS_SHMCTL_ANON 0x1 /* SHMCTL_ANON: give the object anonymous memory */
#define PHYS_SHMCTL_PHYS 0x2 /* SHMCTL_PHYS: give the object physical memory */

/* The first asinfo entry called name, or NULL. */
static const struct asinfo_entry *phys_asinfo(const char *name)
{
    const struct asinfo_entry *as = SYSPAGE_ENTRY(asinfo);
    const char *strings = SYSPAGE_ENTRY(strings)->data;

    for (size_t i = 0; i < SYSPAGE_ENTRY_SIZE(asinfo) / sizeof *as; i++)
        if (!strcmp(strings + as[i].name, name))
            return &as[i];
    return NULL;
}

/* The first byte of the kernel image, or 0. */
static uint64_t phys_kernel_image(void)
{
    const struct asinfo_entry *as = phys_asinfo("kernel");

    return as ? as->start : 0;
}

/* The errno of mapping the page at pa with MAP_PHYS, or EOK. */
static int phys_try_map(uint64_t pa)
{
    size_t len = (size_t) getpagesize();
    void *p = mmap(NULL, len, PROT_READ, MAP_PHYS | MAP_SHARED, NOFD,
                   (off_t) pa);

    if (p == MAP_FAILED)
        return errno;
    (void) munmap(p, len);
    return EOK;
}

/* The errno of giving a shared memory object the page at pa, EOK when it was
 * given, or -1.
 */
static int phys_try_shmctl(uint64_t pa)
{
    devctl_mem_object obj = {.size = (uint64_t) getpagesize(),
                             .offset = (off64_t) pa,
                             .flags = PHYS_SHMCTL_PHYS};
    int fd, info = 0, rc;

    (void) shm_unlink(PHYS_SHM_NAME);
    fd = shm_open(PHYS_SHM_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd == -1)
        return -1;
    rc = devctl(fd, DEVCTL_MEM_OBJECT_SET, &obj, sizeof obj, &info);
    if (rc == EOK && info != 0)
        rc = -1;
    (void) close(fd);
    (void) shm_unlink(PHYS_SHM_NAME);
    return rc;
}

/* The errno of mapping, and of reading, the page at pa through /dev/mem. */
static void phys_try_devmem(uint64_t pa, int *map_err, int *read_err)
{
    size_t len = (size_t) getpagesize();
    char c;
    void *p;
    int fd = open("/dev/mem", O_RDONLY);

    *map_err = *read_err = -1;
    if (fd == -1)
        return;
    p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, (off_t) pa);
    *map_err = p == MAP_FAILED ? errno : EOK;
    if (p != MAP_FAILED)
        (void) munmap(p, len);
    *read_err = pread(fd, &c, 1, (off_t) pa) == -1 ? errno : EOK;
    (void) close(fd);
}

/* The errno of mapping the page at offset off of the typed memory pool name,
 * opened with tflag, EOK when it mapped, -1 when the fixture failed. The
 * mapping is of the descriptor itself, or with by_handle of a read-only memory
 * handle of it.
 */
static int phys_try_tymem(const char *name,
                          int tflag,
                          uint64_t off,
                          bool by_handle)
{
    size_t len = (size_t) getpagesize();
    uint64_t handle = 0;
    void *p;
    int err;
    int fd = posix_typed_mem_open(name, O_RDONLY, tflag);

    if (fd == -1)
        return errno == EPERM ? EPERM : -1;
    if (by_handle) {
        handle = memobj_handle_from_fd(fd, RTMUX_CAP_MEM_MAP_READ);
        if (handle == 0) {
            (void) close(fd);
            return -1;
        }
        p = mmap_handle(NULL, len, PROT_READ, MAP_SHARED, handle, (off_t) off);
    } else {
        p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, (off_t) off);
    }
    err = p == MAP_FAILED ? errno : EOK;
    if (p != MAP_FAILED)
        (void) munmap(p, len);
    if (handle)
        (void) memobj_handle_close(handle);
    (void) close(fd);
    return err;
}

/* Typed memory names physical addresses too, by offset: an allocatable mapping
 * and a mapping of a given range.
 */
static void phys_check_tymem_refused(const char *what, uint64_t pa)
{
    char name[96], detail[96];

    for (int by_handle = 0; by_handle < 2; by_handle++) {
        int allocatable = phys_try_tymem(
            "/memory", POSIX_TYPED_MEM_MAP_ALLOCATABLE, pa, by_handle);
        int given = phys_try_tymem("/memory", 0, pa, by_handle);

        snprintf(name, sizeof name, "typed memory %s over %s is refused",
                 by_handle ? "handle" : "descriptor", what);
        snprintf(detail, sizeof detail,
                 "pa %#llx errno allocatable %d given %d",
                 (unsigned long long) pa, allocatable, given);
        check(allocatable == EPERM && given == EPERM, name, detail);
    }
}

/* The physical address of a page this process has just given back, or 0. */
static uint64_t phys_free_frame(void)
{
    size_t len = (size_t) getpagesize();
    char *page = mmap(NULL, len, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANON, NOFD, 0);
    off_t pa = 0;

    if (page == MAP_FAILED)
        return 0;
    page[0] = 1;
    if (mem_offset(page, NOFD, len, &pa, NULL) != 0)
        pa = 0;
    (void) munmap(page, len);
    return (uint64_t) pa;
}

/* The errno of allocating a page from the typed memory pool name and mapping
 * it.
 */
static int phys_try_tymem_alloc(const char *name)
{
    return phys_try_tymem(name, POSIX_TYPED_MEM_ALLOCATE, 0, true);
}

/* --phys-nonroot: a user who is not root allocates from the system RAM pool,
 * but not from the pool over the boot ramdisk. Exit status: 0, 2 if the
 * identity or the system pool failed, 3 if the ramdisk pool was not refused
 * with EPERM.
 */
int phys_nonroot_child(void)
{
    int err;

    if (setuid(1000) != 0 || phys_try_tymem_alloc("/sysram") != EOK)
        return 2;
    err = phys_try_tymem_alloc("/ramdisk");
    if (err != EPERM) {
        printf("  INFO  non-root ramdisk pool allocation: errno %d\n", err);
        return 3;
    }
    return 0;
}

/* An entry of the kernel image, the FDT or the ramdisk ends with its last byte:
 * one past it can be the first of system RAM, which would make the pool over
 * the ramdisk a system RAM pool and put the image among the RAM a process may
 * be given. So none of the three reaches an entry of system RAM.
 */
static void phys_check_entry_extents(void)
{
    static const char *const names[] = {"kernel", "fdt", "ramdisk"};
    const struct asinfo_entry *as = SYSPAGE_ENTRY(asinfo);
    const char *strings = SYSPAGE_ENTRY(strings)->data;
    size_t count = SYSPAGE_ENTRY_SIZE(asinfo) / sizeof *as;
    char what[64], detail[96];

    for (size_t n = 0; n < sizeof names / sizeof *names; n++) {
        const struct asinfo_entry *entry = phys_asinfo(names[n]);
        const char *hit = NULL;

        if (!entry) {
            snprintf(what, sizeof what, "the %s entry exists", names[n]);
            check(strcmp(names[n], "ramdisk") != 0 &&
                      strcmp(names[n], "kernel") != 0,
                  what, "no entry");
            continue;
        }
        for (size_t i = 0; i < count; i++)
            if (!strcmp(strings + as[i].name, "sysram") &&
                as[i].start <= entry->end && as[i].end >= entry->start)
                hit = "sysram";
        snprintf(what, sizeof what, "the %s entry ends with its last byte",
                 names[n]);
        snprintf(detail, sizeof detail, "%#llx-%#llx",
                 (unsigned long long) entry->start,
                 (unsigned long long) entry->end);
        check(entry->end >= entry->start && !hit, what, detail);
    }
}

static void phys_check_pools(void)
{
    const char *name = "typed memory over a free frame is refused";
    char *argv[] = {"syscall_testing", "--phys-nonroot", NULL};
    uint64_t pa = phys_free_frame();
    char detail[64];
    int status = -1, err;
    pid_t pid;

    err = pa ? phys_try_tymem("/memory", 0, pa, false) : -1;
    snprintf(detail, sizeof detail, "pa %#llx errno %d",
             (unsigned long long) pa, err);
    check(err == EPERM, name, detail);

    phys_check_entry_extents();
    err = phys_try_tymem_alloc("/ramdisk");
    snprintf(detail, sizeof detail, "errno %d", err);
    check(err == EPERM, "a typed memory pool over RAM is refused", detail);

    name = "a typed memory pool over RAM is refused to a user";
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) ||
        !test_waitpid_ms(pid, &status, 20000) || !WIFEXITED(status)) {
        test_fail(name, "the user's process did not exit");
    } else {
        snprintf(detail, sizeof detail, "exit %d", WEXITSTATUS(status));
        check(WEXITSTATUS(status) == 0, name, detail);
    }
}

static void phys_check_refused(const char *what, uint64_t pa)
{
    char name[96], detail[96];
    int map, shm, devmap, devread;

    map = phys_try_map(pa);
    snprintf(name, sizeof name, "MAP_PHYS over %s is refused", what);
    snprintf(detail, sizeof detail, "pa %#llx errno %d",
             (unsigned long long) pa, map);
    check(map == EPERM, name, detail);

    shm = phys_try_shmctl(pa);
    snprintf(name, sizeof name, "SHMCTL_PHYS over %s is refused", what);
    snprintf(detail, sizeof detail, "pa %#llx errno %d",
             (unsigned long long) pa, shm);
    check(shm == EPERM, name, detail);

    phys_try_devmem(pa, &devmap, &devread);
    snprintf(name, sizeof name, "/dev/mem over %s is refused", what);
    snprintf(detail, sizeof detail, "pa %#llx map errno %d read errno %d",
             (unsigned long long) pa, devmap, devread);
    check(devmap == EPERM && devread == EPERM, name, detail);

    phys_check_tymem_refused(what, pa);
}

/* --phys-victim: write the physical address of a page of this process to
 * stdout, then keep it until stdin ends.
 */
int phys_victim_child(void)
{
    size_t len = (size_t) getpagesize();
    char *page = mmap(NULL, len, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANON, NOFD, 0);
    off_t pa = 0;
    char c;

    if (page == MAP_FAILED)
        return 1;
    page[0] = 1;
    if (mem_offset(page, NOFD, len, &pa, NULL) != 0 ||
        write(STDOUT_FILENO, &pa, sizeof pa) != sizeof pa)
        return 1;
    while (read(STDIN_FILENO, &c, 1) == 1)
        ;
    return 0;
}

/* --phys-holder KERNEL FRAME: a holder of the physical memory authority names
 * RAM, but not the kernel image into its own space. Exit status: 0,
 * TC_EXIT_SKIP without fault injection, 2 if the grant failed, 3 or 4 for the
 * image or the frame, 5 for the frame as typed memory.
 */
int phys_holder_child(const char *kernel, const char *frame)
{
    char pidarg[16];

    if (inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    snprintf(pidarg, sizeof pidarg, "%d", (int) getpid());
    if (inject_run("grant-cap", pidarg, "pa") != 0)
        return 2;
    if (phys_try_map(strtoull(kernel, NULL, 0)) != EINVAL)
        return 3;
    if (phys_try_map(strtoull(frame, NULL, 0)) != EOK)
        return 4;
    return phys_try_tymem("/memory", POSIX_TYPED_MEM_MAP_ALLOCATABLE,
                          strtoull(frame, NULL, 0), true) == EOK
               ? 0
               : 5;
}

/* Spawn the victim with its stdin and stdout on pipes.
 * Return value: its pid, or -1.
 */
static pid_t phys_victim_spawn(int *hold, int *report)
{
    char *argv[] = {"syscall_testing", "--phys-victim", NULL};
    posix_spawn_file_actions_t fa;
    int in[2], out[2];
    pid_t pid = -1;

    if (pipe(in) != 0)
        return -1;
    if (pipe(out) != 0) {
        (void) close(in[0]);
        (void) close(in[1]);
        return -1;
    }
    if (posix_spawn_file_actions_init(&fa) == 0) {
        if (posix_spawn_file_actions_adddup2(&fa, in[0], STDIN_FILENO) ||
            posix_spawn_file_actions_adddup2(&fa, out[1], STDOUT_FILENO) ||
            posix_spawn_file_actions_addclose(&fa, in[1]) ||
            posix_spawn_file_actions_addclose(&fa, out[0]) ||
            posix_spawn(&pid, "/bin/syscall_testing", &fa, NULL, argv, NULL))
            pid = -1;
        (void) posix_spawn_file_actions_destroy(&fa);
    }
    (void) close(in[0]);
    (void) close(out[1]);
    if (pid == -1) {
        (void) close(in[1]);
        (void) close(out[0]);
        return -1;
    }
    *hold = in[1];
    *report = out[0];
    return pid;
}

static void phys_check_holder(uint64_t kernel, uint64_t frame)
{
    const char *name = "a physical memory holder cannot map the kernel image";
    char k[24], f[24], detail[48];
    char *argv[] = {"syscall_testing", "--phys-holder", k, f, NULL};
    int status = -1;
    pid_t pid;

    snprintf(k, sizeof k, "%#llx", (unsigned long long) kernel);
    snprintf(f, sizeof f, "%#llx", (unsigned long long) frame);
    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) ||
        !test_waitpid_ms(pid, &status, 20000) || !WIFEXITED(status)) {
        test_fail(name, "the holder did not exit");
    } else if (WEXITSTATUS(status) == TC_EXIT_SKIP) {
        test_skip(name, "fault injection unavailable");
    } else {
        snprintf(detail, sizeof detail, "exit %d", WEXITSTATUS(status));
        check(WEXITSTATUS(status) == 0, name, detail);
    }
}

/* /dev/mem names physical addresses only in a shared mapping, and any other
 * kind of it is refused: its offset is not one into the caller's own memory.
 */
static void phys_check_devmem_private(void)
{
    const char *name = "a private mapping of /dev/mem is refused";
    size_t len = (size_t) getpagesize();
    char *page = mmap(NULL, len, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANON, NOFD, 0);
    int fd = open("/dev/mem", O_RDONLY);
    char detail[48];
    void *alias;
    int err;

    if (page == MAP_FAILED || fd == -1) {
        test_fail(name, "fixture");
    } else {
        page[0] = 0x5a;
        alias = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd,
                     (off_t) (uintptr_t) page);
        err = alias == MAP_FAILED ? errno : EOK;
        /* A mapping that was made is left in place: unmapping one of the two
         * names of a frame mapped this way frees it under the other.
         */
        snprintf(detail, sizeof detail, "errno %d", err);
        check(err == EINVAL, name, detail);
    }
    if (fd != -1)
        (void) close(fd);
    if (page != MAP_FAILED)
        (void) munmap(page, len);
}

/* A directory of memory objects is not itself an object: mapping its
 * descriptor fails.
 */
static void phys_check_directory_map(const char *path)
{
    size_t len = (size_t) getpagesize();
    char name[64], detail[48];
    int fd = open(path, O_RDONLY);
    uint64_t handle;
    void *p;
    int map, given;

    snprintf(name, sizeof name, "a mapping of the %s directory is refused",
             path);
    if (fd == -1) {
        test_fail(name, strerror(errno));
        return;
    }
    p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
    map = p == MAP_FAILED ? errno : EOK;
    if (p != MAP_FAILED)
        (void) munmap(p, len);
    handle = memobj_handle_from_fd(fd, RTMUX_CAP_MEM_MAP_READ);
    given = handle == 0 ? errno : EOK;
    if (handle)
        (void) memobj_handle_close(handle);
    (void) close(fd);
    snprintf(detail, sizeof detail, "errno map %d handle %d", map, given);
    check(map == ENODEV && given == ENODEV, name, detail);
}

/* Takes and gives back a run of pages until told to stop, which changes the
 * free lists the walk of _MEM_INFO follows.
 */
static void *phys_pool_churn(void *arg)
{
    volatile int *stop = arg;
    size_t len = 64 * (size_t) getpagesize();

    while (!*stop) {
        char *p = mmap(NULL, len, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANON, NOFD, 0);

        if (p == MAP_FAILED)
            continue;
        for (size_t i = 0; i < len; i += (size_t) getpagesize())
            p[i] = 1;
        (void) munmap(p, len);
    }
    return NULL;
}

/* _MEM_INFO of a system RAM typed memory descriptor, as the libc message: the
 * walk of the free runs ends in every block (the last step of each, and past the
 * last block) and, with churn, restarts when the free lists change under it.
 */
static void phys_check_pool_info(int tflag, const char *name, bool churn)
{
    int fd = posix_typed_mem_open("/sysram", O_RDWR, tflag);
    volatile int stop = 0;
    pthread_t th;
    uint64_t bytes = 0;
    char detail[64];
    mem_info_t msg;
    long rc = 0;
    int calls = churn ? 200 : 1;
    bool started = false, ok = true;

    if (fd == -1) {
        test_fail(name, strerror(errno));
        return;
    }
    if (churn && pthread_create(&th, NULL, phys_pool_churn, (void *) &stop) !=
                     0) {
        test_fail(name, "no churn thread");
        (void) close(fd);
        return;
    }
    started = churn;
    for (int i = 0; i < calls && ok; i++) {
        memset(&msg, 0, sizeof msg);
        msg.i.type = _MEM_INFO;
        msg.i.fd = fd;
        rc = msg_send(VM_COID, &msg.i, sizeof msg.i, &msg.o, sizeof msg.o);
        bytes = rc == -1 ? 0 : (uint64_t) msg.o.info.posix_tmi_length;
        ok = rc != -1 && bytes >= (uint64_t) getpagesize();
    }
    if (started) {
        stop = 1;
        (void) pthread_join(th, NULL);
    }
    snprintf(detail, sizeof detail, "rc %ld errno %d length %#llx", rc,
             rc == -1 ? errno : 0, (unsigned long long) bytes);
    check(ok, name, detail);
    (void) close(fd);
}

/* A request that gives an object physical memory and is refused leaves the
 * object as it was: it still takes anonymous memory afterwards.
 */
static void phys_check_shmctl_rejected(void)
{
    const char *name = "a refused physical memory request leaves the object";
    devctl_mem_object bad = {.size = (uint64_t) getpagesize(),
                             .offset = (off64_t) (1ULL << 46),
                             .flags = PHYS_SHMCTL_PHYS};
    devctl_mem_object anon = {.size = (uint64_t) getpagesize(),
                              .flags = PHYS_SHMCTL_ANON};
    char detail[48];
    int fd, info = 0, first, second;

    (void) shm_unlink(PHYS_SHM_NAME);
    fd = shm_open(PHYS_SHM_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd == -1) {
        test_fail(name, strerror(errno));
        return;
    }
    first = devctl(fd, DEVCTL_MEM_OBJECT_SET, &bad, sizeof bad, &info);
    if (first == EOK && info != 0)
        first = EINVAL;
    info = 0;
    second = devctl(fd, DEVCTL_MEM_OBJECT_SET, &anon, sizeof anon, &info);
    if (second == EOK && info != 0)
        second = EBUSY;
    snprintf(detail, sizeof detail, "refused %d, then %d", first, second);
    check(first != EOK && second == EOK, name, detail);
    (void) close(fd);
    (void) shm_unlink(PHYS_SHM_NAME);
}

/* The first page of RAM at or above floor, or 0 when no RAM lies there. */
static uint64_t phys_ram_from(uint64_t floor)
{
    const struct asinfo_entry *as = SYSPAGE_ENTRY(asinfo);
    const char *strings = SYSPAGE_ENTRY(strings)->data;
    uint64_t page = (uint64_t) getpagesize();

    for (size_t i = 0; i < SYSPAGE_ENTRY_SIZE(asinfo) / sizeof *as; i++) {
        uint64_t pa = as[i].start > floor ? as[i].start : floor;

        pa = (pa + page - 1) & ~(page - 1);
        if (!strcmp(strings + as[i].name, "ram") && pa + page - 1 <= as[i].end)
            return pa;
    }
    return 0;
}

/* /dev/mem once ended at 4 GiB, so a read of RAM above it returned 0 bytes
 * before the range was checked; it must be refused like RAM below. SEEK_END,
 * st_size and the memobj_info size come from the same end and must cover the
 * whole page too.
 */
void test_devmem_high(void)
{
    const char *name = "/dev/mem over RAM above 4 GiB is refused";
    const char *size_name = "/dev/mem size covers RAM above 4 GiB";
    uint64_t pa = phys_ram_from((uint64_t) 1 << 32);
    uint64_t past = pa + (uint64_t) getpagesize();
    devctl_mem_object_info info;
    struct stat st;
    char detail[160];
    int devmap, devread;
    off_t end;
    int fd;

    if (!pa) {
        test_skip(name, "no RAM above 4 GiB");
        test_skip(size_name, "no RAM above 4 GiB");
        return;
    }
    phys_try_devmem(pa, &devmap, &devread);
    snprintf(detail, sizeof detail, "pa %#llx map errno %d read errno %d",
             (unsigned long long) pa, devmap, devread);
    check(devmap == EPERM && devread == EPERM, name, detail);

    fd = open("/dev/mem", O_RDONLY);
    if (fd == -1) {
        test_fail(size_name, strerror(errno));
        return;
    }
    memset(&info, 0, sizeof info);
    end = lseek(fd, 0, SEEK_END);
    if (fstat(fd, &st) == -1)
        st.st_size = -1;
    if (devctl(fd, DEVCTL_MEM_OBJECT_INFO, &info, sizeof info, NULL) != EOK)
        info.size = 0;
    (void) close(fd);
    snprintf(detail, sizeof detail,
             "pa %#llx SEEK_END %#llx st_size %#llx memobj_info %#llx",
             (unsigned long long) pa, (unsigned long long) end,
             (unsigned long long) st.st_size, (unsigned long long) info.size);
    check(end > 0 && (uint64_t) end >= past && st.st_size > 0 &&
              (uint64_t) st.st_size >= past && info.size >= past,
          size_name, detail);
}

static void test_phys_map_ram_refused(void)
{
    uint64_t kernel = phys_kernel_image();
    int hold = -1, report = -1, status = -1;
    off_t pa = 0;
    pid_t victim;

    victim = kernel ? phys_victim_spawn(&hold, &report) : -1;
    if (victim == -1 || read(report, &pa, sizeof pa) != sizeof pa || !pa) {
        test_fail("physical mapping fixture",
                  "no kernel entry or frame of another process");
    } else {
        phys_check_refused("the kernel image", kernel);
        phys_check_refused("another process's frame", (uint64_t) pa);
        phys_check_holder(kernel, (uint64_t) pa);
        phys_check_pools();
    }
    /* Also here, so a board whose RAM lies above 4 GiB checks it in a full
     * run; the devmem-high mode checks it on QEMU.
     */
    test_devmem_high();
    phys_check_devmem_private();
    phys_check_shmctl_rejected();
    phys_check_directory_map("/dev/tymem");
    phys_check_directory_map("/dev/shmem");
    phys_check_pool_info(POSIX_TYPED_MEM_ALLOCATE,
                         "_MEM_INFO of a system RAM pool", false);
    phys_check_pool_info(POSIX_TYPED_MEM_ALLOCATE_CONTIG,
                         "_MEM_INFO of contiguous system RAM", false);
    phys_check_pool_info(POSIX_TYPED_MEM_ALLOCATE,
                         "_MEM_INFO while pages are taken and given back",
                         true);
    if (victim != -1) {
        (void) close(hold);
        (void) close(report);
        check(test_waitpid_ms(victim, &status, 20000) && status == 0,
              "physical mapping victim exits", "it did not");
    }
}

void test_capgate(void)
{
    test_phys_map_ram_refused();
    test_kcall_flag_table();
    test_notification_unknown_priority_bits();
    test_thread_unknown_attr_flags();
    test_channel_unknown_flags();
    test_interrupt_wait_unknown_flags();
    test_timer_unknown_flags();
    test_timeout_unknown_notify_bits();
    test_connect_flags_unknown_bits();
    test_connect_side_index_bits();
    test_readiov_unknown_flags();
    test_keydata_unknown_op();
    test_keydata_cap_holder();
    test_pa_sizes_flags();
    test_pa_pq_range();
    test_pa_alloc_restrict();
    test_query_object_buffer(false);
    test_debug_attach_flags();
    test_debug_flag_status();
    test_debug_flag_stale_thread();
    test_capgate_flag_requires_global();
    test_capgate_public_still_open();
    test_capgate_holder_and_stranger();
    test_capgate_delegated_revoked();
    test_capgate_holder_record();
    test_global_channel_foreign_destroy();
    test_global_channel_exit_reap();
    test_capgate_cross_process_thread_denied();
    test_proc_cap_spawn();
    test_native_reply_opt_in();
    test_proc_cap_thread_authorized();
    test_manifest_priv_caps_denied();
    test_netcon_refused();
    test_dup_ambient_authority();
    test_procfs_foreign_reopen();
}

/* A revocation of every capability naming an object walks the capability tables
 * one at a time, in process order. This process destroys a channel whose one
 * connection a child holds a capability over, and the walk that frees the
 * connection is held once it has been through this process's table, which comes
 * before the child's. The child then sends the capability here: a copy that
 * landed would be in a table the walk is done with, and would outlive the
 * connection. The transfer must fail with ESTALE.
 */
#define CAPSWEEP_CHILDREN 16
#define CAPSWEEP_PINDEX 0xfff /* the process table slot in a pid */
#define CAPSWEEP_HOLD_MS "8000"
/* The held walk keeps its hart. Nothing else of this test runs there, or it
 * would wait for the hold to end.
 */
#define CAPSWEEP_HELD_MASK 2U

enum capsweep_req_kind {
    CAPSWEEP_REQ_GIVE = 1,
    CAPSWEEP_REQ_CAP, /* a native request carrying a capability */
    CAPSWEEP_REQ_PARK,
    CAPSWEEP_REQ_RESULT,
    CAPSWEEP_REQ_STOP,
};

struct capsweep {
    int chid, xchid;
    uint64_t cap;        /* over the connection to xchid */
    atomic_int parked;   /* children waiting to be told what to do */
    atomic_int sweeping; /* the walk is held */
    atomic_int result;   /* the child's errno for its send then, plus one */
    atomic_int go, done; /* the destroying thread */
    int rcvids[CAPSWEEP_CHILDREN];
    int chosen;      /* the child told to send */
    uint64_t during; /* the handle a send during the walk delivered */
    int destroy_rc, destroy_err;
};

static void *capsweep_server(void *arg)
{
    struct capsweep *cs = arg;

    for (;;) {
        struct gate_req req;
        struct _io_native_hdr out;
        int rcvid = msg_receive(cs->chid, &req, sizeof req, NULL);
        int n;

        if (rcvid == -1)
            return NULL;
        if (rcvid == 0)
            continue;
        switch (req.kind) {
        case CAPSWEEP_REQ_GIVE:
            gate_native_hdr(&out, cs->cap);
            (void) msg_reply(rcvid, 0, &out, sizeof out);
            continue;
        case CAPSWEEP_REQ_CAP:
            if (atomic_load(&cs->sweeping))
                cs->during = req.hdr.xfers[0].id;
            break;
        case CAPSWEEP_REQ_PARK:
            n = atomic_load(&cs->parked);
            if (n < CAPSWEEP_CHILDREN) {
                cs->rcvids[n] = rcvid;
                atomic_store(&cs->parked, n + 1);
                continue;
            }
            break;
        case CAPSWEEP_REQ_RESULT:
            /* Answered with the parked children, once the hold is over: a child
             * that exited now would have its teardown wait for the held hart,
             * and on the boot hart that stops the clock this test sleeps by.
             */
            cs->rcvids[cs->chosen] = rcvid;
            atomic_store(&cs->result, (int) req.zero + 1);
            continue;
        case CAPSWEEP_REQ_STOP:
            (void) msg_reply(rcvid, 0, NULL, 0);
            return NULL;
        }
        (void) msg_reply(rcvid, 0, NULL, 0);
    }
}

static int capsweep_call(int coid, uint32_t kind, uint32_t value, uint64_t cap)
{
    struct gate_req req;

    memset(&req, 0, sizeof req);
    if (kind == CAPSWEEP_REQ_CAP)
        gate_native_hdr(&req.hdr, cap);
    req.kind = kind;
    req.zero = value;
    return msg_send(coid, &req, sizeof req, NULL, 0);
}

/* syscall_testing --cap-sweep-holder <pid> <chid>: take the capability, show it
 * transfers, and park. Told to proceed, send it again and report the errno.
 */
int cap_sweep_holder(const char *pid_arg, const char *chid_arg)
{
    struct _io_native_hdr hdr;
    struct gate_req req;
    int coid, rc;

    /* A spawned process does not inherit the parent's mask. */
    if (test_pin_mask(~CAPSWEEP_HELD_MASK) != 0)
        return 15;
    coid = connect_attach(0, (pid_t) strtol(pid_arg, NULL, 0),
                          (int) strtol(chid_arg, NULL, 0), RTMUX_SIDE_CHANNEL,
                          0);
    if (coid == -1)
        return 10;
    memset(&req, 0, sizeof req);
    req.kind = CAPSWEEP_REQ_GIVE;
    memset(&hdr, 0, sizeof hdr);
    if (thread_ctl(RTMUX_TCTL_NATIVE_REPLY, (void *) 1) != 0)
        return 11;
    rc = msg_send(coid, &req, sizeof req, &hdr, sizeof hdr);
    (void) thread_ctl(RTMUX_TCTL_NATIVE_REPLY, (void *) 0);
    if (rc != 0 || hdr.nxfers != 1 || hdr.xfers[0].id == 0)
        return 12;
    if (capsweep_call(coid, CAPSWEEP_REQ_CAP, 0, hdr.xfers[0].id) != 0)
        return 13;
    rc = capsweep_call(coid, CAPSWEEP_REQ_PARK, 0, 0);
    if (rc == 1) {
        rc = capsweep_call(coid, CAPSWEEP_REQ_CAP, 0, hdr.xfers[0].id);
        rc = rc == 0 ? 0 : errno;
        if (capsweep_call(coid, CAPSWEEP_REQ_RESULT, (uint32_t) rc, 0) != 0)
            return 14;
    }
    (void) __connect_detach((uint64_t) coid);
    return 0;
}

static void *capsweep_destroy(void *arg)
{
    struct capsweep *cs = arg;

    if (test_pin_mask(CAPSWEEP_HELD_MASK) == 0 &&
        test_wait_flag(&cs->go, 1, 10000)) {
        cs->destroy_rc = channel_destroy(cs->xchid);
        cs->destroy_err = cs->destroy_rc == -1 ? errno : 0;
    } else {
        cs->destroy_rc = -1;
    }
    atomic_store(&cs->done, 1);
    return NULL;
}

int test_cap_sweep(void)
{
    static struct capsweep cs = {.chid = -1, .xchid = -1, .destroy_rc = -1};
    struct inject_serve srv = {.pid = -1, .to = -1, .from = -1};
    struct _server_info info;
    pid_t pids[CAPSWEEP_CHILDREN];
    pthread_t server, destroyer;
    bool have_server = false, have_destroyer = false;
    bool held = false, answered = false;
    int coid = -1, scoid = -1, spawned = 0, chosen = -1;
    int walking = 0, result = 0, live = 0, bad = 0;
    char pid_str[24], chid_str[24], tid_str[24], detail[200];

    if (sysconf(_SC_NPROCESSORS_ONLN) < 3 ||
        inject_run("alloc-status", NULL, NULL) != 0)
        return TC_EXIT_SKIP;
    /* The server thread inherits the mask; each child sets its own. */
    if (test_pin_mask(~CAPSWEEP_HELD_MASK) != 0 ||
        inject_serve_start_on(&srv, ~CAPSWEEP_HELD_MASK) != 0) {
        test_fail("capability sweep fixture", "no pin or inject helper");
        (void) test_pin_mask(~0U);
        return 0;
    }
    cs.chid = channel_create(0);
    cs.xchid = channel_create(0);
    coid = cs.xchid == -1 ? -1
                          : connect_attach(0, getpid(), cs.xchid,
                                           RTMUX_SIDE_CHANNEL, 0);
    memset(&info, 0, sizeof info);
    if (cs.chid == -1 || coid == -1 ||
        connect_server_info(0, (uint64_t) coid, &info) != coid ||
        info.endpoint_cap == 0 ||
        (scoid = connect_attach(0, getpid(), cs.chid, RTMUX_SIDE_CHANNEL,
                                0)) == -1) {
        test_fail("capability sweep fixture", strerror(errno));
        goto out;
    }
    cs.cap = info.endpoint_cap;
    have_server = pthread_create(&server, NULL, capsweep_server, &cs) == 0;
    if (!have_server) {
        test_fail("capability sweep fixture", "no server thread");
        goto out;
    }

    /* A child whose table the walk reaches after this process's. Freed process
     * slots are reused, so keep spawning, each child holding its slot.
     */
    snprintf(pid_str, sizeof pid_str, "%d", (int) getpid());
    snprintf(chid_str, sizeof chid_str, "%d", cs.chid);
    while (chosen < 0 && spawned < CAPSWEEP_CHILDREN) {
        char *argv[] = {"syscall_testing", "--cap-sweep-holder", pid_str,
                        chid_str, NULL};

        if (posix_spawn(&pids[spawned], "/bin/syscall_testing", NULL, NULL,
                        argv, NULL) != EOK)
            break;
        spawned++;
        if (!test_wait_flag(&cs.parked, spawned, 10000))
            break;
        if ((pids[spawned - 1] & CAPSWEEP_PINDEX) >
            (getpid() & CAPSWEEP_PINDEX))
            chosen = spawned - 1;
    }
    if (chosen < 0) {
        test_fail("capability sweep fixture", "no child after this process");
        goto out;
    }

    /* The detach leaves the server side of the connection for the destroy. */
    if (__connect_detach((uint64_t) coid) != 0) {
        test_fail("capability sweep fixture", strerror(errno));
        goto out;
    }
    coid = -1;
    have_destroyer =
        pthread_create(&destroyer, NULL, capsweep_destroy, &cs) == 0;
    snprintf(tid_str, sizeof tid_str, "%u", (unsigned) destroyer);
    if (!have_destroyer || inject_run4("stall-cap-sweep", pid_str, tid_str,
                                       CAPSWEEP_HOLD_MS) != 0) {
        test_fail("capability sweep fixture", "arm failed");
        goto out;
    }
    atomic_store(&cs.go, 1);
    held = inject_serve_cmd(&srv, "site-wait cap-sweep") == 0;
    if (held) {
        int rcvid = cs.rcvids[chosen];

        /* Before the reply, after which the slot takes the child's result. */
        cs.chosen = chosen;
        cs.rcvids[chosen] = 0;
        atomic_store(&cs.sweeping, 1);
        if (msg_reply(rcvid, 1, NULL, 0) == 0) {
            for (int ms = 0; ms < 5000 && !(result = atomic_load(&cs.result));
                 ms++)
                sleep_ms(1);
            answered = result != 0;
        }
        walking = !atomic_load(&cs.done);
    }
    (void) inject_serve_cmd(&srv, "site-release cap-sweep");
    (void) pthread_join(destroyer, NULL);
    have_destroyer = false;
    if (cs.destroy_rc == 0)
        cs.xchid = -1;
    atomic_store(&cs.sweeping, 0);
    /* A handle that arrived must have died with the connection. */
    if (cs.during)
        live = capsweep_call(scoid, CAPSWEEP_REQ_CAP, 0, cs.during) == 0;
    snprintf(detail, sizeof detail,
             "held %d, answered %d with errno %d while walking %d, handle "
             "%#llx live %d, destroy rc %d errno %d",
             held, answered, result - 1, walking,
             (unsigned long long) cs.during, live, cs.destroy_rc,
             cs.destroy_err);
    printf("  INFO  capability sweep: %s\n", detail);
    if (!held || !answered || !walking) {
        test_fail("capability sweep fixture", detail);
        goto out;
    }
    check(result - 1 == ESTALE && cs.during == 0 && cs.destroy_rc == 0,
          "a capability copied during a revocation walk is refused", detail);
out:
    (void) inject_run4("stall-cap-sweep", "2147483647", "1", "1"); /* disarm */
    if (have_destroyer) {
        atomic_store(&cs.go, 1);
        (void) pthread_join(destroyer, NULL);
    }
    for (int i = 0; i < spawned; i++) {
        int status = 0;

        if (i < atomic_load(&cs.parked) && cs.rcvids[i])
            (void) msg_reply(cs.rcvids[i], 0, NULL, 0);
        if (!test_waitpid_ms(pids[i], &status, 10000) || !WIFEXITED(status) ||
            WEXITSTATUS(status) != 0)
            bad++;
    }
    if (chosen >= 0) {
        snprintf(detail, sizeof detail, "%d of %d children failed", bad,
                 spawned);
        check(bad == 0, "capability sweep children exit cleanly", detail);
    }
    if (have_server) {
        (void) capsweep_call(scoid, CAPSWEEP_REQ_STOP, 0, 0);
        (void) pthread_join(server, NULL);
    }
    inject_serve_stop(&srv);
    if (coid != -1)
        (void) __connect_detach((uint64_t) coid);
    if (scoid != -1)
        (void) __connect_detach((uint64_t) scoid);
    if (cs.xchid != -1)
        (void) channel_destroy(cs.xchid);
    if (cs.chid != -1)
        (void) channel_destroy(cs.chid);
    (void) test_pin_mask(~0U);
    return 0;
}
