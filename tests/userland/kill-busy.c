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
 * object behind. kill_during_held_peer_file_map,
 * kill_during_held_peer_file_stat and kill_during_held_own_file_stat kill the
 * victim while the server holds the answer to the mmap or to the stat after it;
 * a peer's MAP must then fail with ESRCH. file_map_stale_stat has the server
 * answer the first of two MAPs' stats last, with an older size, which must not
 * replace the newer one. file_map_reused_slot, in the debug-inject stage, reaps
 * a victim while the server holds the answer to its mmap and gives its slot to
 * a new process, whose own MAP must not wait for the dead victim's request.
 * exec_during_held_map, there too, execs while roottask holds a MAP or an unmap
 * it has received and not yet locked the address space for, once for each kind
 * of MAP and once for the unmap: none may reach the new image.
 * kill_bad_spawn_subtype sends roottask a spawn request of an unknown subtype,
 * which it must refuse with ENOSYS and log.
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
/* The held interleaving is rare (about one round in four): the rounds go on,
 * up to this many, until one is held.
 */
#define KILL_CREATE_JOIN_ROUNDS_MAX 24
#define KB_STR_(x) #x
#define KB_STR(x) KB_STR_(x)
/* The slow file: its size, and how its server answers a read, a chunk at a
 * time with a pause after each, so a read of the whole file takes over 2 s.
 */
#define KILL_FILE_BYTES (64UL * 1024 * 1024)
#define KILL_FILE_CHUNK (64 * 1024)
#define KILL_FILE_CHUNK_MS 2
#define KILL_FILE_SLOW_FILL 4 /* slow-fill: that many times the pause per chunk */
#define KILL_FILE_MOUNT "/kill-busy-file"
#define KILL_FILE_PATH KILL_FILE_MOUNT "/f"
#define KILL_FILE_WAIT_NS 20000000000ULL /* for the server and its first read */
#define KILL_FILE_HOLD_MS 3000   /* --slow-file-server mmap-hold: the mmap held */
#define KILL_FILE_HOLD_READ_MS 10000 /* read-hold: the first read's answer held */
#define KILL_FILE_HOLD_LONG_MS 10000 /* mmap-long: the mmap held */
#define KILL_REUSE_HOLD_MS 3000      /* a relock's hold of the lock it took */
#define KILL_REUSE_SPAWNS 32         /* children to find the victim's slot */
#define KILL_GAUGE_WAIT_NS 8000000000ULL /* for the gauges to return */
#define KILL_FILE_EXEC_FILL_NS 8000000000ULL /* a whole fill of the file */
#define KILL_ARM_TRIES 3             /* arming a kill of a file MAP */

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

/* --slow-file-server [mmap-hold|mmap-long|stat-hold|stat-order|read-hold|
 * read-timeout|slow-fill]: serve KILL_FILE_PATH, a file of KILL_FILE_BYTES
 * zeros whose reads take KILL_FILE_CHUNK_MS for each KILL_FILE_CHUNK, or
 * KILL_FILE_SLOW_FILL times that with slow-fill. Writes 'R' on fd 4
 * once it is attached and 'S' when the first read begins. With mmap-hold it
 * writes 'M' when roottask first asks it for a mapping (_IO_MMAP) and answers
 * KILL_FILE_HOLD_MS later, writing 'm' as it does; mmap-long is the same with
 * KILL_FILE_HOLD_LONG_MS. With stat-hold it holds the first stat after an mmap,
 * the one roottask makes for that mapping, KILL_FILE_HOLD_MS, writing 'M' and
 * 'm' the same way. With stat-order the first such stat is held until the
 * second one after it, and then reports a file of one page. With read-hold the
 * first read is answered KILL_FILE_HOLD_READ_MS late. In read-timeout mode
 * offset reads return ETIMEDOUT and an ordinary read returns their count.
 */
static unsigned char kf_zero[KILL_FILE_CHUNK]; /* bss, not the image */
static int kf_reads, kf_mmaps;
static bool kf_stat_held;
static int kf_parked_stat; /* stat-order: the rcvid of the stat held back */
static int kf_later_stats; /* stat-order: the stats after that one */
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
    /* The first stat after an mmap is roottask's, for that mapping. */
    if (kf_mmaps && !kf_stat_held && !strcmp(kf_mode, "stat-hold")) {
        kf_stat_held = true;
        (void) write(4, "M", 1);
        sleep_ms(KILL_FILE_HOLD_MS);
        (void) write(4, "m", 1);
    }
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.st_ino = 9;
    msg->o.st_dev = 0x4b42;
    msg->o.st_mode = S_IFREG | 0644;
    msg->o.st_nlink = 1;
    msg->o.st_size = (off_t) KILL_FILE_BYTES;
    if (kf_mmaps && !strcmp(kf_mode, "stat-order") && !kf_stat_held) {
        if (!kf_parked_stat) {
            kf_parked_stat = ctp->rcvid;
            (void) write(4, "M", 1);
            return IOSERV_NOREPLY;
        }
        /* The second MAP's stat is answered as it is. The one after, sent once
         * that MAP is over, releases the first MAP's, with the one page the
         * file had before.
         */
        if (++kf_later_stats == 2) {
            kf_stat_held = true;
            msg->o.st_size = __PAGESIZE;
            (void) msg_reply(kf_parked_stat, EOK, &msg->o, sizeof msg->o);
            msg->o.st_size = (off_t) KILL_FILE_BYTES;
        }
    }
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
        sleep_ms(KILL_FILE_CHUNK_MS *
                 (strcmp(kf_mode, "slow-fill") ? 1 : KILL_FILE_SLOW_FILL));
    }
    (void) msg_reply(ctp->rcvid, (int) n, NULL, 0);
    return IOSERV_NOREPLY;
}

/* Roottask's mmap of the file: give it a binding of its own to read through. */
static int kf_mmap(ioserv_context_t *ctp, io_mmap_t *msg, void *ocb)
{
    static int first_coid;
    int rc;

    (void) ocb;
    /* stat-order: name the first binding again, so both MAPs reach one object.
     */
    if (first_coid && !strcmp(kf_mode, "stat-order")) {
        kf_mmaps++;
    } else {
        if ((rc = kf_open(ctp, NULL, NULL, NULL)) != EOK)
            return rc;
        first_coid = ctp->info.coid;
        if (!kf_mmaps++ && !strncmp(kf_mode, "mmap-", 5)) {
            (void) write(4, "M", 1);
            sleep_ms(!strcmp(kf_mode, "mmap-long") ? KILL_FILE_HOLD_LONG_MS
                                                   : KILL_FILE_HOLD_MS);
            (void) write(4, "m", 1);
        }
    }
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.coid = !strcmp(kf_mode, "stat-order") ? first_coid : ctp->info.coid;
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
static int kf_map_file(int type)
{
    int fd = open(KILL_FILE_PATH, O_RDONLY);

    if (fd < 0)
        return 4;
    return mmap(NULL, KILL_FILE_BYTES, PROT_READ, type, fd, 0) == MAP_FAILED
               ? 5
               : 6;
}

int kill_file_map_child(void)
{
    return kf_map_file(MAP_PRIVATE);
}

/* --file-map-shared-child: the same MAP shared, for which roottask asks for the
 * file's stat only after the mmap when the server gave no identity with it.
 */
int kill_file_map_shared_child(void)
{
    return kf_map_file(MAP_SHARED);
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

/* Send map to roottask as a MAP into process pid (_MEM_PEER). Return value: EOK
 * or the errno.
 */
static int kb_peer_map(pid_t pid, const struct _mem_map *map)
{
    struct {
        struct _mem_peer peer;
        struct _mem_map map;
    } msg;
    struct _mem_map_reply reply;

    memset(&msg, 0, sizeof msg);
    msg.peer.type = _MEM_PEER;
    msg.peer.peer_msg_len = sizeof msg.peer;
    msg.peer.pid = (uint32_t) pid;
    msg.map = *map;
    msg.map.type = _MEM_MAP;
    return msg_sendnc(VM_COID, &msg, sizeof msg, &reply, sizeof reply) == -1
               ? errno
               : EOK;
}

/* A child that waits for its parent's SIGUSR1 before it goes on. */
static volatile sig_atomic_t kb_go;

static void kb_go_handler(int signo)
{
    (void) signo;
    kb_go = 1;
}

/* --peer-map-child PID [tell|shared]: map the slow file into process PID's
 * address space (_MEM_PEER), as a debugger or loader would; with shared, make
 * the MAP shared. With tell, write 'B' on fd 4 before the file is opened and
 * 'O' once it is, then wait for SIGUSR1 and write 'P' as the MAP is sent. The
 * file's server answers one request at a time, so an open sent while it fills
 * another MAP waits for that fill to end: the file is opened before then.
 * Exit 0 if the MAP succeeded, 2 if it failed because the target was gone
 * (ESRCH), 1 if it failed otherwise, 4 if the file could not be opened or fd 4
 * written.
 */
int kill_peer_map_child(const char *pid_arg, const char *how)
{
    bool tell = how && !strcmp(how, "tell");
    struct _mem_map map;
    int fd, status;

    if (tell && (signal(SIGUSR1, kb_go_handler) == SIG_ERR ||
                 write(4, "B", 1) != 1))
        return 4;
    fd = open(KILL_FILE_PATH, O_RDONLY);
    if (fd < 0)
        return 4;
    if (tell) {
        if (write(4, "O", 1) != 1)
            return 4;
        while (!kb_go)
            sleep_ms(2);
    }
    memset(&map, 0, sizeof map);
    map.len = KILL_FILE_BYTES;
    map.prot = PROT_READ;
    map.flags = how && !strcmp(how, "shared") ? MAP_SHARED : MAP_PRIVATE;
    map.fd = fd;
    if (tell && write(4, "P", 1) != 1)
        return 4;
    status = kb_peer_map((pid_t) atoi(pid_arg), &map);
    return status == EOK ? 0 : status == ESRCH ? 2 : 1;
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

/* Kill pid and wait until it is not only reaped but gone. */
static void kb_kill_gone(pid_t pid)
{
    int status;

    (void) kill(pid, SIGKILL);
    (void) kb_reap(pid, &status, KILL_BUSY_OUTLIVE_NS);
    for (uint64_t t0 = test_mono_ns();
         !kb_process_gone(pid) && test_mono_ns() - t0 < KILL_BUSY_OUTLIVE_NS;)
        sleep_ms(10);
}

/* Whether the file gauges return to conn0 and obj0 in time (the connections are
 * not asked for when conn0 is negative); their last reading goes to *conn and
 * *obj.
 */
static bool kb_file_gauges_back(long conn0, long obj0, long *conn, long *obj)
{
    for (uint64_t t0 = test_mono_ns(); test_mono_ns() - t0 < KILL_GAUGE_WAIT_NS;
         sleep_ms(50)) {
        if (kb_file_gauges(conn, obj) == 0 && (conn0 < 0 || *conn == conn0) &&
            *obj == obj0)
            return true;
    }
    return false;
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
static bool kb_kill_file_map_once(const struct kb_file_case *fc, bool last)
{
    const char *name = fc->name;
    /* Two peers send a second MAP while the first one's fill runs; a slower
     * fill leaves a loaded host room to send it and to check that it waits.
     */
    char *server_argv[] = {"syscall_testing", "--slow-file-server",
                           (char *) (fc->server_mode ? fc->server_mode
                                     : fc->peers == 2 ? "slow-fill"
                                                      : NULL),
                           NULL};
    /* The stat case needs the stat that follows the mmap. */
    bool shared = fc->server_mode && !strcmp(fc->server_mode, "stat-hold");
    char *map_argv[] = {"syscall_testing",
                        fc->exec ? "--file-map-exec-child"
                        : shared ? "--file-map-shared-child"
                                 : "--file-map-child",
                        NULL};
    char *idle_argv[] = {"syscall_testing", "--slow-reap-child", NULL};
    char *ack_argv[] = {"syscall_testing", "--exec-ack-child", NULL};
    char pidarg[16], c, detail[384], steps[128] = "";
    char *peer_argv[] = {"syscall_testing", "--peer-map-child", pidarg,
                         shared ? "shared" : NULL, NULL};
    char *tell_argv[] = {"syscall_testing", "--peer-map-child", pidarg, "tell",
                         NULL};
    pid_t server = -1, victim = -1, mapper[2] = {-1, -1}, image = -1;
    int rd = -1, mrd = -1, vrd = -1, ird = -1, status = 0, mstatus = 0,
        reaped = 0, kill_rc = -1;
    uint64_t t0, t_wait = 0, kill_ns = 0, waited = 0, gone_ns = 0, t_fill = 0,
             t_told = 0;
    long conn0 = -1, obj0 = -1, conn = -1, obj = -1;
    bool gone = false, checked = false, armed = true;

    /* The image the victim execs stays mapped while the victim lives, and
     * processes running one image share its mapped-file object. Where no
     * process runs /bin/syscall_testing yet (the suite run from /usr), the
     * victim would add that object itself, so an idle process holds it from
     * before the first reading.
     */
    if (fc->exec && ((image = kb_spawn_piped(ack_argv, &ird)) == -1 ||
                     !kb_read_byte(ird, &c, KILL_FILE_WAIT_NS) || c != 'X')) {
        test_fail(name, "the idle copy of the new image did not start");
        goto out;
    }
    if (fc->gauges && kb_file_gauges_settled(&conn0, &obj0) != 0) {
        test_fail(name, "/sys/kstats unreadable or not settling");
        goto out;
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
    /* The second mapper opens the file now, while the server is idle, and
     * sends its MAP when told to.
     */
    if (fc->peers == 2 &&
        ((mapper[1] = kb_spawn_piped(tell_argv, &mrd)) == -1 ||
         !kb_read_byte(mrd, &c, KILL_FILE_WAIT_NS) || c != 'B' ||
         !kb_read_byte(mrd, &c, KILL_FILE_WAIT_NS) || c != 'O')) {
        test_fail(name, "the second mapper did not open the file");
        goto out;
    }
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
        if (i == 1)
            t_fill = test_mono_ns();
        if (i == 1) {
            t_told = test_mono_ns();
            if (kill(mapper[1], SIGUSR1) != 0) {
                test_fail(name, "the second mapper could not be told to map");
                goto out;
            }
        } else if (posix_spawn(&mapper[i], "/bin/syscall_testing", NULL, NULL,
                               peer_argv, NULL) != 0) {
            mapper[i] = -1;
            test_fail(name, "spawn of a mapper failed");
            goto out;
        }
    }
    /* The second mapper says when it sends its MAP, and is then held in
     * roottask, reply-blocked on its memory manager connection (received, not
     * queued; a block on the pipe write is not that), while the MAP waits for
     * the first one. Roottask tries the address-space lock right after it
     * receives the MAP; the 200 ms below is for that. Each step is timed, so a
     * setup that outlasts the first MAP says which step took the time.
     */
    if (fc->peers == 2) {
        uint64_t sent;
        bool ok, blocked;

        ok = kb_read_byte(mrd, &c, KILL_FILE_WAIT_NS) && c == 'P';
        sent = test_mono_ns();
        blocked = ok && thread_blocks_on(mapper[1], (int) VM_COID);
        (void) snprintf(
            steps, sizeof steps,
            "; mapper 2 told at %llu, sent at %llu, %s at %llu ms",
            (unsigned long long) ((t_told - t_fill) / 1000000),
            (unsigned long long) ((sent - t_fill) / 1000000),
            blocked ? "blocked" : "not seen blocked",
            (unsigned long long) ((test_mono_ns() - t_fill) / 1000000));
        if (!blocked) {
            (void) snprintf(detail, sizeof detail,
                            "the second MAP was never sent%s", steps);
            test_fail(name, detail);
            goto out;
        }
    }
    if (fc->peers < 2 &&
        (!kb_read_byte(rd, &c, KILL_FILE_WAIT_NS) || c != fc->wait_for)) {
        test_fail(name, "the MAP never reached the file's server");
        goto out;
    }
    if (fc->peers == 1)
        t_fill = test_mono_ns();
    t_wait = test_mono_ns();
    sleep_ms(fc->kill_ms ? fc->kill_ms : 200); /* inside the MAP or the hold */

    /* A mapper ends when its MAP does: one that has ended was not killed in
     * the middle of it.
     */
    for (int i = 0; i < fc->peers; i++) {
        if (waitpid(mapper[i], &mstatus, WNOHANG) == mapper[i]) {
            mapper[i] = -1;
            (void) snprintf(
                detail, sizeof detail,
                "MAP %d was over before the kill (mapper status "
                "0x%x), %llu ms after the first read began%s",
                i + 1, mstatus,
                (unsigned long long) ((test_mono_ns() - t_fill) / 1000000),
                steps);
            /* Arming did not hold: the fill ended before the kill could be
             * sent, so the kill never met the MAP. That is the fixture's
             * state, not what the kill does, and a fresh try arms it again;
             * the last try fails the case as before.
             */
            if (!last) {
                printf("  INFO  %s: %s; arming again\n", name, detail);
                armed = false;
            } else {
                test_fail(name, detail);
            }
            t_wait = 0;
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
        kb_kill_gone(server);
        server = -1;
        back = kb_file_gauges_back(-1, obj0, &conn, &obj);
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
    if (fc->peers)
        (void) snprintf(detail + strlen(detail), sizeof detail - strlen(detail),
                        "; the kill came %llu ms after the first read began",
                        (unsigned long long) ((t0 - t_fill) / 1000000));
    checked = kill_rc == 0 && reaped && waited <= KILL_BUSY_LIMIT_NS && gone &&
              gone_ns <= KILL_BUSY_LIMIT_NS && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGKILL;
    if (checked && fc->peers && fc->wait_for == 'M') {
        /* The server still holds the answer, so the mapper is still in its MAP;
         * once answered it is told that the target is gone.
         */
        pid_t over = waitpid(mapper[0], &mstatus, WNOHANG);
        bool pending = over == 0 && !kb_read_byte(rd, &c, 0);
        bool told = pending && kb_read_byte(rd, &c, KILL_FILE_WAIT_NS) &&
                    c == 'm' &&
                    kb_reap(mapper[0], &mstatus, KILL_BUSY_OUTLIVE_NS);

        if (told || over == mapper[0])
            mapper[0] = -1;
        checked = told && WIFEXITED(mstatus) && WEXITSTATUS(mstatus) == 2;
        (void) snprintf(detail + strlen(detail), sizeof detail - strlen(detail),
                        "; mapper pending at reap=%d, then answered=%d status "
                        "0x%x",
                        pending, told, mstatus);
    }
    if (!fc->gauges) {
        printf("  INFO  %s: %s\n", name, detail);
        check(checked, name, detail);
    }
out:
    if (victim != -1) {
        (void) kill(victim, SIGKILL);
        (void) kb_reap(victim, &status, KILL_BUSY_OUTLIVE_NS);
    }
    /* A second mapper never told to map waits for that forever. */
    if (mapper[1] != -1 && !t_told)
        (void) kill(mapper[1], SIGKILL);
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
        kb_kill_gone(server);
    }
    if (rd != -1)
        (void) close(rd);
    if (mrd != -1)
        (void) close(mrd);
    if (vrd != -1)
        (void) close(vrd);
    if (fc->gauges && checked) {
        bool back = kb_file_gauges_back(conn0, obj0, &conn, &obj);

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
    if (image != -1)
        kb_kill_gone(image);
    if (ird != -1)
        (void) close(ird);
    return armed;
}

/* kb_kill_file_map_once, armed again up to KILL_ARM_TRIES times when the MAP it
 * kills was over before the kill. The assertion on the kill is the same on
 * every try.
 */
static void kb_kill_file_map(const struct kb_file_case *fc)
{
    for (int try = 1; try <= KILL_ARM_TRIES; try++) {
        if (kb_kill_file_map_once(fc, try == KILL_ARM_TRIES))
            return;
    }
}

/* --slot-map-child: say 'R' on fd 4, wait for SIGUSR1, then time one MAP of
 * this process and say on fd 4 whether it took under KILL_BUSY_LIMIT_NS ('f')
 * or not ('s').
 */
int kill_slot_map_child(void)
{
    size_t len = (size_t) getpagesize();
    uint64_t t0, ns;
    void *map;

    if (signal(SIGUSR1, kb_go_handler) == SIG_ERR || write(4, "R", 1) != 1)
        return 4;
    while (!kb_go)
        sleep_ms(5);
    t0 = test_mono_ns();
    map =
        mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ns = test_mono_ns() - t0;
    printf("  INFO  file_map_reused_slot: the new process's MAP took %llu us\n",
           (unsigned long long) (ns / 1000));
    if (map == MAP_FAILED ||
        write(4, ns < KILL_BUSY_LIMIT_NS ? "f" : "s", 1) != 1)
        return 5;
    for (;;)
        (void) pause();
}

/* A process killed while a file's server holds the answer to its own MAP, and
 * reaped, leaves its slot to the next process while roottask still has the
 * request. Relocking by slot took the new process's address-space lock: the
 * debug-inject window holds such a relock, and the new process's own MAP then
 * waits for it.
 */
static void test_kill_file_map_reused_slot(void)
{
    const char *name = "file_map_reused_slot";
    char *server_argv[] = {"syscall_testing", "--slow-file-server", "mmap-long",
                           NULL};
    char *map_argv[] = {"syscall_testing", "--file-map-child", NULL};
    char *slot_argv[] = {"syscall_testing", "--slot-map-child", NULL};
    pid_t server, victim = -1, child[KILL_REUSE_SPAWNS];
    int rd = -1, crd = -1, status, relock = EBUSY, n = 0;
    long conn0 = -1, obj0 = -1, conn = -1, obj = -1;
    const char *failure;
    bool reaped = false, found = false, back = false;
    char c;

    if (kb_file_gauges_settled(&conn0, &obj0) != 0) {
        test_fail(name, "/sys/kstats unreadable or not settling");
        return;
    }
    server = kb_spawn_piped(server_argv, &rd);
    failure = "the slow file server did not start";
    if (server == -1 || !kb_read_byte(rd, &c, KILL_FILE_WAIT_NS) || c != 'R')
        goto out;
    failure = "the MAP never reached the file's server";
    if (posix_spawn(&victim, "/bin/syscall_testing", NULL, NULL, map_argv,
                    NULL) != 0) {
        victim = -1;
        goto out;
    }
    if (!kb_read_byte(rd, &c, KILL_FILE_WAIT_NS) || c != 'M')
        goto out;
    failure = "watching the victim's relock failed";
    if (test_jobctl_debug(PGRP_DEBUG_FDMEM_RELOCKED, -(int) victim) != EOK)
        goto out;
    failure = "the victim was not reaped and gone within the limit";
    if (kill(victim, SIGKILL) != 0 ||
        !(reaped = kb_reap(victim, &status, KILL_BUSY_LIMIT_NS)))
        goto out;
    for (uint64_t t0 = test_mono_ns(); !kb_process_gone(victim); sleep_ms(2)) {
        if (test_mono_ns() - t0 > KILL_BUSY_LIMIT_NS)
            goto out;
    }

    /* A pid's low 12 bits name its slot. */
    failure = "no new process got the victim's slot";
    while (!found && n < KILL_REUSE_SPAWNS) {
        if (crd != -1)
            (void) close(crd);
        crd = -1;
        if ((child[n] = kb_spawn_piped(slot_argv, &crd)) == -1)
            goto out;
        found = ((unsigned) child[n++] & 0xfff) == ((unsigned) victim & 0xfff);
        if (!kb_read_byte(crd, &c, KILL_FILE_WAIT_NS) || c != 'R')
            goto out;
    }
    if (!found)
        goto out;
    failure = "arming the relock window failed";
    if (!test_window_arm(PGRP_WINDOW_FDMEM_RELOCK, KILL_REUSE_HOLD_MS))
        goto out;
    failure = "the server answered before the new process was ready";
    if (kb_read_byte(rd, &c, 0) ||
        test_jobctl_debug(PGRP_DEBUG_FDMEM_RELOCKED, (int) victim) != EBUSY)
        goto out;
    failure = "roottask never went back to the dead process's request";
    for (uint64_t t0 = test_mono_ns();
         (relock = test_jobctl_debug(PGRP_DEBUG_FDMEM_RELOCKED,
                                     (int) victim)) == EBUSY;
         sleep_ms(5)) {
        if (test_mono_ns() - t0 > KILL_FILE_WAIT_NS)
            goto out;
    }
    failure = "the new process's MAP waited for the dead process's request";
    if (kill(child[n - 1], SIGUSR1) != 0 ||
        !kb_read_byte(crd, &c, KILL_FILE_WAIT_NS) || c != 'f')
        goto out;
    failure = "the dead process's request took the new process's lock";
    if (relock != ESRCH)
        goto out;
    failure = NULL;
out:
    (void) test_window_arm(PGRP_WINDOW_NONE, 0);
    if (victim != -1 && !reaped) {
        (void) kill(victim, SIGKILL);
        (void) kb_reap(victim, &status, KILL_BUSY_OUTLIVE_NS);
    }
    while (n > 0) {
        (void) kill(child[--n], SIGKILL);
        (void) kb_reap(child[n], &status, KILL_BUSY_OUTLIVE_NS);
    }
    if (server != -1)
        kb_kill_gone(server);
    if (rd != -1)
        (void) close(rd);
    if (crd != -1)
        (void) close(crd);
    if (!failure)
        back = kb_file_gauges_back(conn0, obj0, &conn, &obj);
    if (!failure && !back)
        failure = "connections or mapped-file objects were left behind";
    printf(
        "  INFO  %s: soul.connect.used %ld -> %ld, mmapfd.objects %ld -> "
        "%ld\n",
        name, conn0, conn, obj0, obj);
    check(!failure, name, failure ? failure : "no wait, nothing left behind");
}

/* A MAP or unmap roottask has received and not yet locked the address space
 * for, while the target execs (a debug-inject hold, PGRP_DEBUG_MAP_HOLD): it
 * must be refused with ESRCH and leave the new image as it was. One case for
 * each kind of MAP, made by a thread of the target, one made into the target by
 * another process (_MEM_PEER), one of the target's own held before roottask
 * stamps its image (anon-early), and one for an unmap (_MEM_CTRL), whose
 * address the new image maps before the unmap is let go.
 */
#define KILL_HELD_ADDR 0x30000000UL /* free in a new image */
#define KILL_HELD_SHM "/kill-busy-held"
#define KILL_HELD_WAIT_NS 8000000000ULL

struct kb_held_map {
    int fd, flags;
    off_t off;
    uint64_t handle;
    bool unmap; /* the held request unmaps the page rather than maps it */
    atomic_int go;
};

/* Map one page of m at KILL_HELD_ADDR. */
static int kb_held_mmap(const struct kb_held_map *m)
{
    size_t len = (size_t) getpagesize();
    void *addr = (void *) KILL_HELD_ADDR;
    void *p = m->handle ? mmap_handle(addr, len, PROT_READ,
                                      MAP_SHARED | MAP_FIXED, m->handle, 0)
                        : mmap(addr, len, PROT_READ, m->flags | MAP_FIXED,
                               m->fd, m->off);

    return p == MAP_FAILED ? errno : EOK;
}

/* Set up m for kind. Return value: nonzero on success. */
static int kb_held_prepare(struct kb_held_map *m, const char *kind)
{
    size_t len = (size_t) getpagesize();

    memset(m, 0, sizeof *m);
    m->fd = NOFD;
    m->flags = MAP_SHARED;
    m->unmap = !strcmp(kind, "unmap");
    if (!strcmp(kind, "anon") || !strcmp(kind, "anon-early") ||
        !strcmp(kind, "kill") || m->unmap) {
        m->flags = MAP_PRIVATE | MAP_ANON;
    } else if (!strcmp(kind, "anon-shared")) {
        m->flags = MAP_SHARED | MAP_ANON;
    } else if (!strcmp(kind, "contiguous")) {
        m->flags = MAP_PRIVATE | MAP_ANON | MAP_PHYS;
    } else if (!strcmp(kind, "physical")) {
        void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON,
                       NOFD, 0);
        char pid[16];

        /* Naming RAM by physical address takes that authority. */
        (void) snprintf(pid, sizeof pid, "%d", (int) getpid());
        if (inject_run("grant-cap", pid, "pa") != 0)
            return 0;

        m->flags = MAP_SHARED | MAP_PHYS;
        return p != MAP_FAILED && (*(volatile char *) p = 1) &&
               mem_offset(p, NOFD, len, &m->off, NULL) == 0;
    } else if (!strcmp(kind, "shm") || !strcmp(kind, "handle")) {
        (void) shm_unlink(KILL_HELD_SHM);
        m->fd = shm_open(KILL_HELD_SHM, O_RDWR | O_CREAT | O_EXCL, 0600);
        (void) shm_unlink(KILL_HELD_SHM);
        if (m->fd < 0 || pwrite(m->fd, "", 1, (off_t) len - 1) != 1)
            return 0;
        if (!strcmp(kind, "handle"))
            return (m->handle = memobj_handle_from_fd(
                        m->fd, RTMUX_CAP_MEM_MAP_READ)) != 0;
    } else if (!strcmp(kind, "zero")) {
        m->flags = MAP_PRIVATE;
        return (m->fd = open("/dev/zero", O_RDONLY)) >= 0;
    } else if (!strcmp(kind, "file")) {
        m->flags = MAP_PRIVATE;
        return (m->fd = open("/bin/syscall_testing", O_RDONLY)) >= 0;
    } else {
        return 0;
    }
    return 1;
}

/* Wait until the state of the held request of this process is (or, with leave,
 * is no longer) state.
 *
 * Return value: the state last read.
 */
static int kb_held_wait(int state, bool leave)
{
    int now;

    for (uint64_t t0 = test_mono_ns();; sleep_ms(2)) {
        now = test_jobctl_debug(PGRP_DEBUG_MAP_HELD, (int) getpid());
        if ((now == state) != leave || test_mono_ns() - t0 > KILL_HELD_WAIT_NS)
            return now;
    }
}

static void *kb_held_thread(void *arg)
{
    struct kb_held_map *m = arg;

    if (!test_wait_flag(&m->go, 1, (int) (KILL_HELD_WAIT_NS / 1000000)))
        return NULL;
    if (m->unmap)
        (void) munmap((void *) KILL_HELD_ADDR, (size_t) getpagesize());
    else
        (void) kb_held_mmap(m);
    return NULL;
}

/* --map-exec-held KIND: arrange for a MAP or unmap of this process to be held
 * in roottask and exec --map-exec-probe meanwhile. For KIND peer the MAP is the
 * parent's to send, once told 'A' on fd 4. For KIND kill there is no exec: the
 * parent kills this process while the MAP is held.
 */
int kill_map_exec_held_child(const char *kind)
{
    static struct kb_held_map m;
    char *argv[] = {"syscall_testing", "--map-exec-probe", (char *) kind, NULL};
    size_t len = (size_t) getpagesize();
    bool peer = !strcmp(kind, "peer");
    pthread_t th;

    if (!peer) {
        /* The address and the kind work, before anything is held. */
        if (!kb_held_prepare(&m, kind) || kb_held_mmap(&m) != EOK ||
            msync((void *) KILL_HELD_ADDR, len, MS_ASYNC) != 0 ||
            munmap((void *) KILL_HELD_ADDR, len) != 0 ||
            pthread_create(&th, NULL, kb_held_thread, &m) != 0)
            return 4;
    }
    if (test_jobctl_debug(!strcmp(kind, "anon-early")
                              ? PGRP_DEBUG_MAP_HOLD_EARLY
                              : PGRP_DEBUG_MAP_HOLD,
                          (int) getpid()) != EOK)
        return 5;
    if (peer && write(4, "A", 1) != 1)
        return 6;
    atomic_store(&m.go, 1);
    if (kb_held_wait(EBUSY, false) != EBUSY)
        return 7;
    if (!strcmp(kind, "kill")) {
        for (;;)
            sleep_ms(1000);
    }
    (void) execv("/bin/syscall_testing", argv);
    return 8;
}

/* --map-exec-probe KIND: the new image of --map-exec-held. Let the held request
 * go, and exit 0 if it was refused with ESRCH and the address is as this image
 * left it: nothing mapped there, or for KIND unmap the page mapped before.
 */
int kill_map_exec_probe_child(const char *kind)
{
    static struct kb_held_map own;
    bool unmap = !strcmp(kind, "unmap");

    if (unmap && (!kb_held_prepare(&own, "anon") || kb_held_mmap(&own) != EOK))
        return 2;

    int released = test_jobctl_debug(PGRP_DEBUG_MAP_HOLD, 0);
    int state = kb_held_wait(EBUSY, true);
    int rc = msync((void *) KILL_HELD_ADDR, (size_t) getpagesize(), MS_ASYNC);
    int err = rc ? errno : 0;

    printf(
        "  INFO  exec_during_held_map %s: held request state %d (0 refused), "
        "msync in the new image %d errno %d\n",
        kind, state, rc, err);
    return released == EOK && state == EOK &&
                   (unmap ? rc == 0 : rc == -1 && err == ENOMEM)
               ? 0
               : 1;
}

static void kb_exec_during_held_map(const char *kind)
{
    char *argv[] = {"syscall_testing", "--map-exec-held", (char *) kind, NULL};
    bool peer = !strcmp(kind, "peer"), refused = true;
    char name[48], detail[96], c = 0;
    int rd = -1, status = -1;
    pid_t pid = kb_spawn_piped(argv, &rd);

    (void) snprintf(name, sizeof name, "exec_during_held_map %s", kind);
    if (pid != -1 && peer) {
        struct _mem_map map;

        memset(&map, 0, sizeof map);
        map.addr = KILL_HELD_ADDR;
        map.len = (size_t) getpagesize();
        map.prot = PROT_READ;
        map.flags = MAP_PRIVATE | MAP_ANON | MAP_FIXED;
        map.fd = NOFD;
        refused = kb_read_byte(rd, &c, KILL_HELD_WAIT_NS) && c == 'A' &&
                  kb_peer_map(pid, &map) == ESRCH;
    }
    if (pid != -1 && !kb_reap(pid, &status, 2 * KILL_HELD_WAIT_NS)) {
        (void) kill(pid, SIGKILL);
        (void) kb_reap(pid, &status, KILL_BUSY_OUTLIVE_NS);
        status = -1;
    }
    (void) test_jobctl_debug(PGRP_DEBUG_MAP_HOLD, 0);
    if (rd != -1)
        (void) close(rd);
    (void) snprintf(detail, sizeof detail, "status 0x%x, sender refused %d",
                    status, refused);
    check(pid != -1 && refused && status != -1 && WIFEXITED(status) &&
              WEXITSTATUS(status) == 0,
          name, detail);
}

/* A thread's own MAP held before its address-space lock while its process is
 * killed. The exit destroys the address space and the process stays a zombie,
 * its slot still tagged with it: the MAP, let go then, must be refused with
 * ESRCH rather than made in what the exit tore down.
 */
static void test_kill_during_held_map(void)
{
    const char *name = "kill_during_held_map";
    char *argv[] = {"syscall_testing", "--map-exec-held", "kill", NULL};
    int rd = -1, status = -1, held = ENOENT, state = ENOENT;
    pid_t pid = kb_spawn_piped(argv, &rd);
    bool dead = false;
    siginfo_t info;
    char detail[96];

    for (uint64_t t0 = test_mono_ns();
         pid != -1 && held != EBUSY &&
         test_mono_ns() - t0 < KILL_HELD_WAIT_NS;
         sleep_ms(2))
        held = test_jobctl_debug(PGRP_DEBUG_MAP_HELD, (int) pid);
    if (held == EBUSY && kill(pid, SIGKILL) == 0) {
        /* The status is visible as the cleanup starts; give it time to end. */
        dead = waitid(P_PID, (id_t) pid, &info, WEXITED | WNOWAIT) == 0;
        sleep_ms(500);
    }
    (void) test_jobctl_debug(PGRP_DEBUG_MAP_HOLD, 0);
    if (dead) {
        state = EBUSY;
        for (uint64_t t0 = test_mono_ns();
             state == EBUSY && test_mono_ns() - t0 < KILL_HELD_WAIT_NS;
             sleep_ms(2))
            state = test_jobctl_debug(PGRP_DEBUG_MAP_HELD, (int) pid);
    }
    if (pid != -1) {
        (void) kill(pid, SIGKILL);
        (void) kb_reap(pid, &status, KILL_BUSY_OUTLIVE_NS);
    }
    if (rd != -1)
        (void) close(rd);
    (void) snprintf(detail, sizeof detail,
                    "held %d, dead %d, request state %d (0 refused)", held,
                    dead, state);
    printf("  INFO  %s: %s\n", name, detail);
    check(held == EBUSY && dead && state == EOK, name, detail);
}

static void test_exec_during_held_map(void)
{
    static const char *const kinds[] = {
        "anon", "anon-shared", "contiguous", "physical",   "shm",  "zero",
        "file", "handle",      "peer",       "anon-early", "unmap"};

    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++)
        kb_exec_during_held_map(kinds[i]);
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
    test_kill_file_map_reused_slot();
    test_exec_during_held_map();
    test_kill_during_held_map();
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

/* Whether the file server's next byte, past any 'S', is want. */
static bool kb_server_says(int rd, char want)
{
    char c = 0;

    while (kb_read_byte(rd, &c, KILL_FILE_WAIT_NS) && c == 'S')
        ;
    return c == want;
}

/* One of the two MAPs of file_map_stale_stat, made by a thread of its own. */
struct kb_thread_map {
    int fd, wait_ms;
    void *at;
    atomic_int go, done;
};

static void *kb_map_shared_two(void *arg)
{
    struct kb_thread_map *m = arg;

    m->at = mmap(NULL, 2 * __PAGESIZE, PROT_READ, MAP_SHARED, m->fd, 0);
    atomic_store(&m->done, 1);
    return NULL;
}

static void *kb_map_private_two(void *arg)
{
    struct kb_thread_map *m = arg;

    (void) test_wait_flag(&m->go, 1, m->wait_ms);
    m->at = mmap(NULL, 2 * __PAGESIZE, PROT_NONE, MAP_PRIVATE, m->fd, 0);
    atomic_store(&m->done, 1);
    return NULL;
}

/* file_map_stale_stat: two MAPs of one descriptor, the first one's stat
 * answered after the second one's with the size the file had before it grew.
 * The older answer must not shrink the object: the copy the second, private,
 * mapping makes when it becomes writable reads the object's size, and its
 * second page must be there.
 */
static void test_file_map_stale_stat(void)
{
    const char *name = "file_map_stale_stat";
    char *server_argv[] = {"syscall_testing", "--slow-file-server",
                           "stat-order", NULL};
    char *p = MAP_FAILED, detail[128];
    void *first = MAP_FAILED;
    struct stat st;
    int rd = -1, fd = -1, probe[2] = {-1, -1}, err = 0;
    const int wait_ms = (int) (KILL_FILE_WAIT_NS / 1000000);
    ssize_t one = 0, two = 0;
    struct kb_thread_map held = {.at = MAP_FAILED}, other = {.at = MAP_FAILED};
    pthread_t thread, mapper;
    bool joinable = false, second = false, ok = false;
    pid_t server = kb_spawn_piped(server_argv, &rd);

    if (server == -1 || !kb_server_says(rd, 'R') ||
        (fd = open(KILL_FILE_PATH, O_RDONLY)) == -1 || pipe(probe) != 0) {
        test_fail(name, "the file or its server could not be set up");
        goto out;
    }
    held.fd = other.fd = fd;
    other.wait_ms = 2 * wait_ms;
    /* Both threads exist before the first MAP: a thread's stack is a MAP too.
     */
    second = pthread_create(&mapper, NULL, kb_map_private_two, &other) == 0;
    joinable =
        second && pthread_create(&thread, NULL, kb_map_shared_two, &held) == 0;
    ok = joinable && kb_server_says(rd, 'M');
    atomic_store(&other.go, 1);
    /* The second MAP must finish while the first one's stat is held; the stat
     * that follows lets the first have its answer.
     */
    ok = ok && test_wait_flag(&other.done, 1, wait_ms) &&
         other.at != MAP_FAILED && fstat(fd, &st) == 0 &&
         test_wait_flag(&held.done, 1, wait_ms);
    if (!ok) {
        /* The server's end releases both MAPs. */
        kb_kill_gone(server);
        server = -1;
    }
    if (second)
        (void) pthread_join(mapper, NULL);
    p = other.at;
    if (joinable)
        (void) pthread_join(thread, NULL);
    first = held.at;
    if (ok && first != MAP_FAILED &&
        mprotect(p, 2 * __PAGESIZE, PROT_READ | PROT_WRITE) == 0) {
        one = write(probe[1], p, 1);
        two = write(probe[1], p + __PAGESIZE, 1);
        err = two == 1 ? 0 : errno;
    }
    (void) snprintf(detail, sizeof detail,
                    "mapped %d/%d, pages read %zd/%zd errno %d",
                    first != MAP_FAILED, p != MAP_FAILED, one, two, err);
    printf("  INFO  %s: %s\n", name, detail);
    check(one == 1 && two == 1, name, detail);
out:
    if (p != MAP_FAILED)
        (void) munmap(p, 2 * __PAGESIZE);
    if (first != MAP_FAILED)
        (void) munmap(first, 2 * __PAGESIZE);
    if (fd != -1)
        (void) close(fd);
    for (int i = 0; i < 2; i++)
        if (probe[i] != -1)
            (void) close(probe[i]);
    if (rd != -1)
        (void) close(rd);
    if (server != -1)
        kb_kill_gone(server);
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
        {"kill_during_held_peer_file_map", "mmap-long", 1, 'M', true, false,
         KILL_FILE_HOLD_LONG_MS * 1000000ULL, 0},
        {"kill_during_held_peer_file_stat", "stat-hold", 1, 'M', true, false,
         KILL_FILE_HOLD_MS * 1000000ULL, 0},
        {"kill_during_held_own_file_stat", "stat-hold", 0, 'M', true, false,
         KILL_FILE_HOLD_MS * 1000000ULL, 0},
        {"kill_during_own_file_map", "mmap-hold", 0, 'M', true, false,
         KILL_FILE_HOLD_MS * 1000000ULL, 0},
        {"exec_during_own_file_map", "mmap-hold", 0, 'M', true, true,
         KILL_FILE_HOLD_MS * 1000000ULL, 0},
    };

    (void) test_file_read_server_timeout();
    test_kill_bad_spawn_subtype();
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        kb_kill_file_map(&cases[i]);
    test_file_map_stale_stat();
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
    int held = 0, rounds = 0;

    while (rounds < KILL_CREATE_JOIN_ROUNDS ||
           (!held && rounds < KILL_CREATE_JOIN_ROUNDS_MAX)) {
        held += kill_during_create("kill_during_thread_create_join", true);
        rounds++;
    }
    (void) snprintf(detail, sizeof detail, "held in %d of %d rounds", held,
                    rounds);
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
