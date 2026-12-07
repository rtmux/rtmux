/*
 * How vi writes a file, run on the host's filesystem with any one step made to
 * fail: the old file must survive with its mode, and nothing may be left over.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum step {
    STEP_NONE,
    STEP_WRITE,
    STEP_SYNC,
    STEP_CLOSE,
    STEP_RENAME,
    STEP_DIRSYNC,
};

static enum step failing;
static int dirsync_errno = EIO;
static char calls[64];
static int storm;          /* every call is refused twice before it runs */
static unsigned refusals;
static int rename_busy;    /* rename is refused for good */
static int unlink_fails;

static void called(char c)
{
    size_t n = strlen(calls);

    assert(n + 1 < sizeof calls);
    calls[n] = c;
    calls[n + 1] = '\0';
}

static int refused(void)
{
    static unsigned tick;

    if (!storm || ++tick % 3 == 0)
        return 0;
    refusals++;
    errno = EAGAIN;
    return 1;
}

static ssize_t t_write(int fd, const void *p, size_t n)
{
    if (refused())
        return -1;
    if (failing == STEP_WRITE) {
        errno = ENOSPC;
        return -1;
    }
    called('W');
    return write(fd, p, n);
}

static int t_fsync(int fd)
{
    struct stat st;
    int dir;

    if (refused())
        return -1;
    assert(fstat(fd, &st) == 0);
    dir = S_ISDIR(st.st_mode);
    called(dir ? 'D' : 'S');
    if (failing == (dir ? STEP_DIRSYNC : STEP_SYNC)) {
        errno = dir ? dirsync_errno : EIO;
        return -1;
    }
    return fsync(fd);
}

static int t_close(int fd)
{
    struct stat st;
    int file = fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    int ret = close(fd);

    if (file)
        called('C');
    if (file && failing == STEP_CLOSE) {
        errno = EIO;
        return -1;
    }
    return ret;
}

static int t_rename(const char *old, const char *new)
{
    if (rename_busy) {
        errno = EAGAIN;
        return -1;
    }
    if (refused())
        return -1;
    called('R');
    if (failing == STEP_RENAME) {
        errno = EIO;
        return -1;
    }
    return rename(old, new);
}

static int t_stat(const char *path, struct stat *st)
{
    return refused() ? -1 : stat(path, st);
}

static int t_lstat(const char *path, struct stat *st)
{
    return refused() ? -1 : lstat(path, st);
}

static int t_fstat(int fd, struct stat *st)
{
    return refused() ? -1 : fstat(fd, st);
}

static ssize_t t_readlink(const char *path, char *buf, size_t n)
{
    return refused() ? -1 : readlink(path, buf, n);
}

static int t_access(const char *path, int mode)
{
    return refused() ? -1 : access(path, mode);
}

static int t_unlink(const char *path)
{
    if (unlink_fails) {
        errno = EIO;
        return -1;
    }
    return refused() ? -1 : unlink(path);
}

/* The umask is not left lifted while a refused open waits to be repeated. */
static int t_nanosleep(const struct timespec *t, struct timespec *rem)
{
    mode_t mask = umask(0);

    (void) umask(mask);
    assert(mask == 077);
    return nanosleep(t, rem);
}

static int t_open(const char *path, int flags, mode_t mode)
{
    return refused() ? -1 : open(path, flags, mode);
}

static int t_open_old(const char *path, int flags)
{
    return refused() ? -1 : open(path, flags);
}

#define OPEN_PICK(a, b, c, name, ...) name
#define write t_write
#define nanosleep t_nanosleep
#define fsync t_fsync
#define close t_close
#define rename t_rename
#define stat(path, st) t_stat(path, st)
#define lstat t_lstat
#define fstat t_fstat
#define readlink t_readlink
#define access t_access
#define unlink t_unlink
#define open(...) OPEN_PICK(__VA_ARGS__, t_open, t_open_old, )(__VA_ARGS__)
#include "../../userland/utils/vi-save.c"
#undef write
#undef nanosleep
#undef fsync
#undef close
#undef rename
#undef stat
#undef lstat
#undef fstat
#undef readlink
#undef access
#undef unlink
#undef open

static const char *const new_text[] = {"new first line", "", "new last line"};
#define NEW_BYTES "new first line\n\nnew last line\n"
#define OLD_BYTES "old contents\n"

static void line_at(const void *arg,
                    size_t index,
                    const char **data,
                    size_t *len)
{
    const char *const *lines = arg;

    *data = lines[index];
    *len = strlen(lines[index]);
}

static int save(const char *path, const char **what)
{
    calls[0] = '\0';
    return vi_save_file(path, 3, line_at, new_text, what);
}

static void put(const char *path, const char *bytes, mode_t mode)
{
    FILE *fp = fopen(path, "w");

    assert(fp && fputs(bytes, fp) >= 0 && fclose(fp) == 0);
    assert(chmod(path, mode) == 0);
}

static void expect(const char *path, const char *bytes, mode_t mode)
{
    char got[128];
    struct stat st;
    FILE *fp = fopen(path, "r");
    size_t n;

    assert(fp);
    n = fread(got, 1, sizeof got - 1, fp);
    got[n] = '\0';
    assert(fclose(fp) == 0);
    assert(!strcmp(got, bytes));
    assert(stat(path, &st) == 0 && (st.st_mode & 07777) == mode);
}

/* Entries of the current directory, "." and ".." aside. */
static int entries(void)
{
    DIR *dir = opendir(".");
    struct dirent *d;
    int n = 0;

    assert(dir);
    while ((d = readdir(dir)))
        n += strcmp(d->d_name, ".") && strcmp(d->d_name, "..");
    assert(closedir(dir) == 0);
    return n;
}

int main(void)
{
    static const struct {
        enum step step;
        const char *what;
    } failures[] = {
        {STEP_WRITE, "flush"},
        {STEP_SYNC, "sync"},
        {STEP_CLOSE, "close"},
        {STEP_RENAME, "rename"},
    };
    char tmpl[] = "/tmp/rtmux-vi-save.XXXXXX";
    const char *what;
    struct stat st;

    assert(mkdtemp(tmpl) && chdir(tmpl) == 0);
    (void) umask(077);

    put("file", OLD_BYTES, 0640);
    for (size_t i = 0; i < sizeof failures / sizeof failures[0]; i++) {
        failing = failures[i].step;
        errno = 0;
        assert(save("file", &what) == -1 && errno != 0);
        assert(!strcmp(what, failures[i].what));
        expect("file", OLD_BYTES, 0640);
        assert(entries() == 1);
        assert(!strchr(calls, 'D'));
    }

    /* A new file that fails to save does not appear at all. */
    failing = STEP_WRITE;
    assert(save("absent", &what) == -1);
    assert(entries() == 1);

    /* Success: flush, file sync, close, rename, directory sync, and the mode
     * is kept whatever the umask.
     */
    failing = STEP_NONE;
    put("file", OLD_BYTES, 0664);
    assert(save("./file", &what) == 0);
    assert(!strcmp(calls, "WSCRD"));
    expect("file", NEW_BYTES, 0664);
    assert(umask(077) == 077);
    assert(entries() == 1);

    /* Text beyond one buffer is written as it comes, and arrives whole. */
    {
        static char big[3000], got[3002];
        const char *lines[] = {big};
        FILE *fp;

        memset(big, 'x', sizeof big - 1);
        failing = STEP_WRITE;
        assert(vi_save_file("created-big", 1, line_at, lines, &what) == -1 &&
               errno == ENOSPC && !strcmp(what, "write"));
        failing = STEP_NONE;
        assert(vi_save_file("created-big", 1, line_at, lines, &what) == 0);
        assert((fp = fopen("created-big", "r")));
        assert(fread(got, 1, sizeof got, fp) == sizeof big);
        assert(!memcmp(got, big, sizeof big - 1) && got[sizeof big - 1] == '\n');
        assert(fclose(fp) == 0 && unlink("created-big") == 0);
    }

    /* A busy server is asked again at every step; one that stays busy fails
     * the save and leaves nothing behind.
     */
    storm = 1;
    put("file", OLD_BYTES, 0664);
    assert(save("file", &what) == 0 && refusals > 10);
    expect("file", NEW_BYTES, 0664);
    put("file", OLD_BYTES, 0664);
    failing = STEP_RENAME;
    assert(save("file", &what) == -1 && errno == EIO);
    failing = STEP_NONE;
    rename_busy = 1;
    assert(save("file", &what) == -1 && errno == EAGAIN &&
           !strcmp(what, "rename"));
    rename_busy = storm = 0;
    expect("file", OLD_BYTES, 0664);
    assert(entries() == 1);

    /* Where the replacement has another group, group and others keep only what
     * both had.
     */
    {
        static const mode_t cases[][2] = {
            {0660, 0600}, {0640, 0600}, {0664, 0644},
            {0604, 0600}, {0775, 0755}, {02770, 0700},
        };
        gid_t groups[64];
        int n = getgroups(64, groups);
        gid_t other = getegid();

        for (int i = 0; i < n; i++)
            if (groups[i] != getegid())
                other = groups[i];
        if (geteuid() == 0)
            other = getegid() + 1;
        if (other == getegid())
            puts("vi-save: no second group, group hand-over not run");
        for (size_t i = 0; other != getegid() &&
                           i < sizeof cases / sizeof cases[0];
             i++) {
            put("shared", OLD_BYTES, 0600);
            assert(chown("shared", (uid_t) -1, other) == 0 &&
                   chmod("shared", cases[i][0]) == 0);
            assert(save("shared", &what) == 0);
            expect("shared", NEW_BYTES, cases[i][1]);
            assert(unlink("shared") == 0);
        }
    }

    /* A directory that hands its group to new files hands it to the
     * replacement, which then keeps the group bits.
     */
    {
        gid_t groups[64];
        int n = getgroups(64, groups);

        for (int i = 0; i < n; i++) {
            if (groups[i] == getegid())
                continue;
            assert(mkdir("handed", 0700) == 0 &&
                   chown("handed", (uid_t) -1, groups[i]) == 0 &&
                   chmod("handed", 02700) == 0);
            put("handed/file", OLD_BYTES, 0640);
            assert(save("handed/file", &what) == 0);
            expect("handed/file", NEW_BYTES, 0640);
            assert(unlink("handed/file") == 0);

            /* A file with the caller's own group there: the replacement gets
             * the directory's, so it is made again with less. Where the first
             * one cannot be removed, the save fails.
             */
            put("handed/mine", OLD_BYTES, 0600);
            assert(chown("handed/mine", (uid_t) -1, getegid()) == 0 &&
                   chmod("handed/mine", 0660) == 0);
            unlink_fails = 1;
            errno = 0;
            assert(save("handed/mine", &what) == -1 && errno == EIO &&
                   !strcmp(what, "open"));
            unlink_fails = 0;
            expect("handed/mine", OLD_BYTES, 0660);
            {
                char left[64];

                (void) snprintf(left, sizeof left, "handed/.vi-save-%ld-0",
                                (long) getpid());
                assert(unlink(left) == 0);
            }
            assert(save("handed/mine", &what) == 0);
            expect("handed/mine", NEW_BYTES, 0600);
            assert(unlink("handed/mine") == 0 && rmdir("handed") == 0);
            break;
        }
    }

    /* A new file takes the umask. */
    assert(save("created", &what) == 0);
    expect("created", NEW_BYTES, 0600);

    /* A directory that cannot be synced is accepted; a failed sync of one is
     * reported, with the file already replaced.
     */
    failing = STEP_DIRSYNC;
    dirsync_errno = EINVAL;
    put("file", OLD_BYTES, 0644);
    assert(save("file", &what) == 0);
    dirsync_errno = EIO;
    put("file", OLD_BYTES, 0644);
    assert(save("file", &what) == -1 && errno == EIO &&
           !strcmp(what, "directory sync"));
    expect("file", NEW_BYTES, 0644);
    failing = STEP_NONE;

    /* A symbolic link stays a link, and the file it names is replaced. */
    assert(mkdir("sub", 0700) == 0);
    put("sub/target", OLD_BYTES, 0644);
    assert(symlink("target", "sub/near") == 0);
    assert(symlink("sub/near", "far") == 0);
    assert(save("far", &what) == 0);
    expect("sub/target", NEW_BYTES, 0644);
    assert(lstat("far", &st) == 0 && S_ISLNK(st.st_mode));
    assert(lstat("sub/near", &st) == 0 && S_ISLNK(st.st_mode));
    assert(symlink("loop", "loop") == 0);
    assert(save("loop", &what) == -1 && errno == ELOOP);

    /* Neither a directory nor a file the caller may not write is replaced. */
    assert(save("sub", &what) == -1 && errno == EISDIR);
    if (geteuid() != 0) {
        put("sealed", OLD_BYTES, 0444);
        assert(save("sealed", &what) == -1 && errno == EACCES);
        expect("sealed", OLD_BYTES, 0444);
        assert(unlink("sealed") == 0);
    }

    /* Text is read whole lines or chunks at a time, and a file with a NUL byte
     * is refused instead of being cut at it.
     */
    {
        char chunk[4];
        FILE *fp;

        put("text", "ab\ncdefg", 0600);
        assert((fp = fopen("text", "r")));
        assert(vi_read_chunk(fp, chunk, sizeof chunk) == 3);
        assert(!memcmp(chunk, "ab\n", 3));
        assert(vi_read_chunk(fp, chunk, sizeof chunk) == 4);
        assert(vi_read_chunk(fp, chunk, sizeof chunk) == 1 && chunk[0] == 'g');
        assert(vi_read_chunk(fp, chunk, sizeof chunk) == 0 && !ferror(fp));
        assert(fclose(fp) == 0);
        assert((fp = fopen("text", "w")) && fwrite("ab\0cd\n", 1, 6, fp) == 6);
        assert(fclose(fp) == 0 && (fp = fopen("text", "r")));
        errno = 0;
        assert(vi_read_chunk(fp, chunk, sizeof chunk) == -1 && errno == EILSEQ);
        assert(fclose(fp) == 0 && unlink("text") == 0);
    }

    assert(unlink("loop") == 0 && unlink("far") == 0 &&
           unlink("sub/near") == 0 && unlink("sub/target") == 0 &&
           rmdir("sub") == 0 && unlink("file") == 0 && unlink("created") == 0);
    assert(entries() == 0);
    assert(chdir("/") == 0 && rmdir(tmpl) == 0);
    puts("vi-save: ok");
    return 0;
}
