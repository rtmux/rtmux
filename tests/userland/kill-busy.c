/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * kill-busy — a SIGKILL must end a process promptly even while roottask is
 * working for it.
 *
 * The victim maps and unmaps a 2 MiB shared object in a loop. The parent sends
 * SIGKILL 20 to 400 ms after the spawn returned and requires kill to succeed
 * and waitpid to report the signal within a second. The first kills land while
 * the victim is still starting, before its libc has registered the channel
 * signals are delivered on: roottask used to answer those with ESRCH and drop
 * the signal, so the victim ran for ever. The later ones land while a thread of
 * the victim is reply-blocked on roottask in the middle of a memory request.
 * kill_busy runs that alone; kill_busy_under_spawn runs it while a second
 * thread of the parent spawns and reaps trivial children, the arrangement in
 * which the kill was first seen not to take effect for more than ten minutes.
 *
 * kill_stuck_system_thread and kill_no_system_channel cover the two victims
 * whose own libc cannot act on a signal: one whose system thread is inside a
 * handler that does not return, and one that is linked without crt0 and so
 * never registered a system channel (tests/userland/no-syschan.c). Roottask
 * carries a SIGKILL out itself, so both must be reaped within a second too.
 *
 * kill_while_resolving kills victims whose threads look paths up without a
 * pause, so that roottask often takes a victim's lookup up after the victim is
 * gone.
 *
 * kill_during_map (--map-kill, debug-inject kernels) kills a victim in
 * the middle of a MAP that roottask is zeroing pages for.
 *
 * kill_during_file_read and kill_during_peer_map kill a victim in the middle of
 * a 64 MiB MAP of a file that a slow server (--slow-file-server) fills: one the
 * victim asked for, and one that another process made in the victim's address
 * space (_MEM_PEER), which held the victim's process lock throughout.
 * kill_during_two_peer_maps adds a second such MAP, which waits for the first
 * one's address space. kill_during_own_file_map kills a victim while roottask
 * asks the file's server for the mapping, and exec_during_own_file_map has the
 * victim exec then instead, and kill_during_held_file_read
 * (--file-read-kill, a debug-inject stage) while the server holds the answer
 * to a read of it for 10 s; neither may leave a connection or a mapped-file
 * object behind. kill_bad_spawn_subtype sends roottask a spawn request of an
 * unknown subtype, which it must refuse with ENOSYS and log.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl.h>
#include <devctl/proc.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/ioserv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/memmsg.h>
#include <sys/procfs.h>
#include <sys/procmsg.h>
#include <sys/rtmux-core.h>

#include "test.h"

#define KILL_BUSY_BYTES (2UL * 1024 * 1024)
#define KILL_BUSY_ROUNDS 6
#define KILL_BUSY_LIMIT_NS 1000000000ULL
#define KILL_BUSY_GIVE_UP_NS 5000000000ULL
/* Long enough for a victim that was not killed to end by itself. */
#define KILL_BUSY_OUTLIVE_NS 25000000000ULL
#define KILL_RESOLVE_THREADS 6
#define KILL_RESOLVE_ROUNDS 24
#define KILL_MAP_BYTES (8UL * 1024 * 1024)
#define KILL_MAP_SLOW "2000/2048" /* 2 ms more for each of its 2048 pages */
/* How long a held thread create spins, and how often the case runs. */
#define KILL_CREATE_STALL_MS_N 2000
#define KILL_CREATE_STALL_MS KB_STR(KILL_CREATE_STALL_MS_N)
#define KILL_CREATE_STALL_NS (KILL_CREATE_STALL_MS_N * 1000000ULL)
#define KILL_CREATE_ROUNDS 5
/* The longest a kill's wake of the held creator waits for it to die. */
#define KILL_CREATE_JOIN_MS_N 3000
#define KILL_CREATE_JOIN_MS KB_STR(KILL_CREATE_JOIN_MS_N)
#define KILL_CREATE_JOIN_NS (KILL_CREATE_JOIN_MS_N * 1000000ULL)
#define KILL_CREATE_JOIN_ROUNDS 6
#define KB_STR_(x) #x
#define KB_STR(x) KB_STR_(x)
/* The slow file: its size, and how its server answers a read, a chunk at a
 * time with a pause after each, so a read of the whole file takes over 2 s.
 */
#define KILL_FILE_BYTES (64UL * 1024 * 1024)
#define KILL_FILE_CHUNK (64 * 1024)
#define KILL_FILE_CHUNK_MS 2
#define KILL_FILE_MOUNT "/kill-busy-file"
#define KILL_FILE_PATH KILL_FILE_MOUNT "/f"
#define KILL_FILE_WAIT_NS 20000000000ULL /* for the server and its first read */
#define KILL_FILE_HOLD_MS 3000   /* --slow-file-server mmap-hold: the mmap held */
#define KILL_FILE_HOLD_READ_MS 10000 /* read-hold: the first read's answer held */
#define KILL_GAUGE_WAIT_NS 8000000000ULL /* for the gauges to return */
#define KILL_FILE_EXEC_FILL_NS 8000000000ULL /* a whole fill of the file */

/* --busy-map-child: map and unmap a 2 MiB object for ever. */
int kill_busy_child(void)
{
    struct flock space;
    char shm[32];
    int fd;

    (void) snprintf(shm, sizeof shm, "/kill-busy-%d", (int) getpid());
    fd = shm_open(shm, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        return 4;
    (void) shm_unlink(shm);
    memset(&space, 0, sizeof space);
    space.l_whence = SEEK_SET;
    space.l_len = (off_t) KILL_BUSY_BYTES;
    if (fcntl(fd, F_ALLOCSP, &space) == -1)
        return 4;
    for (;;) {
        unsigned char *v = mmap(NULL, KILL_BUSY_BYTES, PROT_READ | PROT_WRITE,
                                MAP_SHARED, fd, 0);

        if (v == MAP_FAILED)
            return 5;
        v[0] = 1;
        v[KILL_BUSY_BYTES - 1] = 1;
        if (munmap(v, KILL_BUSY_BYTES) != 0)
            return 5;
    }
}

/* When each kill is sent, in ms after the spawn returned: three while the
 * victim is still starting and three once it is in its loop.
 */
static const long kb_delay_ms[KILL_BUSY_ROUNDS] = {20, 37, 54, 200, 300, 400};

/* Poll for child pid for at most limit_ns; 1 with *status set if it was reaped.
 * Every wait in this file is bounded, so a child that does not end fails its
 * case instead of hanging the suite.
 */
int kb_reap(pid_t pid, int *status, uint64_t limit_ns)
{
    uint64_t t0 = test_mono_ns();

    for (;;) {
        if (waitpid(pid, status, WNOHANG) == pid)
            return 1;
        if (test_mono_ns() - t0 > limit_ns)
            return 0;
        sleep_ms(2);
    }
}

static _Atomic int kb_stop;

static void *kb_spawner(void *arg)
{
    unsigned long *failed = arg;
    char *argv[] = {"syscall_testing", "--exit-code", "0", NULL};

    while (!kb_stop) {
        pid_t pid;
        int status;

        if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL) !=
            0) {
            (*failed)++;
        } else if (!kb_reap(pid, &status, KILL_BUSY_GIVE_UP_NS)) {
            /* Do not leave it behind: end it and collect it. */
            (*failed)++;
            (void) kill(pid, SIGKILL);
            (void) kb_reap(pid, &status, KILL_BUSY_GIVE_UP_NS);
        } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            (*failed)++;
        }
    }
    return NULL;
}

/* A foreground thread has at most one outstanding spawn. Match its failure
 * to the server's pid/tid and rcvid even with kb_spawner running beside it.
 */
static int kb_spawn_victim(pid_t *pid,
                           char **argv,
                           int round,
                           char *detail,
                           size_t len)
{
    int rc = posix_spawn(pid, "/bin/syscall_testing", NULL, NULL, argv, NULL);
    if (rc)
        snprintf(detail, len,
                 "spawn of victim %d failed: errno %d pid %d tid %d", round, rc,
                 (int) getpid(), (int) pthread_self());
    return rc;
}

#define KB_REPLY_REFUSALS "ipc.reply_stale_gen_refusals"

static void kb_failure_detail(char *detail, size_t len, long before)
{
    size_t used = strlen(detail);
    long after = kstats_value(KB_REPLY_REFUSALS);

    if (before < 0 || after < before)
        snprintf(detail + used, len - used,
                 ", system-wide " KB_REPLY_REFUSALS " delta unavailable");
    else
        snprintf(detail + used, len - used,
                 ", system-wide " KB_REPLY_REFUSALS " delta %ld", after - before);
}

/* Kill KILL_BUSY_ROUNDS victims; report the slowest kill-to-reap time and how
 * many did not die of SIGKILL.
 */
static void kb_kill_rounds(const char *name, long before)
{
    char *argv[] = {"syscall_testing", "--busy-map-child", NULL};
    uint64_t worst = 0;
    int wrong = 0, last = 0, kill_errno = 0, refused = 0, stuck = 0;
    char detail[288];

    for (int i = 0; i < KILL_BUSY_ROUNDS; i++) {
        uint64_t t0, elapsed;
        pid_t pid;
        int status = 0, refused_now, reaped = 0;

        if (kb_spawn_victim(&pid, argv, i, detail, sizeof detail)) {
            kb_failure_detail(detail, sizeof detail, before);
            test_fail(name, detail);
            return;
        }
        sleep_ms(kb_delay_ms[i]);
        t0 = test_mono_ns();
        errno = 0;
        refused_now = kill(pid, SIGKILL) != 0;
        if (refused_now) {
            if (!kill_errno)
                kill_errno = errno;
            refused++;
        }

        /* Poll for the victim, for at most KILL_BUSY_GIVE_UP_NS, so a lost
         * signal fails the case instead of hanging it. A refused kill is sent
         * again every 300 ms: the victim never exits by itself and must not
         * outlive the test.
         */
        for (unsigned polls = 0;; polls++) {
            if (waitpid(pid, &status, WNOHANG) == pid) {
                reaped = 1;
                break;
            }
            if (test_mono_ns() - t0 > KILL_BUSY_GIVE_UP_NS)
                break;
            if (refused_now && polls % 150 == 149)
                (void) kill(pid, SIGKILL);
            sleep_ms(2);
        }
        elapsed = test_mono_ns() - t0;
        if (elapsed > worst)
            worst = elapsed;
        if (!reaped) {
            stuck++;
            (void) kill(pid, SIGKILL);
        } else if (!(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL)) {
            wrong++;
            last = status;
        }
    }
    (void) snprintf(detail, sizeof detail,
                    "%d kills: slowest kill-to-reap %llu ms (limit %llu), %d "
                    "not SIGKILL (last status 0x%x), %d refused (errno %d), %d "
                    "never reaped",
                    KILL_BUSY_ROUNDS, (unsigned long long) (worst / 1000000),
                    (unsigned long long) (KILL_BUSY_LIMIT_NS / 1000000), wrong,
                    last, refused, kill_errno, stuck);
    printf("  INFO  %s: %s\n", name, detail);
    int passed = wrong == 0 && refused == 0 && stuck == 0 &&
                 worst <= KILL_BUSY_LIMIT_NS;
    if (!passed)
        kb_failure_detail(detail, sizeof detail, before);
    check(passed, name, detail);
}

static void test_kill_busy_under_spawn(void)
{
    const char *name = "kill_busy_under_spawn";
    unsigned long spawn_failed = 0;
    pthread_t spawner;
    long before = kstats_value(KB_REPLY_REFUSALS);
    char detail[160] = "a spawn beside the kills failed";

    kb_stop = 0;
    if (pthread_create(&spawner, NULL, kb_spawner, &spawn_failed) != 0) {
        strcpy(detail, "pthread_create failed");
        kb_failure_detail(detail, sizeof detail, before);
        test_fail(name, detail);
        return;
    }
    kb_kill_rounds(name, before);
    kb_stop = 1;
    (void) pthread_join(spawner, NULL);
    if (spawn_failed)
        kb_failure_detail(detail, sizeof detail, before);
    check(spawn_failed == 0, "kill_busy_under_spawn: spawns beside the kills", detail);
}

/* --stuck-handler-child: catch SIGUSR1 with a handler that does not return for
 * 8 s. Handlers run on libc's system thread, the thread that would also act on
 * any later signal, so while this one runs the process's libc is deaf. The
 * handler says it has started through a shared page named after the pid, and
 * the process ends by itself (exit 7 from the handler, 8 from main after 20 s)
 * so that a kernel that cannot kill it does not keep it for ever.
 */
static volatile unsigned char *kb_stuck_flag;

static void kb_stuck_name(char *buf, size_t len, pid_t pid)
{
    (void) snprintf(buf, len, "/kill-stuck-%d", (int) pid);
}

static void kb_stuck_handler(int signo)
{
    (void) signo;
    kb_stuck_flag[0] = 1;
    sleep_ms(8000);
    _exit(7);
}

int kill_stuck_handler_child(void)
{
    struct sigaction sa;
    struct flock space;
    char shm[32];
    int fd;

    kb_stuck_name(shm, sizeof shm, getpid());
    fd = shm_open(shm, O_RDWR | O_CREAT, 0600);
    memset(&space, 0, sizeof space);
    space.l_whence = SEEK_SET;
    space.l_len = 4096;
    if (fd < 0 || fcntl(fd, F_ALLOCSP, &space) == -1)
        return 4;
    kb_stuck_flag = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (kb_stuck_flag == MAP_FAILED)
        return 4;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = kb_stuck_handler;
    if (sigaction(SIGUSR1, &sa, NULL) != 0)
        return 4;
    kb_stuck_flag[1] = 1; /* the handler is installed */
    sleep_ms(20000);
    return 8;
}

/* Wait, for at most 3 s, until byte `which` of the victim's shared page is set:
 * 1 once its handler is installed, 0 once the handler is running.
 */
static int kb_stuck_wait(pid_t pid, int which)
{
    char shm[32];
    uint64_t t0 = test_mono_ns();

    kb_stuck_name(shm, sizeof shm, pid);
    while (test_mono_ns() - t0 < 3000000000ULL) {
        int fd = shm_open(shm, O_RDONLY, 0);
        struct stat st;

        /* The victim creates the object before it sizes it: a page mapped
         * while the object is empty lies past its end, and reading it faults.
         */
        if (fd >= 0 && fstat(fd, &st) == 0 && st.st_size >= 4096) {
            const unsigned char *p =
                mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
            int set = p != MAP_FAILED && p[which];

            if (p != MAP_FAILED)
                (void) munmap((void *) p, 4096);
            (void) close(fd);
            if (set)
                return 1;
        } else if (fd >= 0) {
            (void) close(fd);
        }
        sleep_ms(5);
    }
    return 0;
}

/* SIGKILL must end a process whatever its own libc is doing. Spawn `path`; for
 * the stuck victim, send SIGUSR1 and wait until its handler is running, so the
 * system thread is known to be occupied; then send SIGKILL and require the
 * child reaped as killed by it within the limit.
 */
static void kb_kill_deaf(const char *name,
                         const char *path,
                         char **argv,
                         int stuck)
{
    uint64_t t0, elapsed;
    pid_t pid;
    int status = 0, reaped, rc, kill_rc;
    char detail[200], shm[32];

    rc = posix_spawn(&pid, path, NULL, NULL, argv, NULL);
    if (rc != 0) {
        (void) snprintf(detail, sizeof detail,
                        "spawn of %s failed: errno %d pid %d tid %d", path, rc,
                        (int) getpid(), (int) pthread_self());
        test_fail(name, detail);
        return;
    }
    if (stuck) {
        int ready = kb_stuck_wait(pid, 1) && kill(pid, SIGUSR1) == 0 &&
                    kb_stuck_wait(pid, 0);

        kb_stuck_name(shm, sizeof shm, pid);
        (void) shm_unlink(shm);
        if (!ready) {
            (void) kill(pid, SIGKILL);
            (void) kb_reap(pid, &status, KILL_BUSY_OUTLIVE_NS);
            test_fail(name, "the victim's handler never started");
            return;
        }
    } else {
        sleep_ms(50); /* it is loaded when the spawn returns; let it spin */
    }
    t0 = test_mono_ns();
    kill_rc = kill(pid, SIGKILL) != 0 ? errno : 0;
    reaped = kb_reap(pid, &status, KILL_BUSY_GIVE_UP_NS);
    elapsed = test_mono_ns() - t0;
    (void) snprintf(detail, sizeof detail,
                    "kill errno %d, %s after %llu ms (limit %llu), status 0x%x",
                    kill_rc, reaped ? "reaped" : "not reaped",
                    (unsigned long long) (elapsed / 1000000),
                    (unsigned long long) (KILL_BUSY_LIMIT_NS / 1000000),
                    status);
    printf("  INFO  %s: %s\n", name, detail);
    check(kill_rc == 0 && reaped && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGKILL && elapsed <= KILL_BUSY_LIMIT_NS,
          name, detail);

    /* A victim that outlived the limit ends by itself within about 20 s; wait
     * that long so it does not stay behind as a zombie.
     */
    if (!reaped)
        (void) kb_reap(pid, &status, KILL_BUSY_OUTLIVE_NS);
}

static void test_kill_deaf(void)
{
    char *stuck[] = {"syscall_testing", "--stuck-handler-child", NULL};
    char *bare[] = {"no-syschan", NULL};

    kb_kill_deaf("kill_stuck_system_thread", "/bin/syscall_testing", stuck, 1);
    kb_kill_deaf("kill_no_system_channel", "/bin/no-syschan", bare, 0);
}

/* --resolve-loop-child: look paths up from several threads for ever. Each
 * lookup is a request roottask works on with the process's root and cwd. The
 * threads run below the parent's priority, and roottask serves a request at
 * its sender's: on a hart they share, the kill the parent sends, and the
 * teardown after it, overtake a lookup roottask has received and not yet
 * started on.
 */
static void *kb_resolve_loop(void *arg)
{
    struct sched_param sp;
    int policy;

    (void) arg;
    if (pthread_getschedparam(pthread_self(), &policy, &sp) == 0 &&
        sp.sched_priority > 2)
        (void) pthread_setschedprio(pthread_self(), sp.sched_priority - 2);
    for (;;)
        (void) access("/bin/syscall_testing", F_OK);
    return NULL;
}

int kill_resolve_child(void)
{
    pthread_t t;

    for (int i = 0; i < KILL_RESOLVE_THREADS - 1; i++)
        if (pthread_create(&t, NULL, kb_resolve_loop, NULL) != 0)
            return 4;
    (void) kb_resolve_loop(NULL);
    return 5;
}

/* Kill a process while its threads have path lookups in roottask. A lookup
 * that roottask takes up after the process is gone must find its namespace
 * gone, not freed: roottask used to read the process's root after the exit
 * had detached it, and stopped on the NULL node. Every victim must be reaped
 * as SIGKILL within the usual limit.
 */
static void test_kill_resolving(void)
{
    const char *name = "kill_while_resolving";
    char *argv[] = {"syscall_testing", "--resolve-loop-child", NULL};
    int wrong = 0, stuck = 0, failed = 0, last = 0;
    char detail[160];

    for (int i = 0; i < KILL_RESOLVE_ROUNDS; i++) {
        pid_t pid;
        int status = 0;

        if (kb_spawn_victim(&pid, argv, i, detail, sizeof detail)) {
            printf("  INFO  %s: %s\n", name, detail);
            failed++;
            continue;
        }
        sleep_ms(5 + (i * 7) % 31);
        (void) kill(pid, SIGKILL);
        /* Leave the dead victim unreaped for a while: until it is reaped, its
         * slot is still there for a late lookup to lock.
         */
        sleep_ms(20);
        if (!kb_reap(pid, &status, KILL_BUSY_LIMIT_NS)) {
            stuck++;
            (void) kill(pid, SIGKILL);
            (void) kb_reap(pid, &status, KILL_BUSY_GIVE_UP_NS);
        } else if (!(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL)) {
            wrong++;
            last = status;
        }
    }
    (void) snprintf(detail, sizeof detail,
                    "%d kills: %d spawns failed, %d not reaped in %llu ms, %d "
                    "not SIGKILL (last status 0x%x)",
                    KILL_RESOLVE_ROUNDS, failed, stuck,
                    (unsigned long long) (KILL_BUSY_LIMIT_NS / 1000000), wrong,
                    last);
    printf("  INFO  %s: %s\n", name, detail);
    check(failed == 0 && stuck == 0 && wrong == 0, name, detail);
}

/* --thread-loop-child: create short threads without a pause, for ever. */
static void *kb_thread_noop(void *arg)
{
    return arg;
}

int kill_thread_loop_child(void)
{
    for (;;) {
        pthread_t t;

        if (pthread_create(&t, NULL, kb_thread_noop, NULL) == 0)
            (void) pthread_detach(t);
    }
}

/* Kill a process while it creates threads. The exit marks the process and then
 * destroys its threads in a pass of its own; a thread created after that pass
 * used to be started anyway, in an address space the exit then freed, where it
 * faulted for ever and the process was never reaped. Every victim must be
 * reaped as SIGKILL within the usual limit.
 */
static void test_kill_creating(void)
{
    const char *name = "kill_while_creating_threads";
    char *argv[] = {"syscall_testing", "--thread-loop-child", NULL};
    int wrong = 0, stuck = 0, failed = 0, last = 0;
    char detail[160];

    for (int i = 0; i < KILL_RESOLVE_ROUNDS; i++) {
        pid_t pid;
        int status = 0;

        if (kb_spawn_victim(&pid, argv, i, detail, sizeof detail)) {
            printf("  INFO  %s: %s\n", name, detail);
            failed++;
            continue;
        }
        sleep_ms(5 + (i * 7) % 31);
        (void) kill(pid, SIGKILL);
        if (!kb_reap(pid, &status, KILL_BUSY_LIMIT_NS)) {
            stuck++;
            (void) kill(pid, SIGKILL);
            (void) kb_reap(pid, &status, KILL_BUSY_GIVE_UP_NS);
        } else if (!(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL)) {
            wrong++;
            last = status;
        }
    }
    (void) snprintf(detail, sizeof detail,
                    "%d kills: %d spawns failed, %d not reaped in %llu ms, %d "
                    "not SIGKILL (last status 0x%x)",
                    KILL_RESOLVE_ROUNDS, failed, stuck,
                    (unsigned long long) (KILL_BUSY_LIMIT_NS / 1000000), wrong,
                    last);
    printf("  INFO  %s: %s\n", name, detail);
    check(failed == 0 && stuck == 0 && wrong == 0, name, detail);
}

/* --slow-file-server [mmap-hold|read-hold|read-timeout]: serve KILL_FILE_PATH, a file of
 * KILL_FILE_BYTES zeros whose reads take KILL_FILE_CHUNK_MS for each
 * KILL_FILE_CHUNK. Writes 'R' on fd 4 once it is attached and 'S' when the
 * first read begins. With mmap-hold it writes 'M' when roottask first asks it
 * for a mapping (_IO_MMAP) and answers KILL_FILE_HOLD_MS later, writing 'm'
 * as it does; with read-hold
 * the first read is answered KILL_FILE_HOLD_READ_MS late. In read-timeout
 * mode offset reads return ETIMEDOUT and an ordinary read returns their count.
 */
static unsigned char kf_zero[KILL_FILE_CHUNK]; /* bss, not the image */
static int kf_reads, kf_mmaps;
static const char *kf_mode = "";

static int kf_open(ioserv_context_t *ctp, io_open_t *msg, void *handle,
                   void *extra)
{
    static int ocb; /* every binding shares it: the server keeps no state */

    (void) msg;
    (void) handle;
    (void) extra;
    return ioserv_open_bind(ctp, &ocb, NULL) == -1 ? errno : EOK;
}

static int kf_stat(ioserv_context_t *ctp, io_stat_t *msg, void *ocb)
{
    (void) ocb;
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.st_ino = 9;
    msg->o.st_dev = 0x4b42;
    msg->o.st_mode = S_IFREG | 0644;
    msg->o.st_nlink = 1;
    msg->o.st_size = (off_t) KILL_FILE_BYTES;
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}

static int kf_read(ioserv_context_t *ctp, io_read_t *msg, void *ocb)
{
    uint64_t pos = 0;
    size_t n = msg->i.nbytes < 0 ? 0 : (size_t) msg->i.nbytes;

    (void) ocb;
    if (!strcmp(kf_mode, "read-timeout")) {
        switch (msg->i.xtype & _IO_XTYPE_MASK) {
        case _IO_XTYPE_OFFSET:
            ++kf_reads;
            return ETIMEDOUT;
        case _IO_XTYPE_NONE:
            if (n > sizeof kf_reads)
                n = sizeof kf_reads;
            (void) msg_reply(ctp->rcvid, (int) n, &kf_reads, (int) n);
            return IOSERV_NOREPLY;
        default:
            return ENOSYS;
        }
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) == _IO_XTYPE_OFFSET)
        pos = (uint64_t) ((struct _xtype_offset *) (&msg->i + 1))->offset;
    else if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    if (pos >= KILL_FILE_BYTES)
        n = 0;
    else if (n > KILL_FILE_BYTES - pos)
        n = (size_t) (KILL_FILE_BYTES - pos);
    if (n && !kf_reads++) {
        (void) write(4, "S", 1);
        if (!strcmp(kf_mode, "read-hold")) {
            /* The reader has gone by now: say whether a late write still
             * found the request ('A') or was refused ('E').
             */
            int w;

            sleep_ms(KILL_FILE_HOLD_READ_MS);
            w = msg_write(ctp->rcvid, kf_zero, 1, 0);
            (void) write(4, w == -1 ? "E" : "A", 1);
            if (w == -1)
                return errno;
        }
    }
    for (size_t done = 0; done < n; done += KILL_FILE_CHUNK) {
        size_t c = n - done < KILL_FILE_CHUNK ? n - done : KILL_FILE_CHUNK;

        if (msg_write(ctp->rcvid, kf_zero, (int) c, (int) done) == -1)
            return errno;
        sleep_ms(KILL_FILE_CHUNK_MS);
    }
    (void) msg_reply(ctp->rcvid, (int) n, NULL, 0);
    return IOSERV_NOREPLY;
}

/* Roottask's mmap of the file: give it a binding of its own to read through. */
static int kf_mmap(ioserv_context_t *ctp, io_mmap_t *msg, void *ocb)
{
    int rc = kf_open(ctp, NULL, NULL, NULL);

    (void) ocb;
    if (rc != EOK)
        return rc;
    if (!kf_mmaps++ && !strcmp(kf_mode, "mmap-hold")) {
        (void) write(4, "M", 1);
        sleep_ms(KILL_FILE_HOLD_MS);
        (void) write(4, "m", 1);
    }
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.coid = ctp->info.coid;
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}

/* Run the mapping in a child so the parent can bound the whole operation. */
static int kf_timeout_client(void)
{
    int fd = open(KILL_FILE_PATH, O_RDONLY);
    size_t len = (size_t) getpagesize();
    int reads = -1, saved;
    void *map;

    if (fd == -1)
        return 4;
    map = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    saved = errno;
    if (read(fd, &reads, sizeof reads) != sizeof reads)
        reads = -1;
    printf("  INFO  file_read_server_timeout: MAP_FAILED=%d errno=%d reads=%d\n",
           map == MAP_FAILED, saved, reads);
    if (map != MAP_FAILED)
        (void) munmap(map, len);
    (void) close(fd);
    return map == MAP_FAILED && saved == ETIMEDOUT && reads == 1 ? 0 : 1;
}

static int test_file_read_server_timeout(void);

int kill_file_server(const char *mode)
{
    static const ioserv_connect_ops_t connect_ops = {
        .nfuncs = IOSERV_CONNECT_NFUNCS,
        .open = kf_open,
    };
    static const ioserv_ops_t io_ops = {
        .nfuncs = IOSERV_IO_NFUNCS,
        .stat = kf_stat,
        .read = kf_read,
        .mmap = kf_mmap,
    };
    dispatch_t *dpp;
    dispatch_context_t *ctp;

    if (mode && !strcmp(mode, "read-timeout-test"))
        return test_file_read_server_timeout();
    if (mode && !strcmp(mode, "read-timeout-client"))
        return kf_timeout_client();
    dpp = dispatch_create();
    if (mode)
        kf_mode = mode;
    if (!dpp || ioserv_attach(dpp, NULL, KILL_FILE_MOUNT, _FTYPE_ANY,
                              IOSERV_FLAG_DIR, &connect_ops, &io_ops,
                              NULL) == -1)
        return 4;
    if (write(4, "R", 1) != 1)
        return 5;
    ctp = dispatch_context_alloc(dpp);
    while (ctp && (ctp = dispatch_block(ctp)))
        (void) dispatch_handler(ctp);
    return 6;
}

/* --file-map-child: map the slow file, which the kill must interrupt. A MAP
 * that ends first ends the child with 5 (failed) or 6 (done), not SIGKILL.
 */
int kill_file_map_child(void)
{
    int fd = open(KILL_FILE_PATH, O_RDONLY);

    if (fd < 0)
        return 4;
    return mmap(NULL, KILL_FILE_BYTES, PROT_READ, MAP_PRIVATE, fd, 0) ==
                   MAP_FAILED
               ? 5
               : 6;
}

/* SIGUSR1 of --file-map-exec-child: replace the image with an idle one. */
static void kf_exec_handler(int signo)
{
    static char *const argv[] = {"syscall_testing", "--exec-ack-child", NULL};

    (void) signo;
    (void) execv("/bin/syscall_testing", argv);
    _exit(7);
}

static void *kf_map_thread(void *arg)
{
    (void) arg;
    (void) kill_file_map_child();
    return NULL;
}

/* --exec-ack-child: say 'X' on fd 4 (inherited across the exec of
 * --file-map-exec-child), then idle.
 */
int kill_exec_ack_child(void)
{
    if (write(4, "X", 1) != 1)
        return 4;
    for (;;)
        sleep_ms(5);
}

/* --file-map-exec-child: map the slow file from a second thread, and exec
 * --exec-ack-child on SIGUSR1, while that MAP is in roottask.
 */
int kill_file_map_exec_child(void)
{
    pthread_t th;

    if (signal(SIGUSR1, kf_exec_handler) == SIG_ERR ||
        pthread_create(&th, NULL, kf_map_thread, NULL) != 0)
        return 4;
    for (;;)
        sleep_ms(5);
}

/* --peer-map-child PID [tell]: map the slow file into process PID's address
 * space (_MEM_PEER), as a debugger or loader would; with tell, write 'P' on fd
 * 4 as the MAP is sent. Exit 0 if the MAP succeeded, 1 if it failed, 4 if the
 * file could not be opened or fd 4 written.
 */
int kill_peer_map_child(const char *pid_arg, bool tell)
{
    struct {
        struct _mem_peer peer;
        struct _mem_map map;
    } msg;
    struct _mem_map_reply reply;
    int fd = open(KILL_FILE_PATH, O_RDONLY);

    if (fd < 0)
        return 4;
    memset(&msg, 0, sizeof msg);
    msg.peer.type = _MEM_PEER;
    msg.peer.peer_msg_len = sizeof msg.peer;
    msg.peer.pid = (uint32_t) atoi(pid_arg);
    msg.map.type = _MEM_MAP;
    msg.map.len = KILL_FILE_BYTES;
    msg.map.prot = PROT_READ;
    msg.map.flags = MAP_PRIVATE;
    msg.map.fd = fd;
    if (tell && write(4, "P", 1) != 1)
        return 4;
    return msg_sendnc(VM_COID, &msg, sizeof msg, &reply, sizeof reply) == -1;
}


/* Read one byte from fd, which is non-blocking, for at most limit_ns. */
static int kb_read_byte(int fd, char *c, uint64_t limit_ns)
{
    uint64_t t0 = test_mono_ns();

    while (read(fd, c, 1) != 1) {
        if (errno != EAGAIN || test_mono_ns() - t0 > limit_ns)
            return 0;
        sleep_ms(2);
    }
    return 1;
}

/* Spawn child argv with its fd 4 the write end of a new non-blocking pipe,
 * whose read end goes to *rd. Return its pid, or -1.
 */
static pid_t kb_spawn_piped(char **argv, int *rd)
{
    posix_spawn_file_actions_t fa;
    int p[2];
    pid_t pid = -1;

    if (pipe(p) != 0)
        return -1;
    if (posix_spawn_file_actions_init(&fa) == 0) {
        if (posix_spawn_file_actions_adddup2(&fa, p[1], 4) != 0 ||
            posix_spawn(&pid, "/bin/syscall_testing", &fa, NULL, argv, NULL) !=
                0)
            pid = -1;
        (void) posix_spawn_file_actions_destroy(&fa);
    }
    (void) close(p[1]);
    if (pid == -1 || fcntl(p[0], F_SETFL, O_NONBLOCK) == -1) {
        (void) close(p[0]);
        if (pid != -1) {
            int status;

            (void) kill(pid, SIGKILL);
            (void) kb_reap(pid, &status, KILL_BUSY_OUTLIVE_NS);
        }
        return -1;
    }
    *rd = p[0];
    return pid;
}


/* Also runnable alone with --slow-file-server read-timeout-test. */
static int test_file_read_server_timeout(void)
{
    const char *name = "file_read_server_timeout";
    char *server_args[] = {"syscall_testing", "--slow-file-server",
                           "read-timeout", NULL};
    char *client_args[] = {"syscall_testing", "--slow-file-server",
                           "read-timeout-client", NULL};
    int rd = -1, status;
    pid_t server = kb_spawn_piped(server_args, &rd);
    pid_t client;
    char ready;
    const char *failure = NULL;

    if (server == -1 || !kb_read_byte(rd, &ready, KILL_FILE_WAIT_NS) ||
        ready != 'R')
        failure = "file server did not start";
    else if (posix_spawn(&client, "/bin/syscall_testing", NULL, NULL,
                         client_args, NULL) != 0)
        failure = "could not start mapping child";
    else if (!kb_reap(client, &status, KILL_BUSY_GIVE_UP_NS)) {
        failure = "mapping child exceeded its deadline";
        (void) kill(client, SIGKILL);
        (void) kb_reap(client, &status, KILL_BUSY_GIVE_UP_NS);
    } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        failure = "expected MAP_FAILED with ETIMEDOUT after one offset read";

    if (server != -1) {
        (void) kill(server, SIGKILL);
        if (!kb_reap(server, &status, KILL_BUSY_GIVE_UP_NS) && !failure)
            failure = "file server did not exit";
    }
    if (rd != -1)
        (void) close(rd);
    check(!failure, name, failure ? failure : "one offset read, ETIMEDOUT");
    return failure != NULL;
}

/* How a kb_kill_file_map case is set up. */
struct kb_file_case {
    const char *name;
    const char *server_mode; /* --slow-file-server argument, or NULL */
    int peers;               /* MAPs another process makes for the victim */
    char wait_for;           /* what the server writes once the kill is due */
    bool gauges;             /* check soul.connect.used and mmapfd.objects */
    bool exec;               /* the victim execs before the kill */
    uint64_t hold_ns;        /* how long the server holds its answer */
    unsigned kill_ms;        /* from wait_for to the kill; 0 means 200 */
};

/* The gauges a kill must leave as they were: the kernel's connections and
 * roottask's mapped-file objects. 0 when they could be read.
 */
static int kb_file_gauges3(long *conn, long *objects, long *zombies)
{
    static const char *const keys[] = {"soul.connect.used", "mmapfd.objects",
                                       "mmapfd.zombies"};
    long v[3];
    int rc = kstats_quiet(-1, keys, v, 3);

    *conn = v[0];
    *objects = v[1];
    if (zombies)
        *zombies = v[2];
    return rc;
}

static int kb_file_gauges(long *conn, long *objects)
{
    return kb_file_gauges3(conn, objects, NULL);
}

/* kb_file_gauges once they hold still, with no mapped-file object left for
 * roottask's cleaner (mmapfd.zombies 0): five equal samples 100 ms apart, for
 * at most KILL_GAUGE_WAIT_NS. The previous case's mapped-file objects, and
 * their connections to its server, may still be going, and a baseline taken
 * then drops under them.
 */
static int kb_file_gauges_settled(long *conn, long *objects)
{
    long c0 = -1, o0 = -1, zombies = -1;
    int same = 0;

    for (uint64_t t0 = test_mono_ns();
         test_mono_ns() - t0 < KILL_GAUGE_WAIT_NS; sleep_ms(100)) {
        if (kb_file_gauges3(conn, objects, &zombies) != 0)
            return -1;
        same = *conn == c0 && *objects == o0 && zombies == 0 ? same + 1 : 0;
        if (same == 4)
            return 0;
        c0 = *conn;
        o0 = *objects;
    }
    return -1;
}

/* A SIGKILL that lands while roottask fills a 64 MiB MAP of the victim from a
 * slow file must reap the victim, and see it gone, within the usual limit, as
 * kill_during_map requires. With peers, the MAP is made by another process
 * into the victim's address space (_MEM_PEER): it held the victim's process
 * lock throughout, so the kill could not even start the exit until the MAP was
 * over; a second such MAP held that lock while it waited for the first one's
 * address space. Otherwise the victim makes the MAP itself, and roottask read
 * each run of the file in one request, which the exit's unmap had to wait for:
 * the victim was reaped at once but stayed until the read was over. With a
 * server that holds its answer (server_mode), the kill lands while roottask
 * waits for that answer; once the server has answered, the connections and
 * mapped-file objects must be back where they were before the server started.
 */
static void kb_kill_file_map(const struct kb_file_case *fc)
{
    const char *name = fc->name;
    char *server_argv[] = {"syscall_testing", "--slow-file-server",
                           (char *) fc->server_mode, NULL};
    char *map_argv[] = {"syscall_testing",
                        fc->exec ? "--file-map-exec-child" : "--file-map-child",
                        NULL};
    char *idle_argv[] = {"syscall_testing", "--slow-reap-child", NULL};
    char pidarg[16], c, detail[256];
    char *peer_argv[] = {"syscall_testing", "--peer-map-child", pidarg, NULL};
    char *tell_argv[] = {"syscall_testing", "--peer-map-child", pidarg, "tell",
                         NULL};
    pid_t server, victim = -1, mapper[2] = {-1, -1};
    int rd = -1, mrd = -1, vrd = -1, status = 0, mstatus = 0, reaped = 0, kill_rc = -1;
    uint64_t t0, t_wait = 0, kill_ns = 0, waited = 0, gone_ns = 0;
    long conn0 = -1, obj0 = -1, conn = -1, obj = -1;
    bool gone = false, checked = false;

    if (fc->gauges && kb_file_gauges_settled(&conn0, &obj0) != 0) {
        test_fail(name, "/sys/kstats unreadable or not settling");
        return;
    }
    server = kb_spawn_piped(server_argv, &rd);
    if (server == -1 || !kb_read_byte(rd, &c, KILL_FILE_WAIT_NS) || c != 'R') {
        test_fail(name, "the slow file server did not start");
        goto out;
    }
    if (fc->exec ? (victim = kb_spawn_piped(map_argv, &vrd)) == -1
                 : posix_spawn(&victim, "/bin/syscall_testing", NULL, NULL,
                               fc->peers ? idle_argv : map_argv, NULL) != 0) {
        victim = -1;
        test_fail(name, "spawn of the victim failed");
        goto out;
    }
    (void) snprintf(pidarg, sizeof pidarg, "%d", (int) victim);
    for (int i = 0; i < fc->peers; i++) {
        /* The first lets the victim start; the second MAP comes once the
         * first one's fill has begun, and waits for it.
         */
        if (i == 0)
            sleep_ms(50);
        else if (!kb_read_byte(rd, &c, KILL_FILE_WAIT_NS) || c != 'S') {
            test_fail(name, "the first MAP never reached the file's server");
            goto out;
        }
        if (i == 0 ? posix_spawn(&mapper[i], "/bin/syscall_testing", NULL,
                                 NULL, peer_argv, NULL) != 0
                   : (mapper[i] = kb_spawn_piped(tell_argv, &mrd)) == -1) {
            mapper[i] = -1;
            test_fail(name, "spawn of a mapper failed");
            goto out;
        }
    }
    /* The second mapper says when it sends its MAP, and is then held in
     * roottask, reply-blocked on its memory manager connection (received, not
     * queued; a block on the pipe write is not that), while the MAP waits for
     * the first one. Roottask tries the address-space lock right after it
     * receives the MAP; the 200 ms below is for that.
     */
    if (fc->peers == 2 && (!kb_read_byte(mrd, &c, KILL_FILE_WAIT_NS) ||
                           c != 'P' ||
                           !thread_blocks_on(mapper[1], (int) VM_COID))) {
        test_fail(name, "the second MAP was never sent");
        goto out;
    }
    if (fc->peers < 2 &&
        (!kb_read_byte(rd, &c, KILL_FILE_WAIT_NS) || c != fc->wait_for)) {
        test_fail(name, "the MAP never reached the file's server");
        goto out;
    }
    t_wait = test_mono_ns();
    sleep_ms(fc->kill_ms ? fc->kill_ms : 200); /* inside the MAP or the hold */

    /* A mapper ends when its MAP does: one that has ended was not killed in
     * the middle of it.
     */
    for (int i = 0; i < fc->peers; i++) {
        if (waitpid(mapper[i], &mstatus, WNOHANG) == mapper[i]) {
            mapper[i] = -1;
            (void) snprintf(detail, sizeof detail,
                            "MAP %d was over before the kill (mapper status "
                            "0x%x)",
                            i + 1, mstatus);
            test_fail(name, detail);
            goto out;
        }
    }
    if (fc->exec) {
        /* The exec drops the address space the MAP was for, and the new
         * image never asked for the file: once the server has answered and is
         * gone, no mapped-file object may be left for it.
         */
        bool back = false, answered = false, filled = false;

        (void) kill(victim, SIGUSR1);
        /* The new image says it runs ('X'); the server must still be holding
         * the mapping's answer then ('m' once it gave it).
         */
        if (!kb_read_byte(vrd, &c, KILL_FILE_WAIT_NS) || c != 'X' ||
            kb_read_byte(rd, &c, 0)) {
            test_fail(name, "the exec did not finish inside the server's hold");
            t_wait = 0;
            goto out;
        }
        /* Long enough after the answer for a fill of the whole file into the
         * new image (KILL_FILE_EXEC_FILL_NS), which would keep the object.
         */
        while (test_mono_ns() - t_wait < fc->hold_ns + KILL_FILE_EXEC_FILL_NS)
            sleep_ms(50);
        /* The server gave its answer ('m'); a read of the file after it ('S')
         * is the stale MAP filling the new image.
         */
        while (kb_read_byte(rd, &c, 0)) {
            answered |= c == 'm';
            filled |= c == 'S';
        }
        if (!answered || filled) {
            (void) snprintf(detail, sizeof detail,
                            "after the exec: server answered=%d, stale fill "
                            "read the file=%d",
                            answered, filled);
            test_fail(name, detail);
            t_wait = 0;
            goto out;
        }
        (void) kill(server, SIGKILL);
        (void) kb_reap(server, &mstatus, KILL_BUSY_OUTLIVE_NS);
        for (t0 = test_mono_ns();
             !kb_process_gone(server) && test_mono_ns() - t0 < KILL_BUSY_OUTLIVE_NS;)
            sleep_ms(10);
        server = -1;
        for (t0 = test_mono_ns();
             test_mono_ns() - t0 < KILL_GAUGE_WAIT_NS && !back; sleep_ms(50))
            back = kb_file_gauges(&conn, &obj) == 0 && obj == obj0;
        if (!back || waitpid(victim, &status, WNOHANG) != 0) {
            (void) snprintf(detail, sizeof detail,
                            "after the exec: victim alive=%d, mmapfd.objects "
                            "%ld -> %ld",
                            waitpid(victim, &status, WNOHANG) == 0, obj0, obj);
            printf("  INFO  %s: %s\n", name, detail);
            test_fail(name, detail);
            t_wait = 0;
            goto out;
        }
    }
    t0 = test_mono_ns();
    kill_rc = kill(victim, SIGKILL) != 0 ? errno : 0;
    kill_ns = test_mono_ns() - t0;
    reaped = kb_reap(victim, &status, KILL_BUSY_LIMIT_NS);
    waited = test_mono_ns() - t0;
    if (!reaped)
        reaped = kb_reap(victim, &status, KILL_BUSY_OUTLIVE_NS);
    if (reaped) {
        /* Reaped is not gone: the exit frees the address space after it. */
        while (!(gone = kb_process_gone(victim)) &&
               test_mono_ns() - t0 <= KILL_BUSY_OUTLIVE_NS)
            sleep_ms(2);
        gone_ns = test_mono_ns() - t0;
        victim = -1;
    }
    (void) snprintf(detail, sizeof detail,
                    "kill errno %d took %llu ms; victim reaped=%d after %llu "
                    "ms, gone=%d after %llu ms (limit %llu), status 0x%x",
                    kill_rc, (unsigned long long) (kill_ns / 1000000), reaped,
                    (unsigned long long) (waited / 1000000), gone,
                    (unsigned long long) (gone_ns / 1000000),
                    (unsigned long long) (KILL_BUSY_LIMIT_NS / 1000000),
                    status);
    checked = kill_rc == 0 && reaped && waited <= KILL_BUSY_LIMIT_NS && gone &&
              gone_ns <= KILL_BUSY_LIMIT_NS && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGKILL;
    if (!fc->gauges) {
        printf("  INFO  %s: %s\n", name, detail);
        check(checked, name, detail);
    }
out:
    if (victim != -1) {
        (void) kill(victim, SIGKILL);
        (void) kb_reap(victim, &status, KILL_BUSY_OUTLIVE_NS);
    }
    for (int i = 0; i < 2; i++) {
        if (mapper[i] != -1 &&
            !kb_reap(mapper[i], &mstatus, KILL_BUSY_OUTLIVE_NS)) {
            (void) kill(mapper[i], SIGKILL);
            (void) kb_reap(mapper[i], &mstatus, KILL_BUSY_OUTLIVE_NS);
        }
    }
    if (server != -1) {
        /* Let a held answer go first: what roottask does with it is part of
         * what the gauges check.
         */
        while (fc->gauges && t_wait &&
               test_mono_ns() - t_wait < fc->hold_ns + 500000000ULL)
            sleep_ms(50);
        if (checked && fc->wait_for == 'S' && fc->server_mode &&
            (!kb_read_byte(rd, &c, KILL_FILE_WAIT_NS) || c != 'E')) {
            (void) snprintf(detail + strlen(detail),
                            sizeof detail - strlen(detail),
                            "; the late write was %s",
                            c == 'A' ? "accepted" : "not reported");
            checked = false;
        }
        (void) kill(server, SIGKILL);
        (void) kb_reap(server, &status, KILL_BUSY_OUTLIVE_NS);
        for (t0 = test_mono_ns();
             !kb_process_gone(server) && test_mono_ns() - t0 < KILL_BUSY_OUTLIVE_NS;)
            sleep_ms(10);
    }
    if (rd != -1)
        (void) close(rd);
    if (mrd != -1)
        (void) close(mrd);
    if (vrd != -1)
        (void) close(vrd);
    if (fc->gauges && checked) {
        bool back = false;

        for (t0 = test_mono_ns();
             test_mono_ns() - t0 < KILL_GAUGE_WAIT_NS && !back; sleep_ms(50))
            back = kb_file_gauges(&conn, &obj) == 0 && conn == conn0 &&
                   obj == obj0;
        (void) snprintf(detail + strlen(detail), sizeof detail - strlen(detail),
                        "; soul.connect.used %ld -> %ld, mmapfd.objects %ld "
                        "-> %ld",
                        conn0, conn, obj0, obj);
        printf("  INFO  %s: %s\n", name, detail);
        check(back, name, detail);
    } else if (fc->gauges && t_wait) {
        printf("  INFO  %s: %s\n", name, detail);
        test_fail(name, detail);
    }
}

/* --file-read-kill: a kill while the file's server holds the answer to a read
 * of the victim's MAP for 10 s (a debug-inject stage, for its length).
 */
void test_kill_file_read_hold(void)
{
    /* The second kill comes once the fill's timed-out reads are down to a
     * page (seven of 200 ms, from 256 KiB) and it retries one page at a time:
     * no wait of those may hold the exit past the limit.
     */
    static const struct kb_file_case held[] = {
        {"kill_during_held_file_read", "read-hold", 0, 'S', true, false,
         KILL_FILE_HOLD_READ_MS * 1000000ULL, 0},
        {"kill_during_held_file_page_retry", "read-hold", 0, 'S', true, false,
         KILL_FILE_HOLD_READ_MS * 1000000ULL, 2800},
    };

    for (size_t i = 0; i < sizeof held / sizeof held[0]; i++)
        kb_kill_file_map(&held[i]);
}

/* A spawn request of an unknown subtype must be refused with ENOSYS, and
 * roottask must log the refusal with the sender's pid. The log is rate limited
 * (the first eight and every 64th), so when the first is not logged 64 more
 * are sent.
 */
static void test_kill_bad_spawn_subtype(void)
{
    const char *name = "kill_bad_spawn_subtype";
    proc_posixspawn_t msg;
    char want[64], detail[160];
    int sent = 0, wrong = 0, last = 0;
    bool logged = false;

    (void) snprintf(want, sizeof want, "subtype 0x7e57 from pid %d ",
                    (int) getpid());
    memset(&msg, 0, sizeof msg);
    msg.i.type = _PROC_POSIX_SPAWN;
    msg.i.subtype = 0x7e57;
    static const int batches[] = {1, 64};

    for (size_t b = 0; b < 2 && !logged; b++) {
        char *log;

        for (int i = 0; i < batches[b]; i++, sent++) {
            if (msg_sendnc(ROOTTASK_COID, &msg, sizeof msg, NULL, 0) != -1 ||
                errno != ENOSYS) {
                wrong++;
                last = errno;
            }
        }
        if ((log = eh_read_log())) {
            logged = strstr(log, want) != NULL;
            free(log);
        }
    }
    (void) snprintf(detail, sizeof detail,
                    "%d sent, %d not ENOSYS (last errno %d), logged=%d", sent,
                    wrong, last, logged);
    printf("  INFO  %s: %s\n", name, detail);
    check(wrong == 0 && logged, name, detail);
}

void test_kill_busy_normal(void)
{
    kb_kill_rounds("kill_busy", kstats_value(KB_REPLY_REFUSALS));
    test_kill_busy_under_spawn();
}

void test_kill_busy(void)
{
    kb_kill_rounds("kill_busy", kstats_value(KB_REPLY_REFUSALS));
    test_kill_deaf();
    test_kill_busy_under_spawn();
    test_kill_resolving();
    test_kill_creating();
    static const struct kb_file_case cases[] = {
        {"kill_during_file_read", NULL, 0, 'S', false, false, 0, 0},
        {"kill_during_peer_map", NULL, 1, 'S', false, false, 0, 0},
        {"kill_during_two_peer_maps", NULL, 2, 'S', false, false, 0, 0},
        {"kill_during_own_file_map", "mmap-hold", 0, 'M', true, false,
         KILL_FILE_HOLD_MS * 1000000ULL, 0},
        {"exec_during_own_file_map", "mmap-hold", 0, 'M', true, true,
         KILL_FILE_HOLD_MS * 1000000ULL, 0},
    };

    (void) test_file_read_server_timeout();
    test_kill_bad_spawn_subtype();
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        kb_kill_file_map(&cases[i]);
}

/* --big-map-child: say so on fd 4, wait for a byte on fd 3, then make one MAP
 * of KILL_MAP_BYTES whose pages roottask zeroes before it answers (preload is
 * the whole length), and wait for the kill.
 */
int kill_map_child(void)
{
    mem_map_t msg;
    char go;

    if (write(4, "R", 1) != 1 || read(3, &go, 1) != 1)
        return 4;
    memset(&msg, 0, sizeof msg);
    msg.i.type = _MEM_MAP;
    msg.i.len = KILL_MAP_BYTES;
    msg.i.prot = PROT_READ | PROT_WRITE;
    msg.i.flags = MAP_PRIVATE | MAP_ANON;
    msg.i.fd = NOFD;
    msg.i.preload = KILL_MAP_BYTES;
    (void) msg_sendnc(VM_COID, &msg.i, sizeof msg.i, &msg.o, sizeof msg.o);
    for (;;)
        (void) sleep(1000);
}

/* The state of pid's first thread (STATE_*), -1 once it is gone, or -1 minus
 * the errno of a lookup that could not tell: tells a victim whose thread is
 * still blocked from one only waiting to be reaped.
 */
static int kb_first_thread_state(pid_t pid)
{
    char path[32];
    procfs_status st = {.tid = 1};
    int fd, rc, state;

    snprintf(path, sizeof path, "/proc/%d", (int) pid);
    if ((fd = open(path, O_RDONLY)) < 0)
        return errno == ENOENT || errno == ESRCH ? -1 : -1 - errno;
    rc = devctl(fd, DEVCTL_PROC_TIDSTATUS, &st, sizeof st, NULL);
    state = rc == ESRCH ? -1 : rc != EOK ? -1 - rc : st.tid == 1 ? st.state : -1;
    (void) close(fd);
    return state;
}

/* Whether /proc/<pid> is gone: its lookup fails with ENOENT or ESRCH. */
bool kb_process_gone(pid_t pid)
{
    char path[32];
    int fd;

    snprintf(path, sizeof path, "/proc/%d", (int) pid);
    if ((fd = open(path, O_RDONLY)) >= 0) {
        (void) close(fd);
        return false;
    }
    return errno == ENOENT || errno == ESRCH;
}

/* A SIGKILL that lands while roottask zeroes the pages of a large MAP for the
 * victim must still reap the victim, and see it gone, within the usual limit.
 * The MAP holds the victim's address space lock, which the exit's unmap needs;
 * zeroing on to the end of the run kept the exit waiting for as long as the
 * MAP took, holding the victim's process lock meanwhile. The debug
 * fault-injection call makes each page of that MAP take 2 ms longer, so the
 * MAP lasts about 4 s and the kill lands in the middle of it.
 */
static void test_kill_during_map(void)
{
    const char *name = "kill_during_map";
    char *argv[] = {"syscall_testing", "--big-map-child", NULL};
    posix_spawn_file_actions_t fa;
    int to_child[2], from_child[2], status = 0, reaped, late_state = 0;
    bool late = false;
    char pidarg[16], ready = 0, detail[160];
    uint64_t t0, waited, gone_ns = 0;
    bool gone = false;
    pid_t pid;

    if (inject_run("alloc-status", NULL, NULL) != 0) {
        test_skip(name, "fault injection unavailable");
        return;
    }
    if (pipe(to_child) != 0 || pipe(from_child) != 0 ||
        posix_spawn_file_actions_init(&fa) != 0 ||
        posix_spawn_file_actions_adddup2(&fa, to_child[0], 3) != 0 ||
        posix_spawn_file_actions_adddup2(&fa, from_child[1], 4) != 0 ||
        posix_spawn(&pid, "/bin/syscall_testing", &fa, NULL, argv, NULL) != 0) {
        test_fail(name, "pipe or spawn failed");
        return;
    }
    (void) posix_spawn_file_actions_destroy(&fa);
    (void) close(to_child[0]);
    (void) close(from_child[1]);
    (void) snprintf(pidarg, sizeof pidarg, "%d", (int) pid);
    if (read(from_child[0], &ready, 1) != 1 ||
        inject_run("slow-kpage-zero", pidarg, KILL_MAP_SLOW) != 0 ||
        write(to_child[1], "G", 1) != 1 ||
        inject_run("site-wait", "kpage-zero", NULL) != 0) {
        test_fail(name, "the victim's MAP never reached the slowed zeroing");
        (void) kill(pid, SIGKILL);
        (void) kb_reap(pid, &status, KILL_BUSY_OUTLIVE_NS);
        goto out;
    }
    sleep_ms(100); /* well inside the MAP */
    t0 = test_mono_ns();
    (void) kill(pid, SIGKILL);
    reaped = kb_reap(pid, &status, KILL_BUSY_LIMIT_NS);
    waited = test_mono_ns() - t0;
    if (!reaped) {
        late_state = kb_first_thread_state(pid);
        late = true;
        (void) inject_run("site-release", "kpage-zero", NULL);
        reaped = kb_reap(pid, &status, KILL_BUSY_OUTLIVE_NS);
        waited = test_mono_ns() - t0;
    } else {
        /* The reap comes before the exit has freed the address space; the
         * victim is gone, and a request about it answered, only once that is
         * done, which must not wait for the MAP to zero the rest of its pages.
         * Looked at before anything is printed, within the same limit.
         */
        while (!(gone = kb_process_gone(pid)) &&
               test_mono_ns() - t0 <= KILL_BUSY_LIMIT_NS)
            sleep_ms(2);
        gone_ns = test_mono_ns() - t0;
    }
    (void) snprintf(detail, sizeof detail,
                    "reaped=%d after %llu ms (limit %llu), status 0x%x", reaped,
                    (unsigned long long) (waited / 1000000),
                    (unsigned long long) (KILL_BUSY_LIMIT_NS / 1000000), status);
    if (late) {
        size_t len = strlen(detail);

        if (late_state >= 0)
            (void) snprintf(detail + len, sizeof detail - len,
                            "; at the limit its first thread was in state %d",
                            late_state);
        else if (late_state == -1)
            (void) snprintf(detail + len, sizeof detail - len,
                            "; at the limit its first thread was gone");
        else
            (void) snprintf(detail + len, sizeof detail - len,
                            "; its thread state was unavailable (errno %d)",
                            -1 - late_state);
    }
    printf("  INFO  %s: %s\n", name, detail);
    check(reaped && waited <= KILL_BUSY_LIMIT_NS && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGKILL,
          name, detail);
    if (reaped && !late) {
        char gone_detail[96];

        (void) snprintf(gone_detail, sizeof gone_detail,
                        "gone=%d after %llu ms (limit %llu)", gone,
                        (unsigned long long) (gone_ns / 1000000),
                        (unsigned long long) (KILL_BUSY_LIMIT_NS / 1000000));
        printf("  INFO  %s cleanup: %s\n", name, gone_detail);
        check(gone && gone_ns <= KILL_BUSY_LIMIT_NS, "kill_during_map_cleanup",
              gone_detail);
    }
out:
    (void) inject_run("site-release", "kpage-zero", NULL);
    (void) close(to_child[1]);
    (void) close(from_child[0]);
}

/* --create-once-child: wait for a byte on fd 3, start one thread, and wait for
 * the kill.
 */
int kill_create_once_child(void)
{
    pthread_t t;
    char go;

    if (read(3, &go, 1) != 1)
        return 4;
    if (pthread_create(&t, NULL, kb_thread_noop, NULL) == 0)
        (void) pthread_detach(t);
    for (;;)
        (void) sleep(1000);
}

/* Kill a process while one of its pthread_create calls is held in the window
 * where the new thread is in the thread vector but has not been started: the
 * exit's destroy pass must leave that thread to its creator, which is still
 * setting it up, rather than take it for an exited thread (it is STATE_DEAD
 * until it is readied) and free it. The victim must be reaped as SIGKILL once
 * the create is over.
 *
 * The hold is watched by one /bin/inject that stays alive until the case is
 * over. With /bin/inject runs ending during the hold, as site-wait does, the
 * kill was only carried out once the create had finished, and the window was
 * never reached.
 *
 * With join_stall, a kill's wake of the creator waiting in the create is held
 * too (STALL_FORCE_JOIN); returns whether the creator died inside that hold.
 */
static bool kill_during_create(const char *name, bool join_stall)
{
    char *argv[] = {"syscall_testing", "--create-once-child", NULL};
    const uint64_t limit = KILL_CREATE_STALL_NS + KILL_BUSY_LIMIT_NS +
                           (join_stall ? KILL_CREATE_JOIN_NS : 0);
    struct stall_watch watch = {.pid = -1, .events = -1, .release = -1};
    posix_spawn_file_actions_t fa;
    int go[2], status = 0, reaped;
    char pidarg[16], detail[128];
    pid_t pid = -1;
    uint64_t t0, waited;
    bool held = false;

    if (inject_run("alloc-status", NULL, NULL) != 0) {
        test_skip(name, "fault injection unavailable");
        return false;
    }
    if (pipe(go) != 0 || fcntl(go[1], F_SETFD, FD_CLOEXEC) == -1) {
        test_fail(name, "pipe failed");
        return false;
    }
    if (posix_spawn_file_actions_init(&fa) != 0 ||
        posix_spawn_file_actions_adddup2(&fa, go[0], 3) != 0 ||
        posix_spawn(&pid, "/bin/syscall_testing", &fa, NULL, argv, NULL) != 0)
        pid = -1;
    (void) posix_spawn_file_actions_destroy(&fa);
    (void) close(go[0]);
    if (pid == -1) {
        test_fail(name, "spawn failed");
        (void) close(go[1]);
        return false;
    }
    (void) snprintf(pidarg, sizeof pidarg, "%d", (int) pid);
    /* A victim that died before reading its byte must fail the case, not
     * raise SIGPIPE in this process.
     */
    (void) signal(SIGPIPE, SIG_IGN);
    if (inject_run("stall-thread-create", pidarg, KILL_CREATE_STALL_MS) != 0 ||
        (join_stall &&
         inject_run("stall-force-join", pidarg, KILL_CREATE_JOIN_MS) != 0) ||
        stall_watch_start(&watch, "thread-create") != 0 ||
        write(go[1], "G", 1) != 1 || !stall_watch_entered(&watch)) {
        test_fail(name, "the victim never reached the held thread create");
        (void) kill(pid, SIGKILL);
        (void) kb_reap(pid, &status, KILL_BUSY_OUTLIVE_NS);
        goto out;
    }

    /* The create is held: kill. The exit marks the victim and makes its passes
     * while the create spins, and the victim can only go once it has.
     */
    t0 = test_mono_ns();
    (void) kill(pid, SIGKILL);
    reaped = kb_reap(pid, &status, limit);
    waited = test_mono_ns() - t0;
    (void) snprintf(detail, sizeof detail,
                    "reaped=%d after %llu ms (limit %llu), status 0x%x", reaped,
                    (unsigned long long) (waited / 1000000),
                    (unsigned long long) (limit / 1000000), status);
    printf("  INFO  %s: %s\n", name, detail);
    check(reaped && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, name,
          detail);
    if (!reaped) {
        (void) kill(pid, SIGKILL);
        (void) kb_reap(pid, &status, KILL_BUSY_OUTLIVE_NS);
    }

    /* Held means the stalled wake was still waiting when the creator died: a
     * hold that only ran out proves nothing.
     */
    held = join_stall &&
           inject_run("site-status", "force-join-dead", NULL) == 0;
out:
    (void) close(go[1]);
    (void) signal(SIGPIPE, SIG_DFL);
    stall_watch_finish(&watch);
    (void) inject_run("site-release", "thread-create", NULL);
    if (join_stall)
        (void) inject_run("site-release", "force-join", NULL);
    return held;
}

static void test_kill_during_create(void)
{
    (void) kill_during_create("kill_during_thread_create", false);
}

/* --create-kill: the case, as a debug-inject stage. */
void test_kill_create(void)
{
    for (int i = 0; i < KILL_CREATE_ROUNDS; i++)
        test_kill_during_create();
}

/* The case again, with the kill's wake of the creator, which waits in the
 * create for its new thread to start, held until the creator has died: another
 * waker ends that wait first (the new thread, or a second kill pass), the
 * creator runs and reaps itself, and the held wake must then leave it alone.
 * Readied again, the creator ran on in user mode once it had been freed, in an
 * address space already gone, and its faults were charged to whichever process
 * had the freed process_t next (a debug kernel now stops at the first such
 * fault). A round whose only wake comes from the kill's own destroy pass, which
 * holds the creator's destroy claim, is not held; one round in all must be. A
 * plain round afterwards must still be reaped as SIGKILL.
 */
void test_kill_create_join(void)
{
    char detail[64];
    int held = 0;

    for (int i = 0; i < KILL_CREATE_JOIN_ROUNDS; i++)
        held += kill_during_create("kill_during_thread_create_join", true);
    (void) snprintf(detail, sizeof detail, "held in %d of %d rounds", held,
                    KILL_CREATE_JOIN_ROUNDS);
    printf("  INFO  kill_during_thread_create_join: %s\n", detail);
    check(held > 0,
          "kill_during_thread_create_join: a kill's wake of the waiting "
          "creator was held",
          detail);
    test_kill_during_create();
}

/* --map-kill: the debug-inject stage's case alone. */
void test_kill_map(void)
{
    test_kill_during_map();
}
