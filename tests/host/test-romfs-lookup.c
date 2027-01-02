/* romfs path lookup over a made-up block device.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The names are compared in the block cache, so a lookup takes each directory
 * block once, however many entries it has, and gives every block back.
 */
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "bio.h"

_Static_assert(offsetof(struct buf, data) % _Alignof(struct romfs_dinode) == 0,
               "inodes are read in place from a cached block");

enum { SUPER = 1, INODES = 2, INDEX = 3, DIR0 = 8, DIR2, DIR7, NBLOCKS = 16 };

static struct buf disk[NBLOCKS];
static unsigned reads[NBLOCKS];
static uint64_t bad_block;
static int fails;

#define CHECK(c)                                          \
    do {                                                  \
        if (!(c)) {                                       \
            printf("FAIL line %d: %s\n", __LINE__, #c);   \
            fails++;                                      \
        }                                                 \
    } while (0)

struct buf *bread(uint64_t blockno)
{
    if (blockno >= NBLOCKS || blockno == bad_block)
        return NULL;
    reads[blockno]++;
    disk[blockno].refcnt++;
    return &disk[blockno];
}

void brelse(struct buf *b)
{
    b->refcnt--;
}

static struct romfs_dinode *inode(uint32_t inum)
{
    return (struct romfs_dinode *) (void *) disk[INODES].data + inum;
}

static void put(int blk, int slot, uint32_t inum, const char *name)
{
    struct romfs_dirent *de =
        (struct romfs_dirent *) (void *) disk[blk].data + slot;

    de->inum = inum;
    memcpy(de->name, name, strnlen(name, sizeof de->name));
}

/* The inode number of path, or 0. */
static uint32_t look(const char *path)
{
    uint32_t inum = 0;
    int err;

    memset(reads, 0, sizeof reads);
    err = romfs_namei(path, NULL, NULL, &inum);
    CHECK(err == 0 || (err == ENOENT && inum == 0));
    for (int i = 0; i < NBLOCKS; i++)
        CHECK(disk[i].refcnt == 0);
    return inum;
}

int main(void)
{
    struct romfs_super *sb = (struct romfs_super *) (void *) disk[SUPER].data;
    struct romfs_dinode *root;
    char name[ROMFS_NAMESIZ + 1];

    sb->magic = ROMFS_MAGIC;
    sb->version = ROMFS_VERSION;
    sb->size = NBLOCKS;
    sb->ninodes = ROMFS_IPB;
    sb->inodestart = INODES;
    CHECK(romfs_init() == 0);

    /* Blocks 0 and 2 of the root directory, a hole between them, more holes,
     * and block 7, the first one behind the index block.
     */
    root = inode(ROMFS_ROOTINO);
    root->type = ROMFS_T_DIR;
    root->size = 8 * ROMFS_BSIZE;
    root->addrs[0] = DIR0;
    root->addrs[2] = DIR2;
    root->addrs[ROMFS_SINGLE_IDX] = INDEX;
    ((uint64_t *) (void *) disk[INDEX].data)[0] = DIR7;

    put(DIR0, 0, 2, "first");
    put(DIR0, 1, 0, "removed");
    for (int i = 2; i < (int) ROMFS_DPB - 1; i++) {
        snprintf(name, sizeof name, "fill%d", i);
        put(DIR0, i, 3, name);
    }
    put(DIR0, ROMFS_DPB - 1, 4, "last");
    put(DIR2, 0, 5, "third-block");
    put(DIR2, 1, 6, "twice");
    put(DIR2, 2, 7, "twice");
    memset(name, 'n', sizeof name);
    name[ROMFS_NAMESIZ] = '\0';
    put(DIR2, 3, 8, name); /* no NUL on the disk */
    put(DIR7, ROMFS_DPB - 1, 9, "indirect");

    CHECK(look("/") == ROMFS_ROOTINO);
    CHECK(look("/first") == 2);
    CHECK(look("/last") == 4);
    CHECK(reads[DIR0] == 1); /* not once an entry */
    CHECK(look("/third-block") == 5);
    CHECK(reads[DIR0] == 1 && reads[DIR2] == 1 && reads[DIR7] == 0);
    CHECK(look("/twice") == 6);
    CHECK(look("/indirect") == 9);
    CHECK(reads[DIR7] == 1);

    CHECK(look("/removed") == 0);
    CHECK(look("/firs") == 0);
    CHECK(look("/first2") == 0);
    CHECK(look(name) == 0);
    name[ROMFS_NAMESIZ - 1] = '\0';
    CHECK(look(name) == 0);

    /* Below the root, and through something that is not a directory. */
    inode(5)->type = ROMFS_T_DIR;
    inode(5)->size = sizeof(struct romfs_dirent);
    inode(5)->addrs[0] = DIR0;
    inode(2)->type = ROMFS_T_FILE;
    CHECK(look("/third-block/first") == 2);
    CHECK(look("/third-block/last") == 0); /* past the directory's size */
    CHECK(look("/first/first") == 0);

    /* An entry counts only if the size covers all of it. */
    root->size = ROMFS_BSIZE - 1;
    CHECK(look("/last") == 0);
    CHECK(look("/fill14") == 3);
    root->size = ROMFS_BSIZE;
    CHECK(look("/last") == 4);

    /* A corrupt size ends at the format's limit; a bad block ends the walk. */
    root->size = UINT64_MAX;
    CHECK(look("/absent") == 0);
    CHECK(look("/indirect") == 9);
    bad_block = DIR2;
    CHECK(look("/first") == 2);
    CHECK(look("/third-block") == 0);
    CHECK(look("/indirect") == 0);

    if (!fails)
        printf("romfs lookup: ok\n");
    return fails != 0;
}
