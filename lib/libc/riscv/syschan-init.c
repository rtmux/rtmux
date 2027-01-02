/*
 * RTMux — system channel initialization and system thread
 *
 * Called from crt0 before main(). Creates the per-process system channel,
 * spawns the system thread, and registers the channel with roottask so that
 * notifications can be delivered to this process.
 *
 * The system thread receives notifications via msg_receive_notification
 * (notification-only, does NOT participate in thread pool management). Signal
 * notifications are dispatched through libc signal state.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdalign.h>
#include <stdint.h>
#include <unistd.h>
#include <string.h>
#include <sys/rtmux-core.h>
#include <sys/syspage.h>
#include <sys/auxv.h>
#include <sys/procmsg.h>
#include <sys/_pthreadtypes.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>

#include "signal-state.h"

static int __rtmux_syschan_chid = -1;

/* End an image whose system thread cannot start, before main: it could take no
 * signal, and those carried over its exec (a stop among them) would be lost.
 * Status 127 is what a caller already reads as an image that could not start.
 * The diagnostic is one write, so it does not interleave with another writer,
 * under a one-second timeout that a responsive server honors: standard error
 * may be a full pipe whose reader waits for this exit. The timeout is disarmed
 * after the write, or a write that never waited would leave it to the exit's
 * own send.
 */
static _Noreturn void syschan_fail(const char *step)
{
    static const char head[] = "libc: no system thread: ";
    char line[sizeof head + 32];
    size_t n = strlen(step);
    uint64_t ns = 1000000000ULL;

    if (n > sizeof line - sizeof head)
        n = sizeof line - sizeof head;
    memcpy(line, head, sizeof head - 1);
    memcpy(line + sizeof head - 1, step, n);
    line[sizeof head - 1 + n] = '\n';
    (void) __timer_timeout_r(CLOCK_MONOTONIC,
                             RTMUX_TIMEOUT_SEND | RTMUX_TIMEOUT_REPLY, NULL,
                             &ns, NULL);
    (void) write(STDERR_FILENO, line, sizeof head + n);
    (void) __timer_timeout_r(CLOCK_MONOTONIC, 0, NULL, NULL, NULL);
    _exit(127);
}

/* Start of the auxiliary vector, for __libc_auxv_get(). Any start file that
 * sets environ to the initial envp before calling __rtmux_syschan_init() gets
 * it recorded here: the vector follows envp's NULL terminator.
 */
static const uint64_t *__libc_auxv;

unsigned long __libc_auxv_get(unsigned long type)
{
    const uint64_t *av;

    for (av = __libc_auxv; av && av[0] != AT_NULL; av += 2) {
        if (av[0] == type)
            return (unsigned long) av[1];
    }
    return 0;
}
extern char **environ __attribute__((weak));

/* A handler the system thread runs keeps its mask scope (libc_mask_scope_t,
 * with the order of its edits of each signal) on this stack, as does each
 * handler a raise in it runs nested: 1 KiB is kept for those above the 4 KiB
 * the thread needs otherwise.
 */
#define SYSTHRD_STACK_SIZE 5120

extern void __my_thread_exit(void *) __hidden;

/* Static stack for the system thread — avoids needing malloc before main() */
static alignas(16) char __systhrd_stack[SYSTHRD_STACK_SIZE];

/* Asked on the startup thread, before the system thread exists, if defined:
 * whether to hold the system thread for good before its first receive. The
 * syscall-testing fixture defines it so that an image can exec before its
 * system thread has taken anything; a program without it pays one test.
 */
extern int __rtmux_test_systhrd_hold(void) __attribute__((weak));
static int __systhrd_held;

/* Called by the system thread, if defined, between marking itself idle and its
 * receive: the syscall-testing fixture holds it there to show that a wake sent
 * meanwhile still reaches it.
 */
extern void __rtmux_test_systhrd_idle(void) __attribute__((weak));

/* Register chid as this process's system channel with roottask, over the
 * connection every process has to it (an attach of its own would only share
 * that one). The reply carries the signals roottask kept for the process.
 *
 * Returns 0, or -1 with errno set.
 */
static int syschan_register(int chid, struct _proc_syschan_reply *reply)
{
    struct _proc_syschan msg;
    iov_t siov, riov;

    msg.type = _PROC_SYSCHAN;
    msg.subtype = 0;
    msg.chid = chid;
    SETIOV(&siov, &msg, sizeof(msg));
    SETIOV(&riov, reply, sizeof(*reply));
    memset(reply, 0, sizeof *reply);
    return msg_sendv(ROOTTASK_COID, &siov, 1, &riov, 1) == -1 ? -1 : 0;
}

/* The kept-signal notice: roottask holds signals the channel had no room for
 * (see signal_post_locked), and every one sent since, until this image takes
 * them by registering its channel again.
 */
static void systhrd_take_kept(void)
{
    struct _proc_syschan_reply reply;
    int rc;

    /* The notice is gone once received: the kept signals, and every later one,
     * wait in roottask until this succeeds, so an interrupted send is retried.
     * Any other failure means the channel (EBADF) or the process (ESRCH) is
     * gone, when roottask hands the set to the next channel registered or the
     * image an exec starts, as for a process with no channel.
     */
    while ((rc = syschan_register(__rtmux_syschan_chid, &reply)) != 0 &&
           errno == EINTR)
        ;
    if (rc == 0)
        __libc_signal_kept(reply.sigs, (pid_t) reply.sender);
}

/* System thread entry point. Receives notifications only
 * (msg_receive_notification). Does NOT use msg_receive — that would trigger
 * pool thread growth.
 */
static void systhrd_loop(void)
{
    struct _notification notification;

    for (;;) {
        int rcvid, err;

        /* An exec that is being prepared holds this thread here, and breaks the
         * receive with EINTR to bring it here (see __libc_signal_exec_begin).
         */
        __libc_signal_recv_enter();
        if (__rtmux_test_systhrd_idle)
            __rtmux_test_systhrd_idle();
        notification.code = 0; /* no notification has that code */
        rcvid = msg_receive_notification(__rtmux_syschan_chid, &notification,
                                         sizeof(notification), NULL);
        err = errno;
        __libc_signal_recv_exit(notification.code);

        /* The interrupt can meet a signal being delivered to this receive: the
         * receive then fails with EINTR, but the notification was copied here,
         * and must not be dropped.
         */
        if (rcvid == -1) {
            if (err != EINTR) {
                __libc_signal_recv_gone();
                return;
            }
            if (notification.code != _NOTIFICATION_CODE_SIGNAL)
                continue;
        }

        if (notification.code == _NOTIFICATION_CODE_SIGNAL) {
            /* Low 32 bits: signo; high 32 bits: sender pid (see
             * kext_signal_deliver).
             */
            uint64_t val = (uint64_t) (uintptr_t) notification.value.sival_ptr;
            int signo = (int) (uint32_t) val;
            pid_t sender = (pid_t) (uint32_t) (val >> 32);

            /* Hand off to the libc signal table. The dispatcher runs the
             * registered handler from this (system) thread if the signal is
             * unblocked, or marks it pending otherwise. See
             * lib/libc/rtmux/signal-state.c.
             */
            if (signo == _NOTIFICATION_SIGNAL_KEPT)
                systhrd_take_kept();
            else
                __libc_signal_notification_recv(signo, sender);
        }
    }
}

/* The system thread ended by a handler it ran (pthread_exit, or a cancel): an
 * exec then no longer waits for it to park.
 */
static void systhrd_gone(void *arg)
{
    (void) arg;
    __libc_signal_recv_gone();
}

static void __systhrd_entry(void)
{
    if (__rtmux_syschan_chid < 0)
        return;
    while (__systhrd_held)
        (void) sleep(3600);
    pthread_cleanup_push(systhrd_gone, NULL);
    systhrd_loop();
    pthread_cleanup_pop(0);
}

extern long SysCpupageGet_r(int index) __hidden;
extern struct syspage_entry *_syspage_ptr;

int cpuid(void)
{
    return (int) SysCpupageGet_r(CPUPAGE_CPU);
}

void __rtmux_syschan_init(void)
{
    int chid, rc, stop;
    struct _proc_syschan_reply reply;
    static struct _thread_attr attr;

    /* Reset the signal table to defaults. Safe to call before the system
     * channel exists — the table is process-wide and lives independently of the
     * channel.
     */
    __libc_signal_init();

    if (&environ && environ) {
        char **ep = environ;

        while (*ep)
            ep++;
        __libc_auxv = (const uint64_t *) (ep + 1);
    }

    /* An image started by exec begins with the signals its predecessor ignored
     * and blocked, as the loader passes them on.
     */
    if (__libc_auxv_get(AT_RTMUX_SIGMASK) || __libc_auxv_get(AT_RTMUX_SIGIGN))
        __libc_signal_exec_inherit(__libc_auxv_get(AT_RTMUX_SIGIGN),
                                   __libc_auxv_get(AT_RTMUX_SIGMASK));

    /* Initialize the syspage pointer for this process. */
    if (!_syspage_ptr)
        _syspage_ptr =
            (struct syspage_entry *) SysCpupageGet_r(CPUPAGE_SYSPAGE);

    /* Roottask (pid 1) does not need a system channel — it IS the system */
    if (getpid() == ROOTTASK_PID) {
        __libc_signal_recv_gone();
        return;
    }

    /* Create the system channel Fixed priority: a posted signal must not
     * rewrite the system thread's priority, or every handler would run at the
     * kernel's notification priority, behind every realtime thread.
     */
    chid = channel_create(RTMUX_FLG_CHF_FIXED_PRIORITY);
    if (chid == -1)
        syschan_fail("channel_create failed");

    __rtmux_syschan_chid = chid;

    __libc_signal_recv_chan(chid);

    /* Tell roottask about our system channel. */
    if (syschan_register(chid, &reply) != 0)
        syschan_fail("registration failed");

    /* The signals kept for this image until now, before the system thread can
     * receive anything newer.
     */
    stop = __libc_signal_carried(reply.sigs, (pid_t) reply.sender);

    /* Not with a stop to carry out, which only the system thread can. */
    __systhrd_held =
        !stop && __rtmux_test_systhrd_hold && __rtmux_test_systhrd_hold();

    /* Spawn the system thread */
    memset(&attr, 0, sizeof(attr));
    attr.stackaddr = __systhrd_stack;
    attr.stacksize = SYSTHRD_STACK_SIZE;
    attr.flags = PTHREAD_CREATE_DETACHED;

    /* The first thread this image makes for itself: its exit function becomes
     * the one the kernel gives a thread created with none (__thread_create with
     * no attributes), so such a thread returning ends in pthread_exit.
     */
    attr.exitfunc = __my_thread_exit;

    /* Inherit the startup thread's scheduling policy and priority, and never
     * change it (the channel is FIXED_PRIORITY): handlers run at the priority
     * the process was started with, not at the kernel's notification priority.
     */
    rc = __thread_create(0, (void *) __systhrd_entry, NULL, &attr);
    if (rc == -1)
        syschan_fail("thread create failed");

    /* A stop the image started with stops it before main runs: the system
     * thread carries it out first thing, holding this thread.
     */
    if (stop)
        __libc_signal_carried_wait();
}
