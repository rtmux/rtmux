/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* perm: file mode bits on open in the boot cpio (served by roottask) and in
 * the romfs on /usr. Both images carry the same fixtures under share/perm
 * (scripts/gen-perm-fixtures.sh): group-file 0640 and group-dir 0710 owned by
 * root and group PERM_GID, and private-dir 0700 owned by root. /usr.romfs, in
 * the cpio of some builds, is root's alone. The cases run in
 * this process under other effective ids, as uid 1000 with PERM_GID among its
 * supplementary groups and as uid 1001 without it.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/iomsg.h>
#include <sys/mman.h>
#include <sys/pathmsg.h>
#include <sys/procmsg.h>
#include <sys/rtmux-core.h>
#include <sys/stat.h>
#include <unistd.h>

#include "test.h"

#define PERM_GID 4242

static int perm_setgroups(int n, const gid_t *groups)
{
    struct {
        struct _proc_getsetid id;
        gid_t groups[NGROUPS_MAX];
    } msg = {0};

    msg.id.type = _PROC_GETSETID;
    msg.id.subtype = _PROC_ID_SETGROUPS;
    msg.id.ngroups = n;
    if (n)
        memcpy(&msg.id + 1, groups, (size_t) n * sizeof *groups);
    return msg_sendnc(ROOTTASK_COID, &msg,
                      sizeof msg.id + (size_t) n * sizeof *groups, 0,
                      0) == -1
               ? -1
               : 0;
}

/* Take on uid, its group of the same number and the one supplementary group
 * extra (none when 0), as effective ids a root real uid can drop again.
 */
static bool perm_become(uid_t uid, gid_t extra)
{
    return perm_setgroups(extra ? 1 : 0, &extra) == 0 &&
           setegid((gid_t) uid) == 0 && seteuid(uid) == 0;
}

static bool perm_restore(int n, const gid_t *groups)
{
    return seteuid(0) == 0 && setegid(0) == 0 && perm_setgroups(n, groups) == 0;
}

static void expect_errno(int ok, int want, const char *fs, const char *what)
{
    int err = errno;
    char name[128], detail[96];

    snprintf(name, sizeof name, "perm %s: %s", fs, what);
    snprintf(detail, sizeof detail, "%s, errno %d, want %d",
             ok ? "failed" : "succeeded", ok ? err : 0, want);
    check(ok && err == want, name, detail);
}

static void expect_ok(int cond, const char *fs, const char *what)
{
    int err = errno;
    char name[128], detail[48];

    snprintf(name, sizeof name, "perm %s: %s", fs, what);
    snprintf(detail, sizeof detail, "errno %d", err);
    check(cond, name, detail);
}

static void open_denied(const char *path, int oflag, const char *fs,
                        const char *what)
{
    int fd;

    errno = 0;
    fd = open(path, oflag, 0600);
    expect_errno(fd == -1, EACCES, fs, what);
    if (fd != -1)
        (void) close(fd);
}

static void read_allowed(const char *path, const char *text, const char *fs,
                         const char *what)
{
    char buf[32] = {0};
    int fd = open(path, O_RDONLY);
    ssize_t n = fd == -1 ? -1 : read(fd, buf, sizeof buf - 1);

    expect_ok(n >= (ssize_t) strlen(text) && !strncmp(buf, text, strlen(text)),
              fs, what);
    if (fd != -1)
        (void) close(fd);
}

static void stat_denied(const char *path, const char *fs, const char *what)
{
    struct stat st;

    errno = 0;
    expect_errno(stat(path, &st) == -1, EACCES, fs, what);
}

/* An open with the access mode that asks for neither reading nor writing is
 * not checked for read permission, so nothing may be read through it.
 */
static void no_access_open(const char *path, const char *fs)
{
    char c;
    void *map;
    int fd = open(path, O_ACCMODE);

    if (fd == -1) {
        expect_ok(errno == EACCES, fs, "an open for no access yields no data");
        return;
    }
    errno = 0;
    expect_errno(read(fd, &c, 1) == -1, EBADF, fs,
                 "read through an open for no access");
    map = mmap(NULL, 1, PROT_READ, MAP_PRIVATE, fd, 0);
    expect_ok(map == MAP_FAILED, fs, "mmap through an open for no access");
    if (map != MAP_FAILED)
        (void) munmap(map, 1);
    (void) close(fd);
}

static void perm_root(const char *dir, const char *fs)
{
    char path[96];
    struct stat st;

    snprintf(path, sizeof path, "%s/group-file", dir);
    expect_ok(stat(path, &st) == 0 && (st.st_mode & 07777) == 0640 &&
                  st.st_uid == 0 && st.st_gid == PERM_GID,
              fs, "fixture owner and mode");
    snprintf(path, sizeof path, "%s/private-dir/inner", dir);
    read_allowed(path, "inner data", fs, "root reads below a 0700 directory");
}

static void perm_member(const char *dir, const char *fs)
{
    char path[96];
    struct stat st;
    DIR *dp;

    snprintf(path, sizeof path, "%s/group-file", dir);
    read_allowed(path, "group data", fs, "uid 1000 reads the group-only file");
    snprintf(path, sizeof path, "%s/group-dir/inner", dir);
    read_allowed(path, "inner data", fs,
                 "uid 1000 searches the group-only directory");
    snprintf(path, sizeof path, "%s/group-dir", dir);
    errno = 0;
    dp = opendir(path);
    expect_errno(!dp, EACCES, fs, "uid 1000 lists a search-only directory");
    if (dp)
        (void) closedir(dp);

    snprintf(path, sizeof path, "%s/private-dir", dir);
    expect_ok(stat(path, &st) == 0, fs, "uid 1000 stats the 0700 directory");
    open_denied(path, O_RDONLY, fs, "uid 1000 opens the 0700 directory");
    snprintf(path, sizeof path, "%s/private-dir/inner", dir);
    open_denied(path, O_RDONLY, fs, "uid 1000 opens below a 0700 directory");
    stat_denied(path, fs, "uid 1000 stats below a 0700 directory");
    snprintf(path, sizeof path, "%s/private-dir/.", dir);
    stat_denied(path, fs, "uid 1000 looks up dot in a 0700 directory");
    snprintf(path, sizeof path, "%s/private-dir/absent", dir);
    open_denied(path, O_RDONLY, fs, "uid 1000 probes a name in a 0700 directory");
    open_denied(path, O_RDONLY | O_CREAT, fs,
                "uid 1000 creates in a 0700 directory");
    snprintf(path, sizeof path, "%s/absent", dir);
    errno = 0;
    expect_errno(open(path, O_RDONLY) == -1, ENOENT, fs,
                 "a missing name in a searchable directory");
}

static void perm_stranger(const char *dir, const char *fs)
{
    char path[96];
    struct stat st;

    snprintf(path, sizeof path, "%s/group-file", dir);
    open_denied(path, O_RDONLY, fs, "uid 1001 opens the group-only file");
    expect_ok(stat(path, &st) == 0, fs, "uid 1001 stats the group-only file");
    no_access_open(path, fs);
    snprintf(path, sizeof path, "%s/group-dir/inner", dir);
    open_denied(path, O_RDONLY, fs, "uid 1001 opens in the group-only directory");
    stat_denied(path, fs, "uid 1001 searches the group-only directory");
}

/* access() asks with the real ids, so must the search of the path to it. */
static void perm_real_ids(const char *dir, const char *fs)
{
    char path[96];
    struct stat st;
    int rc, err;

    snprintf(path, sizeof path, "%s/private-dir/inner", dir);
    if (setreuid(1000, 0) != 0) {
        expect_ok(0, fs, "take on real uid 1000");
        return;
    }
    expect_ok(stat(path, &st) == 0, fs, "effective root searches");
    errno = 0;
    rc = access(path, F_OK);
    err = errno;
    expect_ok(setreuid(0, 0) == 0, fs, "restore the real uid");
    errno = err;
    expect_errno(rc == -1, EACCES, fs, "access searches with the real uid");
}

static void perm_shadow(void)
{
    char c;
    int fd = open("/etc/shadow", O_RDONLY);

    expect_ok(fd != -1 && read(fd, &c, 1) == 1, "/etc", "root reads shadow");
    if (fd != -1)
        (void) close(fd);
}

/* A connect as a client might send it by hand, with any spelling of the name,
 * to the server of one entry. Returns 0 when it opened, else the errno.
 */
static int raw_open(const struct _io_connect_entry *entry, const char *path)
{
    union {
        struct _io_connect connect;
        char bytes[256];
    } msg;
    char reply[256];
    size_t len = strlen(path) + 1;
    int coid, err = 0;

    coid = connect_attach(entry->nd, entry->pid, entry->chid, 0, 0);
    if (coid == -1)
        return errno;
    memset(&msg, 0, sizeof msg);
    msg.connect.type = _IO_CONNECT;
    msg.connect.subtype = _IO_CONNECT_OPEN;
    msg.connect.file_type = _FTYPE_ANY;
    msg.connect.reply_max = sizeof reply;
    msg.connect.handle = entry->handle;
    msg.connect.ioflag = O_RDONLY + 1;
    msg.connect.path_len = (uint16_t) len;
    memcpy(msg.connect.path, path, len);
    if (msg_send(coid, &msg, offsetof(struct _io_connect, path) + len, reply,
                 sizeof reply) == -1) {
        err = errno;
    } else {
        io_close_t closing = {.i = {.type = _IO_CLOSE,
                                    .combine_len = sizeof closing.i}};

        if (msg_send(coid, &closing, sizeof closing.i, NULL, 0) == -1)
            err = errno;
    }
    (void) __connect_detach((uint64_t) coid);
    return err;
}

/* The entry of the server of the boot cpio, mounted at the root: among those
 * the path manager lists for a file in it, the one that opens that file.
 */
static bool cpio_entry(struct _io_connect_entry *out)
{
    union {
        struct _io_connect connect;
        char bytes[256];
    } msg;
    union {
        struct _io_connect_link_reply link;
        char bytes[1024];
    } reply;
    static const char name[] = "share/perm/group-file";
    const struct _io_connect_entry *entry =
        (const void *) (reply.bytes + sizeof reply.link);

    memset(&msg, 0, sizeof msg);
    memset(&reply, 0, sizeof reply);
    msg.connect.type = _IO_CONNECT;
    msg.connect.subtype = _IO_CONNECT_OPEN;
    msg.connect.file_type = _FTYPE_ANY;
    msg.connect.reply_max = sizeof reply;
    msg.connect.entry_max = 8;
    msg.connect.handle = PATH_HANDLE;
    msg.connect.ioflag = O_RDONLY + 1;
    msg.connect.path_len = sizeof name;
    memcpy(msg.connect.path, name, sizeof name);
    if (msg_send(ROOTTASK_COID, &msg,
                 offsetof(struct _io_connect, path) + sizeof name, &reply,
                 sizeof reply) == -1)
        return false;
    for (unsigned i = 0; i < reply.link.nentries && i < 8; i++) {
        if (raw_open(&entry[i], name) == 0) {
            *out = entry[i];
            return true;
        }
    }
    return false;
}

static void perm_raw_names(const struct _io_connect_entry *entry)
{
    static const char *const names[] = {
        "share/perm/private-dir/inner",    "/share/perm/private-dir/inner",
        "//share/perm/private-dir/inner",  ".//share/perm/private-dir/inner",
        "/.//share/perm/private-dir/inner", "./share/perm/private-dir/inner",
    };
    static const char *const links[] = {
        "/share/perm/slash-link",
        "/share/perm/dot-link",
    };

    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        char what[96];
        int err = raw_open(entry, names[i]);

        snprintf(what, sizeof what, "uid 1001 sends %s", names[i]);
        errno = err;
        expect_errno(err != 0, EACCES, "cpiofs raw", what);
    }
    for (size_t i = 0; i < sizeof links / sizeof links[0]; i++)
        open_denied(links[i], O_RDONLY, "cpiofs", links[i]);
}

static void perm_links_as_root(void)
{
    read_allowed("/share/perm/slash-link", "inner data", "cpiofs",
                 "root follows a target starting with //");
    read_allowed("/share/perm/dot-link", "inner data", "cpiofs",
                 "root follows a target starting with /.//");
}

/* An initramfs for a board with no NVMe carries the whole /usr image, with its
 * password hashes, as one file.
 */
static void perm_embedded_usr(void)
{
    struct stat st;

    if (stat("/usr.romfs", &st) != 0) {
        test_skip("perm /usr.romfs", "not in this initramfs");
        return;
    }
    expect_ok(st.st_uid == 0 && !(st.st_mode & 077), "/usr.romfs",
              "only root may access the image");
    if (!perm_become(1000, 0)) {
        test_fail("perm setup", "cannot take on uid 1000");
        return;
    }
    open_denied("/usr.romfs", O_RDONLY, "/usr.romfs", "uid 1000 opens it");
    if (!perm_restore(0, NULL))
        test_fail("perm setup", "cannot return to root");
}

void test_perm(void)
{
    static const struct {
        const char *fs, *dir;
    } trees[] = {
        {"cpiofs", "/share/perm"},
        {"romfs", "/usr/share/perm"},
    };
    gid_t saved[NGROUPS_MAX];
    int nsaved;

    if (getuid() != 0 || geteuid() != 0) {
        test_skip("perm", "needs root");
        return;
    }
    nsaved = getgroups(NGROUPS_MAX, saved);
    if (nsaved < 0) {
        test_fail("perm setup", "getgroups failed");
        return;
    }
    perm_shadow();
    perm_embedded_usr();
    perm_links_as_root();
    {
        struct _io_connect_entry entry;

        if (!cpio_entry(&entry)) {
            test_fail("perm raw", "no entry for the boot cpio");
        } else if (perm_become(1001, 0)) {
            perm_raw_names(&entry);
        } else {
            test_fail("perm setup", "cannot take on uid 1001");
        }
        if (!perm_restore(0, NULL))
            test_fail("perm setup", "cannot return to root");
    }
    for (size_t i = 0; i < sizeof trees / sizeof trees[0]; i++) {
        perm_root(trees[i].dir, trees[i].fs);
        if (perm_become(1000, PERM_GID))
            perm_member(trees[i].dir, trees[i].fs);
        else
            test_fail("perm setup", "cannot take on uid 1000");
        if (i == 0 && geteuid() == 1000)
            open_denied("/etc/shadow", O_RDONLY, "/etc",
                        "uid 1000 opens shadow");
        if (!perm_restore(0, NULL)) {
            test_fail("perm setup", "cannot return to root");
            break;
        }
        if (perm_become(1001, 0))
            perm_stranger(trees[i].dir, trees[i].fs);
        else
            test_fail("perm setup", "cannot take on uid 1001");
        if (!perm_restore(0, NULL)) {
            test_fail("perm setup", "cannot return to root");
            break;
        }
        perm_real_ids(trees[i].dir, trees[i].fs);
    }
    if (!perm_restore(nsaved, saved))
        test_fail("perm cleanup", "cannot restore the credentials");
}
