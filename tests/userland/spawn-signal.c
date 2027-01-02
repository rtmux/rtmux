/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* spawn signal inheritance: a posix_spawn child starts with the signals its
 * parent ignores still ignored, but those the attribute's sigdefault names
 * under POSIX_SPAWN_SETSIGDEF, and with the calling thread's mask unless
 * POSIX_SPAWN_SETSIGMASK gives the attribute's; a caught signal is back at
 * its default. The child is /bin/sigdisp --state on a pipe.
 *
 * The child's libc drops SIGKILL and SIGSTOP from what it inherits, so that
 * roottask drops them is checked on the words it puts in the aux vector, which
 * sigdisp reads directly, for requests built here by hand. So is the shape of
 * the attribute region: an untagged request with bytes after the attribute
 * spawns as before, and a tagged one with an unknown part, or one whose region
 * is too short or too long for its parts, fails with EINVAL.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/procmsg.h>
#include <sys/rtmux-core.h>
#include <sys/select.h>
#include <sys/spawn-action-wire.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "test.h"

#define SS_PROBE "/bin/sigdisp"
#define SS_NAME "spawn signal inheritance"

static char *ss_argv[] = {"sigdisp", "--state", NULL};

/* What sigdisp --state reported. */
struct ss_state {
    uint64_t dfl, ign, blk, auxign, auxmask;
    int has_auxign, has_auxmask;
};

static uint64_t ss_bit(int signo)
{
    return (uint64_t) 1 << (signo - 1);
}

static void ss_caught(int signo)
{
    (void) signo;
}

/* The hex word after " key=" in out; a word that may be absent ("none")
 * sets *has. 0, or -1 when the field is missing or malformed.
 */
static int ss_field(const char *out, const char *key, uint64_t *val, int *has)
{
    char pat[16];
    const char *p;
    char *end;

    snprintf(pat, sizeof pat, " %s=", key);
    if (!(p = strstr(out, pat)))
        return -1;
    p += strlen(pat);
    if (has && !strncmp(p, "none", 4))
        return 0;
    *val = strtoull(p, &end, 16);
    if (end == p)
        return -1;
    if (has)
        *has = 1;
    return 0;
}

/* Read the report from rfd, reap pid, and parse it. 0, or -1 with why in
 * detail.
 */
static int ss_collect(pid_t pid, int rfd, struct ss_state *st, char *detail,
                      size_t len)
{
    char out[256];
    size_t n = 0;
    ssize_t got;
    pid_t w;
    int status = 0;

    while (n < sizeof out - 1 &&
           ((got = read(rfd, out + n, sizeof out - 1 - n)) > 0 ||
            (got < 0 && errno == EINTR)))
        if (got > 0)
            n += (size_t) got;
    out[n] = '\0';
    (void) close(rfd);
    w = test_waitpid(pid, &status);
    if (w != pid || !WIFEXITED(status) || WEXITSTATUS(status)) {
        snprintf(detail, len, "child status %#x", status);
        return -1;
    }
    memset(st, 0, sizeof *st);
    if (strncmp(out, "state ", 6) ||
        ss_field(out, "dfl", &st->dfl, NULL) ||
        ss_field(out, "ign", &st->ign, NULL) ||
        ss_field(out, "blk", &st->blk, NULL) ||
        ss_field(out, "auxign", &st->auxign, &st->has_auxign) ||
        ss_field(out, "auxmask", &st->auxmask, &st->has_auxmask)) {
        snprintf(detail, len, "report \"%.80s\"", out);
        return -1;
    }
    out[strcspn(out, "\n")] = '\0';
    snprintf(detail, len, "%s", out + 6);
    return 0;
}

/* posix_spawn the probe with attr (NULL: none). */
static int ss_spawn(const posix_spawnattr_t *attr, struct ss_state *st,
                    char *detail, size_t len)
{
    posix_spawn_file_actions_t fa;
    pid_t pid;
    int p[2], rc;

    if (pipe(p) != 0) {
        snprintf(detail, len, "pipe: %s", strerror(errno));
        return -1;
    }
    (void) fcntl(p[0], F_SETFD, FD_CLOEXEC);
    (void) posix_spawn_file_actions_init(&fa);
    (void) posix_spawn_file_actions_adddup2(&fa, p[1], STDOUT_FILENO);
    (void) posix_spawn_file_actions_addclose(&fa, p[1]);
    rc = posix_spawn(&pid, SS_PROBE, &fa, attr, ss_argv, NULL);
    (void) posix_spawn_file_actions_destroy(&fa);
    (void) close(p[1]);
    if (rc != 0) {
        (void) close(p[0]);
        snprintf(detail, len, "posix_spawn: %s", strerror(rc));
        return -1;
    }
    return ss_collect(pid, p[0], st, detail, len);
}

/* A _PROC_POSIX_SPAWN of the probe built by hand: attr, then the attribute
 * region's extra bytes (extra, extra_len), tag in reserved[1], attr_bytes as
 * given, and the probe's stdout on a pipe through packed file actions.
 * Returns the reply (a pid, or -errno) and, for a pid, the pipe's read end.
 */
static int ss_raw_send(const _posix_spawnattr_t *attr, const void *extra,
                       uint32_t extra_len, uint16_t tag, uint32_t attr_bytes,
                       int *rfd)
{
    static union {
        proc_posixspawn_t m;
        unsigned char raw[sizeof(proc_posixspawn_t) + 256];
    } buf;
    struct spawn_action_record rec[2];
    size_t off = sizeof(buf.m), argbytes = 0;
    int p[2], rc;

    *rfd = -1;
    if (pipe(p) != 0)
        return -errno;
    (void) fcntl(p[0], F_SETFD, FD_CLOEXEC);
    memset(&buf, 0, sizeof buf);
    memset(rec, 0, sizeof rec);
    rec[0].type = posix_file_action_type_DUP;
    rec[0].fd = p[1];
    rec[0].target = STDOUT_FILENO;
    rec[1].type = posix_file_action_type_CLOSE;
    rec[1].fd = p[1];

    memcpy(buf.raw + off, attr, sizeof *attr);
    off += sizeof *attr;
    memcpy(buf.raw + off, extra, extra_len);
    off += extra_len;
    memcpy(buf.raw + off, rec, sizeof rec);
    off += sizeof rec;
    memcpy(buf.raw + off, SS_PROBE, sizeof SS_PROBE);
    off += sizeof SS_PROBE;
    for (int i = 0; ss_argv[i]; i++) {
        size_t n = strlen(ss_argv[i]) + 1;

        memcpy(buf.raw + off, ss_argv[i], n);
        off += n;
        argbytes += n;
    }

    buf.m.i.type = _PROC_POSIX_SPAWN;
    buf.m.i.subtype = _PROC_SPAWN_START;
    buf.m.i.pathlen = sizeof SS_PROBE;
    buf.m.i.nargv = 2;
    buf.m.i.reserved[0] = PSPAWN_CHILD_ACTIONS;
    buf.m.i.reserved[1] = tag;
    buf.m.i.filact_bytes = sizeof rec;
    buf.m.i.argenv_bytes = (uint32_t) argbytes;
    buf.m.i.attr_bytes = attr_bytes;
    rc = msg_sendnc_r(ROOTTASK_COID, &buf, off, NULL, 0);
    (void) close(p[1]);
    if (rc > 0)
        *rfd = p[0];
    else
        (void) close(p[0]);
    return rc;
}

/* ss_raw_send of a request that must spawn the probe, and its report. 0, or -1
 * with why in detail.
 */
static int ss_raw_spawn(const _posix_spawnattr_t *attr, const void *extra,
                        uint32_t extra_len, uint16_t tag, uint32_t attr_bytes,
                        struct ss_state *st, char *detail, size_t len)
{
    int rfd, rc = ss_raw_send(attr, extra, extra_len, tag, attr_bytes, &rfd);

    if (rc <= 0) {
        snprintf(detail, len, "reply %d", rc);
        return -1;
    }
    return ss_collect(rc, rfd, st, detail, len);
}

/* A request the region's shape makes roottask refuse with EINVAL: a region of
 * attr_bytes declared, of which the attribute and extra_len bytes are sent.
 */
static void ss_raw_refused(const char *what, const void *extra,
                           uint32_t extra_len, uint16_t tag, uint32_t attr_bytes)
{
    _posix_spawnattr_t attr = {0};
    char name[128], detail[96];
    int rfd, rc;

    rc = ss_raw_send(&attr, extra, extra_len, tag, attr_bytes, &rfd);
    if (rc > 0)
        (void) ss_collect(rc, rfd, &(struct ss_state) {0}, detail,
                          sizeof detail);
    snprintf(name, sizeof name, SS_NAME ": %s fails with EINVAL", what);
    snprintf(detail, sizeof detail, "reply %d", rc);
    check(rc == -EINVAL, name, detail);
}

static atomic_int ss_pselect_phase; /* 1: about to wait, 2: returned */

/* Waits in pselect with SIGTERM blocked, until its pipe is written to. */
static void *ss_pselect_thread(void *arg)
{
    int fd = *(int *) arg;
    sigset_t m;
    fd_set rd;

    sigemptyset(&m);
    sigaddset(&m, SIGTERM);
    FD_ZERO(&rd);
    FD_SET(fd, &rd);
    atomic_store(&ss_pselect_phase, 1);
    (void) pselect(fd + 1, &rd, NULL, NULL,
                   &(struct timespec) {.tv_sec = 30}, &m);
    atomic_store(&ss_pselect_phase, 2);
    return NULL;
}

/* The mask sent is the calling thread's: another thread's pselect, which
 * blocks SIGTERM while it waits, is not in it.
 */
static void ss_other_thread_case(void)
{
    const struct timespec settle = {.tv_nsec = 200000000L};
    struct ss_state st;
    pthread_t th;
    char detail[128];
    int p[2];

    atomic_store(&ss_pselect_phase, 0);
    if (pipe(p) != 0) {
        test_fail(SS_NAME ": another thread's pselect mask", "setup failed");
        return;
    }
    if (pthread_create(&th, NULL, ss_pselect_thread, &p[0]) != EOK) {
        test_fail(SS_NAME ": another thread's pselect mask", "setup failed");
        (void) close(p[0]);
        (void) close(p[1]);
        return;
    }
    while (atomic_load(&ss_pselect_phase) == 0)
        (void) nanosleep(&settle, NULL);
    (void) nanosleep(&settle, NULL); /* from about to wait to waiting */
    if (ss_spawn(NULL, &st, detail, sizeof detail) != 0)
        test_fail(SS_NAME ": another thread's pselect mask", detail);
    else if (atomic_load(&ss_pselect_phase) != 1)
        test_skip(SS_NAME ": another thread's pselect mask",
                  "the pselect ended before the spawn");
    else
        check(!(st.blk & ss_bit(SIGTERM)),
              SS_NAME ": another thread's pselect mask is not inherited",
              detail);
    (void) write(p[1], "x", 1);
    (void) pthread_join(th, NULL);
    (void) close(p[0]);
    (void) close(p[1]);
}

/* The libc cases: the parent ignores SIGUSR1, catches SIGHUP and blocks
 * SIGUSR2.
 */
static void ss_libc_cases(void)
{
    struct sigaction ign = {.sa_handler = SIG_IGN}, caught = {0};
    struct sigaction old_usr1, old_hup;
    posix_spawnattr_t attr;
    struct ss_state st;
    sigset_t set, old_mask;
    char detail[128];

    caught.sa_handler = ss_caught;
    sigemptyset(&ign.sa_mask);
    sigemptyset(&caught.sa_mask);
    (void) sigaction(SIGUSR1, &ign, &old_usr1);
    (void) sigaction(SIGHUP, &caught, &old_hup);
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    (void) sigprocmask(SIG_BLOCK, &set, &old_mask);

    if (ss_spawn(NULL, &st, detail, sizeof detail) != 0) {
        test_fail(SS_NAME ": child without attributes", detail);
    } else {
        check(!!(st.ign & ss_bit(SIGUSR1)),
              SS_NAME ": a signal the parent ignores is ignored", detail);
        check(!!(st.dfl & ss_bit(SIGHUP)),
              SS_NAME ": a signal the parent catches is at SIG_DFL", detail);
        check(!!(st.blk & ss_bit(SIGUSR2)),
              SS_NAME ": without SETSIGMASK the parent's mask is kept",
              detail);
    }

    (void) posix_spawnattr_init(&attr);
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    (void) posix_spawnattr_setsigdefault(&attr, &set);
    (void) posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF);
    if (ss_spawn(&attr, &st, detail, sizeof detail) != 0)
        test_fail(SS_NAME ": child with SETSIGDEF", detail);
    else
        check((st.dfl & ss_bit(SIGUSR1)) && (st.blk & ss_bit(SIGUSR2)),
              SS_NAME ": SETSIGDEF puts a sigdefault signal at SIG_DFL",
              detail);
    (void) posix_spawnattr_destroy(&attr);

    (void) posix_spawnattr_init(&attr);
    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    (void) posix_spawnattr_setsigmask(&attr, &set);
    (void) posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK);
    if (ss_spawn(&attr, &st, detail, sizeof detail) != 0)
        test_fail(SS_NAME ": child with SETSIGMASK", detail);
    else
        check((st.blk & ss_bit(SIGTERM)) && !(st.blk & ss_bit(SIGUSR2)) &&
                  (st.ign & ss_bit(SIGUSR1)),
              SS_NAME ": SETSIGMASK replaces the mask with the attribute's",
              detail);
    (void) posix_spawnattr_destroy(&attr);

    (void) sigprocmask(SIG_SETMASK, &old_mask, NULL);
    (void) sigaction(SIGHUP, &old_hup, NULL);
    (void) sigaction(SIGUSR1, &old_usr1, NULL);
}

/* A tagged request by hand whose sigstate words both hold SIGKILL and SIGSTOP
 * beside a control signal, SIGUSR1 ignored and SIGUSR2 blocked; with
 * SETSIGMASK, the attribute's mask holds them beside SIGTERM.
 */
static void ss_raw_forbidden(int setmask)
{
    const uint64_t forbidden = ss_bit(SIGKILL) | ss_bit(SIGSTOP);
    _posix_spawnattr_t attr = {0};
    struct pspawn_sigstate sent;
    struct ss_state st;
    char name[128], detail[128];
    int ctl = setmask ? SIGTERM : SIGUSR2;

    sigemptyset(&sent.ignored);
    sigemptyset(&sent.mask);
    sigaddset(&sent.ignored, SIGUSR1);
    sigaddset(&sent.mask, SIGUSR2);
    sigaddset(&sent.ignored, SIGKILL);
    sigaddset(&sent.ignored, SIGSTOP);
    sigaddset(&sent.mask, SIGKILL);
    sigaddset(&sent.mask, SIGSTOP);
    if (setmask) {
        attr.flags = POSIX_SPAWN_SETSIGMASK;
        sigaddset(&attr.sig.mask, SIGKILL);
        sigaddset(&attr.sig.mask, SIGSTOP);
        sigaddset(&attr.sig.mask, SIGTERM);
    }
    snprintf(name, sizeof name,
             SS_NAME ": roottask drops SIGKILL and SIGSTOP%s",
             setmask ? " from the attribute's mask" : "");
    if (ss_raw_spawn(&attr, &sent, sizeof sent, PSPAWN_EXT_SIGSTATE,
                     pspawn_attr_bytes(PSPAWN_EXT_SIGSTATE), &st, detail,
                     sizeof detail) != 0) {
        test_fail(name, detail);
        return;
    }
    check(st.has_auxign && st.has_auxmask && !(st.auxign & forbidden) &&
              !(st.auxmask & forbidden) && (st.auxign & ss_bit(SIGUSR1)) &&
              (st.auxmask & ss_bit(ctl)) &&
              (!setmask || !(st.auxmask & ss_bit(SIGUSR2))),
          name, detail);
}

static void ss_raw_cases(void)
{
    _posix_spawnattr_t attr = {0};
    struct pspawn_sigstate sent = {0};
    unsigned char longer[sizeof sent + 8] = {0};
    struct ss_state st;
    char detail[128];

    ss_raw_forbidden(0);
    ss_raw_forbidden(1);

    /* Untagged, with the bytes of a sigstate after the attribute: they are not
     * read, and the child inherits nothing, as before.
     */
    sigaddset(&sent.ignored, SIGUSR1);
    sigaddset(&sent.mask, SIGUSR2);
    if (ss_raw_spawn(&attr, &sent, sizeof sent, 0,
                     (uint32_t) (sizeof attr + sizeof sent), &st, detail,
                     sizeof detail) != 0) {
        test_fail(SS_NAME ": untagged request with trailing bytes spawns",
                  detail);
    } else {
        check(!st.has_auxign && !st.has_auxmask && !st.ign && !st.blk,
              SS_NAME ": untagged request with trailing bytes spawns as before",
              detail);
    }

    ss_raw_refused("a tag with an unknown part", &sent, sizeof sent,
                   PSPAWN_EXT_SIGSTATE | 0x2U,
                   (uint32_t) (sizeof attr + sizeof sent));
    ss_raw_refused("a tagged request with a short part", &sent,
                   sizeof sent - 8, PSPAWN_EXT_SIGSTATE,
                   (uint32_t) (sizeof attr + sizeof sent - 8));
    ss_raw_refused("a tagged request with an overlong part", longer,
                   sizeof longer, PSPAWN_EXT_SIGSTATE,
                   (uint32_t) (sizeof attr + sizeof longer));

    /* Declared longer than it is sent: the region's shape is checked before
     * the request's length.
     */
    ss_raw_refused("a tagged request declaring an overlong part", &sent,
                   sizeof sent, PSPAWN_EXT_SIGSTATE,
                   (uint32_t) (sizeof attr + sizeof longer));
}

void test_spawn_signal_inherit(void)
{
    printf("\n[" SS_NAME "]\n");
    ss_libc_cases();
    ss_other_thread_case();
    ss_raw_cases();
}
