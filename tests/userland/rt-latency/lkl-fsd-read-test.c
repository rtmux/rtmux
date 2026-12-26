/*
 * lkl-fsd-read-test - read-path check against a host-authored ext4.
 *
 * Runs inside the lkl-fsd-tricky scenario after lkl-fsd mounts an ext4 that
 * host e2fsprogs populated (scripts/lkl/author-tricky-ext4.sh), the reverse of
 * the --differential write-path oracle. It confirms lkl-fsd exposes the on-disk
 * shapes the host image carries: a hardlink (shared inode, link count 2), a
 * sparse file (logical size >> allocated blocks), a directory with many
 * entries, and byte-exact content. The directory, more than one getdents64 fill
 * of lkl-fsd's 4 KiB buffer, also checks rewinddir: after part of a listing and
 * after its end, the stream lists every entry again, and a directory descriptor
 * refuses any seek but a rewind or a position query. Prints one PASS/FAIL line
 * and exits non-zero on any failure so the init chain gates on it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ROOT "/fs/root"
#define SPARSE_SIZE 1048576
#define BIGDIR_ENTRIES 200

static int fails;

static void check(int ok, const char *name)
{
    if (ok) {
        printf("  ok   %s\n", name);
    } else {
        printf("  FAIL %s (errno=%d)\n", name, errno);
        fails++;
    }
}

/* Reads up to limit entries of dir (all with a negative limit) and marks each
 * fN in seen[N]; the count of other names, "." and ".." aside, goes to *other,
 * and one more for a readdir that failed rather than reached the end.
 *
 * Returns the entries read, "." and ".." aside.
 */
static int list_bigdir(DIR *dir, int limit, bool seen[BIGDIR_ENTRIES + 1],
                       int *other)
{
    struct dirent *de;
    int count = 0;

    while (limit < 0 || count < limit) {
        char *end;
        long i;

        errno = 0;
        if ((de = readdir(dir)) == NULL) {
            if (errno != 0)
                (*other)++;
            break;
        }
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        count++;
        /* fN exactly: no sign, space or leading zero for strtol to pass. */
        i = 0;
        if (de->d_name[0] == 'f' && de->d_name[1] >= '1' &&
            de->d_name[1] <= '9')
            i = strtol(de->d_name + 1, &end, 10);
        if (i >= 1 && i <= BIGDIR_ENTRIES && *end == '\0' && !seen[i])
            seen[i] = true;
        else
            (*other)++;
    }
    return count;
}

/* After a rewinddir, dir lists f1..f200 once each and nothing else. */
static void check_full_listing(DIR *dir, const char *name)
{
    bool seen[BIGDIR_ENTRIES + 1] = {false};
    int other = 0;
    int count = list_bigdir(dir, -1, seen, &other);

    /* A repeated or unknown name counts in other, so 200 with no other is
     * f1..f200 once each.
     */
    if (count != BIGDIR_ENTRIES || other != 0)
        printf("  note %s: %d entries, %d others\n", name, count, other);
    check(count == BIGDIR_ENTRIES && other == 0, name);
}

int main(void)
{
    struct stat orig, hlink, sparse;
    char buf[32];
    ssize_t n;
    int fd;
    DIR *dir;

    /* Hardlink: orig.txt and hardlink.txt are one inode with link count 2. */
    if (stat(ROOT "/orig.txt", &orig) == 0 &&
        stat(ROOT "/hardlink.txt", &hlink) == 0) {
        check(orig.st_nlink == 2, "orig.txt link count is 2");
        check(hlink.st_nlink == 2, "hardlink.txt link count is 2");
        check(orig.st_ino == hlink.st_ino && orig.st_dev == hlink.st_dev,
              "hardlink shares orig.txt inode");
    } else {
        check(0, "stat orig.txt/hardlink.txt");
    }

    /* Content read back byte-exact through lkl-fsd. */
    fd = open(ROOT "/orig.txt", O_RDONLY);
    n = fd >= 0 ? read(fd, buf, sizeof(buf)) : -1;
    if (fd >= 0)
        close(fd);
    check(n == 9 && memcmp(buf, "original\n", 9) == 0, "orig.txt content");

    /* Sparse: 1 MiB logical, but only a few blocks actually allocated. */
    if (stat(ROOT "/sparse.bin", &sparse) == 0) {
        check(sparse.st_size == SPARSE_SIZE, "sparse.bin logical size 1 MiB");
        check((off_t) sparse.st_blocks * 512 < sparse.st_size / 2,
              "sparse.bin is under-allocated on disk");
    } else {
        check(0, "stat sparse.bin");
    }

    /* Large directory: every entry Linux wrote is enumerable, and rewinddir
     * after 50 entries and after the end of the listing starts it again.
     */
    dir = opendir(ROOT "/bigdir");
    if (dir) {
        bool seen[BIGDIR_ENTRIES + 1] = {false};
        int other = 0;

        check_full_listing(dir, "bigdir enumerates all 200 entries");
        rewinddir(dir);
        check(list_bigdir(dir, 50, seen, &other) == 50,
              "bigdir reads 50 entries before a rewind");
        rewinddir(dir);
        check_full_listing(dir, "rewinddir mid-listing lists all 200 again");
        rewinddir(dir);
        check_full_listing(dir, "rewinddir after the end lists all 200 again");
        closedir(dir);
    } else {
        check(0, "opendir bigdir for rewinddir");
    }

    /* A directory descriptor takes a rewind and a position query and nothing
     * else: its entries have no byte offsets to seek to.
     */
    fd = open(ROOT "/bigdir", O_RDONLY);
    if (fd >= 0) {
        off_t r;

        r = lseek(fd, 0, SEEK_SET);
        check(r == 0, "lseek of a directory to 0 is a rewind");
        r = lseek(fd, 0, SEEK_CUR);
        check(r == 0, "lseek of a directory by 0 from SEEK_CUR answers 0");
        r = lseek(fd, 1, SEEK_SET);
        check(r == -1 && errno == EINVAL, "lseek of a directory to 1 is EINVAL");
        r = lseek(fd, 0, SEEK_END);
        check(r == -1 && errno == EINVAL,
              "lseek of a directory with SEEK_END is EINVAL");
        close(fd);
    } else {
        check(0, "open bigdir");
    }

    if (fails == 0) {
        printf("lkl-fsd-read-test: PASS\n");
        return 0;
    }
    printf("lkl-fsd-read-test: FAIL (%d checks)\n", fails);
    return 1;
}
