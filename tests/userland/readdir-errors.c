/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * readdir failures in the toolbox's directory walkers. readdir returns NULL at
 * the end of a directory and on a failure alike, and only errno tells them
 * apart; ls, find, ps, top and mount must report a failure and exit 1 rather
 * than take it for the end of a complete listing.
 *
 * ls and find list a directory served here whose second read answers with a
 * record of d_reclen 0, which readdir fails with EIO. ps, top and mount read
 * /proc, which cannot be made to fail, so they run with readdir-inject.so
 * preloaded: it fails the stream of /proc, or of a directory of /proc/mount,
 * with EIO after one entry, or in its control mode ends it cleanly after an
 * entry that leaves a stale errno behind.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <devctl/common.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/ioserv-devctl.h>
#include <sys/ioserv.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "test.h"

#define RDE_PATH "/readdir-errors"
#define RDE_GOOD RDE_PATH "/good"
#define RDE_MOUNT_DIR "/proc/mount" RDE_PATH
#define RDE_NAME "readdir failure"
#define RDE_ENTRY "alpha"
#define RDE_PRELOAD "LD_PRELOAD=/lib/readdir-inject.so"
#define RDE_MARK "/dev/shmem/readdir-inject.mark"
#define RDE_OUT_MAX 4096

/* What an open names: the failing directory, the clean one, or a file. */
enum rde_kind { RDE_BAD_DIR, RDE_GOOD_DIR, RDE_FILE };

struct rde_ocb {
    enum rde_kind kind;
    int reads; /* _IO_READs this open has answered */
};

static int rde_open(ioserv_context_t *ctp,
                    io_open_t *msg,
                    void *handle,
                    void *extra)
{
    const char *path = msg->connect.path;
    struct rde_ocb *ocb;
    enum rde_kind kind;

    (void) handle;
    (void) extra;
    if (!path[0])
        kind = RDE_BAD_DIR;
    else if (!strcmp(path, "good"))
        kind = RDE_GOOD_DIR;
    else if (!strcmp(path, RDE_ENTRY) || !strcmp(path, "good/" RDE_ENTRY))
        kind = RDE_FILE;
    else
        return ENOENT;
    if (!(ocb = calloc(1, sizeof *ocb)))
        return ENOMEM;
    ocb->kind = kind;
    if (ioserv_open_bind(ctp, ocb, NULL) == -1) {
        int err = errno;

        free(ocb);
        return err;
    }
    return EOK;
}

static int rde_close_ocb(ioserv_context_t *ctp, void *reserved, void *ocb)
{
    (void) ctp;
    (void) reserved;
    free(ocb);
    return EOK;
}

static int rde_stat(ioserv_context_t *ctp, io_stat_t *msg, void *raw)
{
    struct rde_ocb *ocb = raw;

    memset(&msg->o, 0, sizeof msg->o);
    msg->o.st_ino = (ino_t) ocb->kind + 1;
    msg->o.st_mode = ocb->kind == RDE_FILE ? S_IFREG | 0644 : S_IFDIR | 0755;
    msg->o.st_nlink = 1;
    return IOSERV_PTR(ctp, &msg->o, sizeof msg->o);
}

/* opendir sets the flags. */
static int rde_devctl(ioserv_context_t *ctp, io_devctl_t *msg, void *ocb)
{
    (void) ctp;
    (void) ocb;
    return msg->i.devctl_cmd == DEVCTL_SET_FLAGS ? EOK : ENOSYS;
}

/* A directory's first read is one entry, RDE_ENTRY. The failing directory
 * answers the second with a record of d_reclen 0; the clean one with nothing,
 * the end.
 */
static int rde_read(ioserv_context_t *ctp, io_read_t *msg, void *raw)
{
    struct rde_ocb *ocb = raw;
    union {
        struct dirent d;
        char bytes[32];
    } rec;
    int n = ocb->reads++;
    bool bad = n == 1 && ocb->kind == RDE_BAD_DIR;
    size_t len = n == 0 || bad ? sizeof rec : 0;

    if (ocb->kind == RDE_FILE)
        return EIO; /* nothing here reads a file */
    memset(&rec, 0, sizeof rec);
    rec.d.d_ino = 3;
    rec.d.d_namelen = (uint16_t) strlen(RDE_ENTRY);
    memcpy(rec.d.d_name, RDE_ENTRY, sizeof RDE_ENTRY);
    rec.d.d_reclen = bad ? 0 : (uint16_t) len;
    if (len > msg->i.nbytes)
        return EINVAL;
    (void) msg_reply(ctp->rcvid, (int) len, &rec, (int) len);
    return IOSERV_NOREPLY;
}

static const ioserv_connect_ops_t rde_connect_ops = {
    .nfuncs = IOSERV_CONNECT_NFUNCS,
    .open = rde_open,
};

static const ioserv_ops_t rde_io_ops = {
    .nfuncs = IOSERV_IO_NFUNCS,
    .read = rde_read,
    .close_ocb = rde_close_ocb,
    .stat = rde_stat,
    .devctl = rde_devctl,
};

static void rde_context_free(void *raw)
{
    dispatch_context_free(raw);
}

/* Serves with the context it is given, which it frees when cancelled. */
static void *rde_server(void *raw)
{
    dispatch_context_t *ctp = raw;

    pthread_cleanup_push(rde_context_free, ctp);
    while (dispatch_block(ctp))
        (void) dispatch_handler(ctp);
    pthread_cleanup_pop(1);
    return NULL;
}

/* The contents of path, NUL-terminated, and the file removed. With missing, a
 * file that does not exist reads as empty. False if the file could not be read,
 * holds a NUL byte, or does not fit in size - 1 bytes: none of them would be
 * compared whole.
 */
static bool rde_slurp(const char *path, char *buf, size_t size, bool missing)
{
    size_t got = 0;
    ssize_t n = 0;
    int fd = open(path, O_RDONLY);

    buf[0] = '\0';
    if (fd < 0)
        return missing && errno == ENOENT;
    while (got + 1 < size && (n = read(fd, buf + got, size - 1 - got)) > 0)
        got += (size_t) n;
    if (n >= 0 && got + 1 == size) {
        char more;

        n = read(fd, &more, 1) == 0 ? 0 : -1;
    }
    (void) close(fd);
    buf[got] = '\0';
    (void) unlink(path);
    return n >= 0 && strlen(buf) == got;
}

struct rde_run {
    int code; /* exit status, or -1 if it did not exit */
    char out[RDE_OUT_MAX];
    char err[RDE_OUT_MAX];
    char mark[64]; /* what readdir-inject.so recorded */
};

/* Run /bin/ARGV[0] with stdin /dev/null and the given environment, and keep
 * its exit status, stderr, readdir-inject.so's record (RDE_MARK) and, with
 * want_out, its stdout in *r; without, stdout goes to /dev/null. False if it
 * could not be spawned or its output could not be read.
 */
static bool rde_spawn(char *const argv[],
                      char *const envp[],
                      bool want_out,
                      struct rde_run *r)
{
    posix_spawn_file_actions_t fa;
    char path[64], outp[64], errp[64];
    pid_t pid;
    int rc, status = 0;
    bool read_ok;

    snprintf(path, sizeof path, "/bin/%s", argv[0]);
    snprintf(outp, sizeof outp, "/dev/shmem/rde-%d.out", (int) getpid());
    snprintf(errp, sizeof errp, "/dev/shmem/rde-%d.err", (int) getpid());
    r->code = -1;
    r->out[0] = r->err[0] = r->mark[0] = '\0';
    (void) unlink(RDE_MARK);
    if (posix_spawn_file_actions_init(&fa))
        return false;
    rc = posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null",
                                          O_RDONLY, 0);
    if (!rc)
        rc = posix_spawn_file_actions_addopen(
            &fa, STDOUT_FILENO, want_out ? outp : "/dev/null",
            O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (!rc)
        rc = posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, errp,
                                              O_WRONLY | O_CREAT | O_TRUNC,
                                              0600);
    if (!rc)
        rc = posix_spawn(&pid, path, &fa, NULL, argv, envp);
    (void) posix_spawn_file_actions_destroy(&fa);
    if (rc) {
        (void) unlink(outp);
        (void) unlink(errp);
        return false;
    }
    /* 20 s: top -n 1 and mount finish at once; a hang is a failure. */
    if (!test_waitpid_ms(pid, &status, 20000))
        (void) test_kill_reap_ms(pid, &status, 5000);
    else if (WIFEXITED(status))
        r->code = WEXITSTATUS(status);
    read_ok = !want_out || rde_slurp(outp, r->out, sizeof r->out, false);
    read_ok = rde_slurp(errp, r->err, sizeof r->err, false) && read_ok;
    return rde_slurp(RDE_MARK, r->mark, sizeof r->mark, true) && read_ok;
}

/* Run argv and check it exits code, with stdout out when out is given, stderr
 * err (empty when err is NULL), and readdir-inject.so's record mark (none when
 * mark is NULL).
 */
static void rde_case(const char *name,
                     char *const argv[],
                     char *const envp[],
                     int code,
                     const char *out,
                     const char *err,
                     const char *mark)
{
    static struct rde_run r;
    char full[128], detail[320];

    snprintf(full, sizeof full, RDE_NAME ": %s", name);
    if (!rde_spawn(argv, envp, out != NULL, &r)) {
        test_fail(full, "spawn failed or its output could not be read");
        return;
    }
    snprintf(detail, sizeof detail,
             "exit %d (want %d), stderr \"%.120s\", injected \"%.16s\"",
             r.code, code, r.err, r.mark);
    check(r.code == code && !strcmp(r.err, err ? err : "") &&
              !strcmp(r.mark, mark ? mark : "") &&
              (!out || !strcmp(r.out, out)),
          full, detail);
}

static void rde_cases(void)
{
    const char *eio = strerror(EIO);
    char want[160];
    char *ls_bad[] = {"ls", RDE_PATH, NULL};
    char *find_bad[] = {"find", RDE_PATH, NULL};
    char *ls_good[] = {"ls", RDE_GOOD, NULL};
    char *find_good[] = {"find", RDE_GOOD, NULL};
    char *ps[] = {"ps", NULL};
    char *top[] = {"top", "-n", "1", NULL};
    char *mount[] = {"mount", NULL};
    char *plain[] = {NULL};
    char *env[] = {RDE_PRELOAD, "READDIR_INJECT_MARK=" RDE_MARK, NULL, NULL};

    /* The served directory fails its second read. */
    snprintf(want, sizeof want, "ls: " RDE_PATH ": %s\n", eio);
    rde_case("ls of a directory whose read fails exits 1", ls_bad, plain, 1,
             RDE_ENTRY "\n", want, NULL);
    snprintf(want, sizeof want, "find: " RDE_PATH ": %s\n", eio);
    rde_case("find of a directory whose read fails exits 1", find_bad, plain,
             1, RDE_PATH "\n" RDE_PATH "/" RDE_ENTRY "\n", want, NULL);
    rde_case("ls of a directory that ends exits 0", ls_good, plain, 0,
             RDE_ENTRY "\n", NULL, NULL);
    rde_case("find of a directory that ends exits 0", find_good, plain, 0,
             RDE_GOOD "\n" RDE_GOOD "/" RDE_ENTRY "\n", NULL, NULL);

    /* /proc and a directory of /proc/mount fail after one entry. */
    env[2] = "READDIR_INJECT=eio:/proc";
    snprintf(want, sizeof want, "ps: /proc: %s\n", eio);
    rde_case("ps with /proc failing exits 1", ps, env, 1, NULL, want, "eio\n");
    snprintf(want, sizeof want, "top: /proc: %s\n", eio);
    rde_case("top -n 1 with /proc failing exits 1", top, env, 1, NULL, want,
             "eio\n");
    env[2] = "READDIR_INJECT=eio:" RDE_MOUNT_DIR;
    snprintf(want, sizeof want, "mount: " RDE_MOUNT_DIR ": %s\n", eio);
    rde_case("mount with a /proc/mount directory failing exits 1", mount, env,
             1, NULL, want, "eio\n");

    /* The control: an entry leaves a stale errno, then the stream ends. */
    env[2] = "READDIR_INJECT=end:" RDE_GOOD;
    rde_case("ls past a stale errno exits 0", ls_good, env, 0, NULL, NULL,
             "end\n");
    rde_case("find past a stale errno exits 0", find_good, env, 0, NULL, NULL,
             "end\n");
    env[2] = "READDIR_INJECT=end:/proc";
    rde_case("ps past a stale errno exits 0", ps, env, 0, NULL, NULL, "end\n");
    rde_case("top -n 1 past a stale errno exits 0", top, env, 0, NULL, NULL,
             "end\n");
    env[2] = "READDIR_INJECT=end:" RDE_MOUNT_DIR;
    rde_case("mount past a stale errno exits 0", mount, env, 0, NULL, NULL,
             "end\n");
}

void test_readdir_errors(void)
{
    dispatch_t *dpp;
    dispatch_context_t *ctp;
    pthread_t server;
    int id;

    if (!(dpp = dispatch_create())) {
        test_fail(RDE_NAME ": dispatch", strerror(errno));
        return;
    }
    id = ioserv_attach(dpp, NULL, RDE_PATH, _FTYPE_ANY, IOSERV_FLAG_DIR,
                       &rde_connect_ops, &rde_io_ops, NULL);
    if (id == -1) {
        test_fail(RDE_NAME ": attach", strerror(errno));
        (void) dispatch_destroy(dpp);
        return;
    }
    if (!(ctp = dispatch_context_alloc(dpp))) {
        test_fail(RDE_NAME ": server context", strerror(errno));
        (void) ioserv_detach(dpp, id, 0);
        (void) dispatch_destroy(dpp);
        return;
    }
    if (pthread_create(&server, NULL, rde_server, ctp) != 0) {
        test_fail(RDE_NAME ": server thread", "pthread_create failed");
        dispatch_context_free(ctp);
        (void) ioserv_detach(dpp, id, 0);
        (void) dispatch_destroy(dpp);
        return;
    }
    rde_cases();
    (void) ioserv_detach(dpp, id, 0);
    (void) pthread_cancel(server);
    (void) pthread_join(server, NULL);
    (void) dispatch_destroy(dpp);
}
