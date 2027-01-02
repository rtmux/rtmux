/* SPDX-License-Identifier: Apache-2.0 */

/* The requests romfs makes of its block driver for one 4 KiB block: a single
 * one when the driver returns it all, and after a short read the rest from a
 * sector boundary on.
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "bio.h"

#define MAX_REQUESTS 16

static ssize_t script[MAX_REQUESTS]; /* most bytes each request returns */
static struct {
    size_t nbytes;
    off_t offset;
} seen[MAX_REQUESTS];
static unsigned nseen;

static uint8_t disk_byte(off_t offset)
{
    return (uint8_t) (offset * 7 + offset / 251);
}

/* The driver: returns what script says, 0 and -1 included. */
ssize_t pread(int fd, void *buf, size_t nbytes, off_t offset)
{
    ssize_t n;

    (void) fd;
    assert(nseen < MAX_REQUESTS);
    n = script[nseen];
    seen[nseen].nbytes = nbytes;
    seen[nseen++].offset = offset;
    if (n > (ssize_t) nbytes)
        n = (ssize_t) nbytes;
    for (ssize_t i = 0; i < n; i++)
        ((uint8_t *) buf)[i] = disk_byte(offset + i);
    return n;
}

/* Read block blockno with the driver returning a, b and c bytes at most. */
static struct buf *read_block(uint64_t blockno, ssize_t a, ssize_t b, ssize_t c)
{
    nseen = 0;
    script[0] = a;
    script[1] = b;
    script[2] = c;
    return bread(blockno);
}

static void check_request(unsigned i, size_t nbytes, off_t offset)
{
    assert(i < nseen);
    assert(seen[i].nbytes == nbytes && seen[i].offset == offset);
}

static void check_data(struct buf *b, uint64_t blockno)
{
    assert(b);
    for (size_t i = 0; i < ROMFS_BSIZE; i++)
        assert(b->data[i] == disk_byte((off_t) (blockno * ROMFS_BSIZE + i)));
    brelse(b);
}

int main(void)
{
    const off_t block = ROMFS_BSIZE;

    assert(bio_init("/dev/null") == 0);

    check_data(read_block(3, ROMFS_BSIZE, 0, 0), 3);
    assert(nseen == 1);
    check_request(0, ROMFS_BSIZE, 3 * block);

    /* Cached: no request at all. */
    check_data(read_block(3, 0, 0, 0), 3);
    assert(nseen == 0);

    /* Short by whole sectors, twice. */
    check_data(read_block(4, 1536, 512, ROMFS_BSIZE), 4);
    assert(nseen == 3);
    check_request(1, 2560, 4 * block + 1536);
    check_request(2, 2048, 4 * block + 2048);

    /* Short within a sector: that sector is read again. */
    check_data(read_block(5, 700, ROMFS_BSIZE, 0), 5);
    assert(nseen == 2);
    check_request(1, 3584, 5 * block + 512);

    /* No whole sector, the end of the device and an error fail the read, and
     * leave nothing in the cache.
     */
    assert(!read_block(6, 100, ROMFS_BSIZE, 0));
    assert(nseen == 1);
    assert(!read_block(6, 2048, 0, 0));
    assert(nseen == 2);
    assert(!read_block(6, -1, 0, 0));
    assert(nseen == 1);
    check_data(read_block(6, ROMFS_BSIZE, 0, 0), 6);

    puts("romfs block reads: PASS");
    return 0;
}
