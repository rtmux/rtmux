/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* vi's save in the guest: on /dev/shmem, where the namespace holds the files
 * itself, and on the ext4 volume at /fs/root where there is one.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "test.h"

#include "../../userland/utils/vi-save.c"

static void save_line(const void *arg,
                     size_t index,
                     const char **data,
                     size_t *len)
{
    (void) index;
    *data = arg;
    *len = strlen(arg);
}

static int guest_save(const char *path, const char *text)
{
    const char *what = "";
    int rc = vi_save_file(path, 1, save_line, text, &what);

    if (rc != 0)
        printf("vi save %s: %s: %s\n", path, what, strerror(errno));
    return rc;
}

static int guest_holds(const char *path, const char *text)
{
    char got[64];
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, got, sizeof got);

    if (fd >= 0)
        (void) close(fd);
    return n == (ssize_t) strlen(text) && !memcmp(got, text, (size_t) n);
}

/* Root saves a file of another group: the group it passes to, root's, and
 * others keep only what the old group and others both had.
 */
static void other_group(const char *doc, const char *fs)
{
    struct stat st;
    mode_t mask;
    char name[64];
    int fd = -1;

    (void) unlink(doc);
    mask = umask(0);
    if (setegid(1000) == 0)
        fd = open(doc, O_WRONLY | O_CREAT | O_EXCL, 0664);
    (void) umask(mask);
    snprintf(name, sizeof name, "vi group fixture on %s", fs);
    check(setegid(0) == 0 && fd >= 0 && close(fd) == 0 && stat(doc, &st) == 0 &&
              st.st_gid == 1000 && (st.st_mode & 07777) == 0664,
          name, strerror(errno));
    snprintf(name, sizeof name, "vi gives no new group access on %s", fs);
    check(guest_save(doc, "regrouped") == 0 && stat(doc, &st) == 0 &&
              st.st_gid == 0 && (st.st_mode & 07777) == 0644,
          name, strerror(errno));
    (void) unlink(doc);
    mask = umask(0);
    fd = -1;
    if (setegid(1000) == 0)
        fd = open(doc, O_WRONLY | O_CREAT | O_EXCL, 0660);
    (void) umask(mask);
    snprintf(name, sizeof name, "vi drops a group's access on %s", fs);
    check(setegid(0) == 0 && fd >= 0 && close(fd) == 0 &&
              guest_save(doc, "private") == 0 && stat(doc, &st) == 0 &&
              (st.st_mode & 07777) == 0600,
          name, strerror(errno));
    (void) unlink(doc);
}

/* Root saves a file whose owner may not read it while others may. The owner
 * becomes one of the others and gains nothing.
 */
static void other_owner(const char *doc)
{
    struct stat st;
    mode_t mask;
    int fd = -1;

    (void) unlink(doc);
    mask = umask(0);
    if (seteuid(1000) == 0)
        fd = open(doc, O_WRONLY | O_CREAT | O_EXCL, 0044);
    (void) umask(mask);
    check(seteuid(0) == 0 && fd >= 0 && close(fd) == 0 &&
              guest_save(doc, "taken") == 0 && stat(doc, &st) == 0 &&
              st.st_uid == 0 && (st.st_mode & 07777) == 0,
          "vi gives a former owner no new access", strerror(errno));
    (void) unlink(doc);
}

void test_vi_save_shm(void)
{
    static const char doc[] = "/dev/shmem/vi-save-doc";
    struct stat st;
    mode_t mask;
    int fd;

    (void) unlink(doc);
    check(guest_save(doc, "first") == 0 && guest_holds(doc, "first\n"),
          "vi creates a file on /dev/shmem", strerror(errno));
    (void) unlink(doc);
    mask = umask(0);
    fd = open(doc, O_WRONLY | O_CREAT | O_EXCL, 0640);
    (void) umask(mask);
    check(fd >= 0 && close(fd) == 0, "vi shm fixture", strerror(errno));
    check(guest_save(doc, "second") == 0 && guest_holds(doc, "second\n"),
          "vi replaces a file on /dev/shmem", strerror(errno));
    check(stat(doc, &st) == 0 && (st.st_mode & 07777) == 0640,
          "vi keeps the mode on /dev/shmem", strerror(errno));
    other_group(doc, "/dev/shmem");
    other_owner(doc);
}

/* What lkl-fsd makes a user's own, so that they can save it again. */
static void ext4_owner(void)
{
    static const char own[] = "/fs/root/vi-own", other[] = "/fs/root/vi-other";
    struct stat st;
    int fd;

    errno = 0;
    fd = open("/fs/root/dir", O_RDONLY | O_CREAT, 0644);
    check(fd == -1 && errno == EISDIR, "ext4 open with O_CREAT of a directory",
          strerror(errno));
    if (fd >= 0)
        (void) close(fd);
    (void) unlink(own);
    (void) unlink(other);
    fd = open(other, O_WRONLY | O_CREAT | O_EXCL, 0644);
    check(fd >= 0 && close(fd) == 0, "ext4 owner fixture", strerror(errno));
    /* The real uid too: vi's save asks access(), which goes by it. */
    if (setegid(1000) != 0 || setreuid(1000, 0) != 0 || seteuid(1000) != 0) {
        test_fail("ext4 owner", "cannot take on uid 1000");
    } else {
        fd = open(own, O_WRONLY | O_CREAT, 0600);
        check(fd >= 0 && fstat(fd, &st) == 0 && st.st_uid == 1000 &&
                  st.st_gid == 1000,
              "ext4 gives a new file to its creator", strerror(errno));
        if (fd >= 0)
            (void) close(fd);
        check(access(own, W_OK) == 0 && guest_save(own, "first") == 0 &&
                  guest_save(own, "second") == 0 &&
                  guest_holds(own, "second\n"),
              "vi saves a user's own ext4 file twice", strerror(errno));
        check(stat(own, &st) == 0 && st.st_uid == 1000 &&
                  (st.st_mode & 07777) == 0600,
              "the saved ext4 file stays the user's", strerror(errno));
        fd = open(other, O_RDONLY | O_CREAT, 0644);
        check(fd >= 0 && fstat(fd, &st) == 0 && st.st_uid == 0,
              "ext4 keeps the owner of a file it did not create",
              strerror(errno));
        if (fd >= 0)
            (void) close(fd);
        (void) unlink(own);
    }
    check(seteuid(0) == 0 && setreuid(0, 0) == 0 && setegid(0) == 0,
          "return to root", strerror(errno));
    (void) unlink(other);
}

static int link_reads(const char *path, const char *target)
{
    char got[64] = {0};
    struct stat st;

    return lstat(path, &st) == 0 && S_ISLNK(st.st_mode) &&
           readlink(path, got, sizeof got - 1) == (ssize_t) strlen(target) &&
           !strcmp(got, target);
}

/* The links the harness stores in the volume: rel-link to dir/linked, new-link
 * to dir/made, which is not there yet, long-link to a target longer than
 * PATH_MAX, and abs-link to a name under /dev/shmem, which only means that
 * outside the volume.
 */
static void ext4_links(void)
{
    static const char rel[] = "/fs/root/rel-link",
                      moved[] = "/fs/root/dir/moved-link",
                      linked[] = "/fs/root/dir/linked",
                      abs_link[] = "/fs/root/abs-link",
                      outside[] = "/dev/shmem/vi-link-target";
    static char long_got[4096];
    struct stat st;
    char c;
    int fd;

    check(link_reads(rel, "dir/linked") && link_reads(abs_link, outside),
          "lstat and readlink report an ext4 symlink", strerror(errno));
    check(stat(rel, &st) == 0 && S_ISREG(st.st_mode) &&
              guest_holds(rel, "linked\n"),
          "stat and open follow an ext4 symlink", strerror(errno));
    errno = 0;
    check(readlink(linked, &c, 1) == -1 && errno == EINVAL,
          "readlink of an ext4 file is EINVAL", strerror(errno));
    check(guest_save(rel, "through") == 0 && link_reads(rel, "dir/linked") &&
              guest_holds(linked, "through\n"),
          "vi saves through an ext4 symlink", strerror(errno));

    errno = 0;
    check(readlink("/fs/root/rel-link/", &c, 1) == -1 && errno == ENOTDIR,
          "readlink of a link with a trailing slash follows it",
          strerror(errno));
    errno = 0;
    check(readlink("/fs/root/long-link", long_got, sizeof long_got) == -1 &&
              errno == ENAMETOOLONG,
          "readlink of a target beyond PATH_MAX is ENAMETOOLONG",
          strerror(errno));
    check(guest_save("/fs/root/new-link", "made") == 0 &&
              link_reads("/fs/root/new-link", "dir/made") &&
              guest_holds("/fs/root/new-link", "made\n"),
          "vi saves through a link to nothing yet", strerror(errno));
    (void) unlink("/fs/root/dir/made");

    (void) unlink(outside);
    errno = 0;
    check(guest_save(abs_link, "elsewhere") == -1 && errno == EXDEV &&
              stat(outside, &st) == -1 && errno == ENOENT,
          "vi leaves nothing behind a link that leads elsewhere",
          strerror(errno));
    fd = open(outside, O_WRONLY | O_CREAT | O_EXCL, 0600);
    check(fd >= 0 && write(fd, "keep", 4) == 4 && close(fd) == 0,
          "ext4 link fixture", strerror(errno));
    errno = 0;
    check(guest_save(abs_link, "elsewhere") == -1 && errno == EXDEV &&
              guest_holds(outside, "keep") && link_reads(abs_link, outside),
          "vi refuses a link that leads elsewhere than open does",
          strerror(errno));
    (void) unlink(outside);

    check(rename(rel, moved) == 0 && link_reads(moved, "dir/linked") &&
              rename(moved, rel) == 0,
          "rename moves an ext4 symlink itself", strerror(errno));
    check(unlink(abs_link) == 0 && lstat(abs_link, &st) == -1,
          "unlink removes an ext4 symlink", strerror(errno));
}

/* Keeps lkl-fsd in long requests until told to stop. */
static atomic_int load_stop;
static atomic_int load_syncs;
static atomic_int load_cycle;  /* requests the load has started */
static atomic_int load_active; /* its write and fsync are under way */

/* The marks are the load thread's own and are set around its calls, not in
 * lkl-fsd, so a probe is counted as busy where it overlapped a call in the
 * client, which is a bound on the overlap in the server and not a proof of it.
 *
 * A probe overlapped the load where it began inside a call of the load, or a
 * call of the load began before it ended. A probe that waits for lkl-fsd ends
 * after the call it waited for, so its end is not asked to be inside it.
 */
struct busy_span {
    int cycle, active;
};

static struct busy_span busy_begin(void)
{
    struct busy_span s;

    s.cycle = atomic_load(&load_cycle);
    s.active = atomic_load(&load_active);
    return s;
}

static int busy_inside(struct busy_span s)
{
    return s.active || atomic_load(&load_cycle) != s.cycle;
}

/* A refused request is repeated after a pause: repeats without one can keep
 * the request in flight off the processor.
 */
static void *ext4_load(void *arg)
{
    static char block[2048]; /* what one request carries */
    int fd = *(int *) arg;

    while (!atomic_load(&load_stop)) {
        ssize_t done;
        int synced;

        /* One span for each call that reaches lkl-fsd, so that a gap between
         * the calls is never counted as busy.
         */
        if (lseek(fd, 0, SEEK_SET) != 0) {
            sleep_ms(1);
            continue;
        }
        atomic_fetch_add(&load_cycle, 1);
        atomic_store(&load_active, 1);
        done = write(fd, block, sizeof block);
        atomic_store(&load_active, 0);
        if (done <= 0) {
            sleep_ms(1);
            continue;
        }
        atomic_fetch_add(&load_cycle, 1);
        atomic_store(&load_active, 1);
        synced = fsync(fd) == 0;
        atomic_store(&load_active, 0);
        if (synced)
            atomic_fetch_add(&load_syncs, 1);
        else
            sleep_ms(1);
    }
    return NULL;
}

static int left_behind(const char *path)
{
    DIR *dir = opendir(path);
    struct dirent *d;
    int n = 0;

    if (!dir)
        return -1;
    for (errno = 0; (d = readdir(dir)); errno = 0)
        n += !strncmp(d->d_name, ".vi-save-", 9);
    if (errno)
        n = -1;
    (void) closedir(dir);
    return n;
}

#define BUSY_ROUNDS 100
#define BUSY_START_MS 20000
#define BUSY_SAVES 5

/* While another client keeps lkl-fsd busy, the operations on names wait their
 * turn, and vi asks again for those that are refused.
 */
static void ext4_busy(void)
{
    static const char a[] = "/fs/root/busy-a", b[] = "/fs/root/busy-b",
                      doc[] = "/fs/root/busy-doc";
    char got[64], detail[96];
    int fd, load, held, before, refused = 0, other = 0, saved = 0, inside = 0;
    ssize_t n;
    struct stat st;
    pthread_t t;

    load = open("/fs/root/busy-load", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    fd = open(a, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0 && close(fd) != 0)
        fd = -1;
    check(load >= 0 && fd >= 0 && guest_save(doc, "calm") == 0,
          "ext4 busy fixtures", strerror(errno));
    held = open(a, O_RDONLY);
    if (load < 0 || held < 0) {
        test_fail("ext4 busy load", strerror(errno));
        goto out;
    }
    atomic_store(&load_stop, 0);
    atomic_store(&load_syncs, 0);
    if (pthread_create(&t, NULL, ext4_load, &load) != 0) {
        test_fail("ext4 busy", "pthread_create");
        goto out;
    }
    for (int ms = 0; !atomic_load(&load_syncs) && ms < BUSY_START_MS; ms++)
        sleep_ms(1);
    check(atomic_load(&load_syncs) > 0, "ext4 busy load runs", "no sync");
    before = atomic_load(&load_syncs);
    for (int i = 0; i < BUSY_ROUNDS; i++) {
        const char *from = i & 1 ? b : a, *to = i & 1 ? a : b;
        int results[5];
        struct busy_span s;

        s = busy_begin();
        results[0] = rename(from, to) == 0 ? 0 : errno;
        inside += busy_inside(s);
        s = busy_begin();
        results[1] = lstat("/fs/root/rel-link", &st) == 0 ? 0 : errno;
        inside += busy_inside(s);
        s = busy_begin();
        n = readlink("/fs/root/rel-link", got, sizeof got);
        results[2] = n > 0 ? 0 : n < 0 ? errno : EIO;
        inside += busy_inside(s);
        s = busy_begin();
        results[3] = fstat(held, &st) == 0 ? 0 : errno;
        inside += busy_inside(s);
        s = busy_begin();
        n = unlink("/fs/root/busy-none");
        results[4] = n == 0 ? EEXIST : errno == ENOENT ? 0 : errno;
        inside += busy_inside(s);
        for (int k = 0; k < 5; k++) {
            refused += results[k] == EAGAIN;
            other += results[k] != 0 && results[k] != EAGAIN;
        }
    }
    for (int i = 0; i < BUSY_SAVES; i++)
        saved += guest_save(doc, "under load") == 0;
    check(atomic_load(&load_syncs) > before + 1,
          "ext4 busy load runs through the probes and saves", "it stopped syncing");
    atomic_store(&load_stop, 1);
    (void) pthread_join(t, NULL);
    snprintf(detail, sizeof detail, "%d of %d probes", inside, BUSY_ROUNDS * 5);
    check(inside > 0, "ext4 busy probes overlapped a request of the load",
          detail);
    snprintf(detail, sizeof detail, "%d refused, %d other errors, %d syncs",
             refused, other, atomic_load(&load_syncs));
    check(!refused && !other,
          "a busy lkl-fsd refuses no operation on a name", detail);
    snprintf(detail, sizeof detail, "%d of %d saves, %d left behind", saved,
             BUSY_SAVES, left_behind("/fs/root"));
    check(saved == BUSY_SAVES && left_behind("/fs/root") == 0 &&
              guest_holds(doc, "under load\n"),
          "vi saves while lkl-fsd is busy", detail);
out:
    if (load >= 0)
        (void) close(load);
    if (held >= 0)
        (void) close(held);
    (void) unlink(a);
    (void) unlink(b);
    (void) unlink(doc);
    (void) unlink("/fs/root/busy-load");
}

static atomic_int fifo_done;

struct fifo_try {
    int found, fd, err, write_err;
};

static void *fifo_open(void *arg)
{
    struct fifo_try *t = arg;
    struct stat st;

    /* The lookup too can open the file, so it is waited for here as well. */
    t->found = lstat("/fs/root/fifo", &st) == 0 && S_ISFIFO(st.st_mode);
    if (t->found) {
        t->fd = open("/fs/root/fifo", O_RDONLY);
        t->err = t->fd < 0 ? errno : 0;
        t->write_err = open("/fs/root/fifo", O_WRONLY) == -1 ? errno : 0;
    }
    atomic_store(&fifo_done, 1);
    return NULL;
}

/* lkl-fsd serves one request at a time, so no open there may wait for another
 * client, and it carries no data through a FIFO: an open of one is refused at
 * once. The image has the FIFO "fifo", which nobody opens to write.
 */
static void ext4_fifo(void)
{
    static struct fifo_try tried = {0, -1, 0, 0};
    struct stat st;
    pthread_t t;

    if (pthread_create(&t, NULL, fifo_open, &tried) != 0) {
        test_fail("ext4 FIFO", "pthread_create");
        return;
    }
    for (int ms = 0; !atomic_load(&fifo_done) && ms < BUSY_START_MS; ms++)
        sleep_ms(1);
    if (!atomic_load(&fifo_done)) {
        /* Nothing else on the volume would be answered. */
        test_fail("lkl-fsd refuses an ext4 FIFO and serves on",
                  "the open waits");
        (void) pthread_detach(t);
        return;
    }
    (void) pthread_join(t, NULL);
    if (!tried.found) {
        test_skip("ext4 FIFO", "none in the image");
        return;
    }
    check(tried.fd == -1 && tried.err == ENOTSUP &&
              tried.write_err == ENOTSUP &&
              stat("/fs/root/fifo", &st) == 0 && S_ISFIFO(st.st_mode),
          "lkl-fsd refuses an ext4 FIFO and serves on", strerror(tried.err));
    if (tried.fd >= 0)
        (void) close(tried.fd);
    errno = 0;
    check(open("/fs/root/fifo/", O_RDONLY) == -1 && errno == ENOTDIR &&
              open("/fs/root/fifo/", O_WRONLY) == -1 && errno == ENOTDIR,
          "an ext4 FIFO named as a directory is ENOTDIR", strerror(errno));
}

void test_vi_save_ext4(void)
{
    struct stat st;

    if (stat("/fs/root/dir", &st) != 0 || !S_ISDIR(st.st_mode)) {
        test_skip("vi save on ext4", "no LKL ext4 mount");
        return;
    }
    ext4_owner();
    other_group("/fs/root/vi-group", "ext4");
    ext4_links();
    ext4_busy();
    ext4_fifo();
}
