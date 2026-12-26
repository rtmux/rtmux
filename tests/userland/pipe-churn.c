/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The pipe server's two lists, unnamed pipes and FIFOs, under concurrent
 * creation and destruction (userland/pipe/main.c). Each list has a head lock
 * and each pipe its own; creating takes the head then the pipe, and the last
 * close destroys the pipe with the head held. A path that locks the head it
 * already holds, or unlocks one it does not, makes the server trap, and every
 * later pipe call then fails.
 *
 * Threads open and close pipes and FIFOs at once, the FIFOs on a few shared
 * names, so that a lookup finds a FIFO another thread is destroying. libc makes
 * no FIFO (no mkfifo, and open() asks for any file type, which the FIFO service
 * does not serve), so a FIFO is opened as a client could by hand: a pipe-typed
 * connect sent to the entry the path manager gives for the name, on a
 * connection of its own, which the close ends. The churn runs in a child, so
 * that a server that deadlocks fails the case instead of hanging the suite.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/ftype.h>
#include <devctl.h>
#include <devctl/misc.h>
#include <sys/iomsg.h>
#include <sys/pathmsg.h>
#include <sys/rtmux-core.h>
#include <sys/wait.h>

#include "test.h"

#define CHURN_THREADS 4
#define CHURN_LAPS 150
#define CHURN_NAMES 3

/* What the child reports in its exit status. */
enum {
    CHURN_OK,
    CHURN_NO_FIFOS,  /* nothing opens a FIFO, and the server answers */
    CHURN_GONE_ONE,  /* the server is gone after one FIFO open */
    CHURN_NO_THREAD, /* a worker could not be started */
    CHURN_LAP_FAIL,  /* a lap failed, the server still answering */
    CHURN_GONE,      /* the server is gone after the churn */
    CHURN_CODES,
};

static atomic_int churn_errors, churn_first_errno, churn_first_lap;
static struct _io_connect_entry churn_fifos;

static void churn_failed(int lap)
{
    int none = 0;

    if (atomic_compare_exchange_strong(&churn_first_errno, &none,
                                       errno ? errno : -1))
        atomic_store(&churn_first_lap, lap);
    atomic_fetch_add(&churn_errors, 1);
}

/* Send a pipe-typed open of name, for reading and writing without waiting for a
 * peer, on coid to the server at handle.
 *
 * Returns the reply's status (0 for an open the server did, a _IO_CONNECT_RET_
 * value for a redirect), or -1 with errno set.
 */
static int churn_connect(int coid, uint32_t handle, const char *name,
                         void *reply, size_t reply_len, uint16_t entries)
{
    union {
        struct _io_connect connect;
        char bytes[128];
    } msg;
    size_t len = strlen(name) + 1;

    memset(&msg, 0, sizeof msg);
    msg.connect.type = _IO_CONNECT;
    msg.connect.subtype = _IO_CONNECT_OPEN;
    msg.connect.file_type = _FTYPE_PIPE;
    msg.connect.reply_max = (uint16_t) reply_len;
    msg.connect.entry_max = entries;
    msg.connect.handle = handle;
    msg.connect.ioflag = (O_RDWR + 1) | O_NONBLOCK;
    msg.connect.access = _IO_FLAG_RD | _IO_FLAG_WR;
    msg.connect.path_len = (uint16_t) len;
    memcpy(msg.connect.path, name, len);
    return msg_send(coid, &msg, offsetof(struct _io_connect, path) + len,
                    reply, reply_len);
}

/* Open the FIFO name at the server of entry; returns its connection, or -1 with
 * errno set.
 */
static int churn_open_at(const struct _io_connect_entry *entry,
                         const char *name)
{
    char reply[64];
    int coid, status, err;

    coid = connect_attach(entry->nd, entry->pid, entry->chid, 0, 0);
    if (coid == -1)
        return -1;
    status = churn_connect(coid, entry->handle, name, reply, sizeof reply, 0);
    if (status != 0) {
        /* A redirect or link reply bound nothing on coid: not an open. */
        err = status == -1 ? (errno ? errno : EIO) : ENXIO;
        (void) __connect_detach((uint64_t) coid);
        errno = err;
        return -1;
    }
    return coid;
}

/* Close a FIFO churn_open_at opened, ending its connection: -1 with errno set
 * if either failed.
 */
static int churn_fifo_close(int coid)
{
    io_close_t closing = {.i = {.type = _IO_CLOSE,
                                .combine_len = sizeof closing.i}};
    int rc = msg_send(coid, &closing, sizeof closing.i, NULL, 0) == -1 ? -1 : 0;
    int err = errno;

    if (__connect_detach((uint64_t) coid) != 0)
        return -1;
    errno = err;
    return rc;
}

/* The FIFO service's entry for the churn names: of those the path manager lists
 * for one, the one a FIFO opens and closes at.
 */
static bool churn_find_fifos(void)
{
    union {
        struct _io_connect_link_reply link;
        char bytes[1024];
    } reply;
    const struct _io_connect_entry *entry =
        (const void *) (reply.bytes + sizeof reply.link);

    memset(&reply, 0, sizeof reply);
    if (churn_connect(ROOTTASK_COID, PATH_HANDLE, "pipe-churn-0", &reply,
                      sizeof reply, 8) == -1)
        return false;
    for (unsigned i = 0; i < reply.link.nentries && i < 8; i++) {
        int coid = churn_open_at(&entry[i], "pipe-churn-0");

        if (coid != -1) {
            churn_fifos = entry[i];
            return churn_fifo_close(coid) == 0;
        }
    }
    return false;
}

/* One lap: a pipe made and closed; then a shared FIFO opened twice (the second
 * open finds the first's), a byte passed from one open to the other, and both
 * closed, the last close destroying it. Every step runs whatever came before,
 * so each end is closed once.
 */
static int churn_lap(int self, int lap)
{
    char name[32], c = 'x';
    int fd[2], a, b;
    bool ok;

    if (pipe(fd) != 0)
        return -1;
    ok = close(fd[0]) == 0;
    ok = close(fd[1]) == 0 && ok;

    (void) snprintf(name, sizeof name, "pipe-churn-%d",
                    (self + lap) % CHURN_NAMES);
    if ((a = churn_open_at(&churn_fifos, name)) == -1)
        return -1;
    if ((b = churn_open_at(&churn_fifos, name)) == -1) {
        (void) churn_fifo_close(a);
        return -1;
    }
    ok = write(a, &c, 1) == 1 && read(b, &c, 1) == 1 && ok;
    ok = churn_fifo_close(b) == 0 && ok;
    ok = churn_fifo_close(a) == 0 && ok;
    return ok ? 0 : -1;
}

static void *churn_thread(void *arg)
{
    int self = (int) (intptr_t) arg;

    for (int lap = 0; lap < CHURN_LAPS; lap++) {
        errno = 0;
        if (churn_lap(self, lap) != 0)
            churn_failed(lap);
    }
    return NULL;
}

/* Whether the pipe server still answers: a server that trapped does not. */
static bool churn_server_alive(void)
{
    int fd[2];

    if (pipe(fd) != 0)
        return false;
    (void) close(fd[0]);
    (void) close(fd[1]);
    return true;
}

/* --pipe-churn-child: run the churn, and say how it went in the exit status. */
int pipe_churn_child(void)
{
    pthread_t tid[CHURN_THREADS];
    int started = 0;

    if (!churn_find_fifos())
        return churn_server_alive() ? CHURN_NO_FIFOS : CHURN_GONE_ONE;
    for (int i = 0; i < CHURN_THREADS; i++) {
        if (pthread_create(&tid[i], NULL, churn_thread,
                           (void *) (intptr_t) i) != 0)
            break;
        started++;
    }
    for (int i = 0; i < started; i++)
        (void) pthread_join(tid[i], NULL);
    if (!churn_server_alive())
        return CHURN_GONE;
    if (atomic_load(&churn_errors)) {
        printf("  INFO  pipe churn: %d failed laps, first errno %d at lap %d\n",
               atomic_load(&churn_errors), atomic_load(&churn_first_errno),
               atomic_load(&churn_first_lap));
        return CHURN_LAP_FAIL;
    }
    return started == CHURN_THREADS ? CHURN_OK : CHURN_NO_THREAD;
}

void test_pipe_list_churn(void)
{
    static const char *const why[CHURN_CODES] = {
        [CHURN_OK] = "every lap passed and the server answers",
        [CHURN_NO_FIFOS] = "no server opens a pipe-typed connect for a FIFO "
                           "name",
        [CHURN_GONE_ONE] = "the pipe server is gone after one FIFO open",
        [CHURN_NO_THREAD] = "a worker thread could not be started",
        [CHURN_LAP_FAIL] = "a lap failed, the server still answering",
        [CHURN_GONE] = "the pipe server is gone after the churn",
    };
    const char *name = "concurrent pipe and FIFO creation and destruction "
                       "keep the pipe server's lists consistent";
    char *argv[] = {"syscall_testing", "--pipe-churn-child", NULL};
    int status = -1, code;
    pid_t pid;

    if (posix_spawn(&pid, "/bin/syscall_testing", NULL, NULL, argv, NULL)) {
        test_fail(name, "the child could not be spawned");
        return;
    }
    if (!test_waitpid_ms(pid, &status, 60000)) {
        (void) test_kill_reap_ms(pid, &status, 5000);
        test_fail(name, "the churn did not end within 60 s (a deadlock)");
        return;
    }
    code = WIFEXITED(status) ? WEXITSTATUS(status) : CHURN_CODES;
    if (code >= CHURN_CODES) {
        test_fail(name, "the child did not exit normally");
        return;
    }
    check(code == CHURN_OK, name, why[code]);
}

/* --pipe-write-alloc-failure: a blocking write larger than the pipe moves what
 * fits, then waits for room for the rest. When its waiting entry cannot be had
 * (the pipe server's next one fails, DEVCTL_PIPE_DEBUG_FAIL_BLOCK), the write
 * must fail before it moves a byte: one that failed after a partial move would
 * have a retry write those bytes twice. A short write that follows is then all
 * the reader finds. The arm exists on a CONFIG_DEBUG_INJECT build only;
 * elsewhere the case is skipped.
 */
#define PWA_TOTAL (4 * PIPE_BUF)
#define PWA_MARK 64

int pipe_write_alloc_failure(void)
{
    static unsigned char out[PWA_TOTAL], in[PWA_TOTAL];
    const char *name = "a pipe write that cannot get its waiting entry fails "
                       "before it moves a byte";
    char detail[96];
    ssize_t wrote, mark, got = 0, r;
    int fds[2], err;

    for (size_t i = 0; i < sizeof out; i++)
        out[i] = (unsigned char) (i * 7 + 1);
    if (pipe(fds) != 0) {
        test_fail(name, "pipe failed");
        return 0;
    }
    if (devctl(fds[1], DEVCTL_PIPE_DEBUG_FAIL_BLOCK, NULL, 0, NULL) != EOK) {
        (void) close(fds[0]);
        (void) close(fds[1]);
        return TC_EXIT_SKIP;
    }
    wrote = write(fds[1], out, sizeof out);
    err = errno;

    /* Nonblocking, so bytes the failed write left behind fail the case rather
     * than block it on a full pipe.
     */
    mark = fcntl(fds[1], F_SETFL, O_NONBLOCK) == 0 ? write(fds[1], out, PWA_MARK) : -2;
    (void) close(fds[1]);
    while (got < (ssize_t) sizeof in && (r = read(fds[0], in + got, sizeof in - (size_t) got)) > 0)
        got += r;
    (void) close(fds[0]);
    snprintf(detail, sizeof detail, "write %zd (errno %d), then %zd, read %zd", wrote, err, mark,
             got);
    check(wrote == -1 && err == ENOMEM && mark == PWA_MARK && got == PWA_MARK &&
              memcmp(in, out, PWA_MARK) == 0,
          name, detail);
    return 0;
}
