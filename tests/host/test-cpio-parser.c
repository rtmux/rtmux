/*
 * Host-side malformed CPIO parser tests.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/cpio.h>
#include "cpio-index.h"

struct newc_hdr {
    char magic[6];
    char ino[8];
    char mode[8];
    char uid[8];
    char gid[8];
    char nlink[8];
    char mtime[8];
    char filesize[8];
    char devmajor[8];
    char devminor[8];
    char rdevmajor[8];
    char rdevminor[8];
    char namesize[8];
    char check[8];
} __attribute__((packed));

static void put_hex8(char out[8], uint32_t value)
{
    static const char hex[] = "0123456789abcdef";

    for (int i = 7; i >= 0; i--) {
        out[i] = hex[value & 0xf];
        value >>= 4;
    }
}

static size_t align4(size_t off)
{
    return (off + 3u) & ~(size_t) 3u;
}

static size_t put_entry(uint8_t *buf,
                        size_t off,
                        const char *name,
                        uint32_t namesize,
                        const void *data,
                        uint32_t filesize)
{
    struct newc_hdr *h = (struct newc_hdr *) (void *) (buf + off);

    memset(h, '0', sizeof(*h));
    memcpy(h->magic, CPIO_NEWC_MAGIC, 6);
    put_hex8(h->mode, 0100644);
    put_hex8(h->uid, 1000);
    put_hex8(h->gid, 4242);
    put_hex8(h->filesize, filesize);
    put_hex8(h->namesize, namesize);
    off += sizeof(*h);
    memcpy(buf + off, name, namesize);
    off = align4(off + namesize);
    if (data && filesize != 0)
        memcpy(buf + off, data, filesize);
    return align4(off + filesize);
}

static void count_cb(const cpio_file_info_t *info, void *arg)
{
    int *count = arg;

    assert(!strcmp(info->filename, "file"));
    assert(info->filesize == 3);
    assert(memcmp(info->data, "abc", 3) == 0);
    (*count)++;
}

static void same_lookup(const struct cpio_index *ix,
                        const uint8_t *buf,
                        size_t size,
                        const char *name)
{
    cpio_file_info_t scan, found;
    int hit = cpio_find_file(buf, size, name, &scan);

    assert(cpio_index_find(ix, name, &found) == hit);
    if (hit)
        assert(!strcmp(found.filename, scan.filename) &&
               found.data == scan.data && found.filesize == scan.filesize &&
               found.mode == scan.mode && found.uid == scan.uid &&
               found.gid == scan.gid);
}

/* The index finds what a scan finds: every name, in any spelling, the first of
 * two entries of one name, and nothing past an entry that cannot be parsed.
 */
static void test_index(void)
{
    static const char *const names[] = {
        ".",      "./etc",  "./etc/passwd", "/etc/rc",  "bin",
        "bin/sh", "./bin/", "etc/passwd",   ".//twice", "twice",
    };
    static const char *const absent[] = {
        "", "/", "etc/passw", "etc/passwd2", "a", "zzz", "bin/sh/",
    };
    enum { NAMES = sizeof names / sizeof names[0] };
    uint8_t buf[4096] = {0};
    struct cpio_index ix, none;
    size_t off = 0, end, starts[NAMES + 1];
    char spelled[64];

    for (size_t i = 0; i < NAMES; i++) {
        char data = (char) ('a' + i);

        starts[i] = off;
        off = put_entry(buf, off, names[i], (uint32_t) strlen(names[i]) + 1,
                        &data, 1);
    }
    starts[NAMES] = off;
    end = put_entry(buf, off, "TRAILER!!!", sizeof("TRAILER!!!"), NULL, 0);

    /* Whole, then cut short inside the name of each entry in turn. */
    for (size_t cut = 0; cut <= NAMES; cut++) {
        size_t size = cut == NAMES ? end : starts[cut] + CPIO_NEWC_HEADER_LEN + 1;

        assert(cpio_index_init(&ix, buf, size));
        assert(ix.count == cut);
        none = ix;
        none.entries = NULL; /* no memory for the table */
        for (size_t i = 0; i < NAMES; i++) {
            same_lookup(&ix, buf, size, names[i]);
            same_lookup(&none, buf, size, names[i]);
            snprintf(spelled, sizeof spelled, "/./%s", names[i]);
            same_lookup(&ix, buf, size, spelled);
        }
        for (size_t i = 0; i < sizeof absent / sizeof absent[0]; i++) {
            same_lookup(&ix, buf, size, absent[i]);
            assert(!cpio_index_find(&ix, absent[i], &(cpio_file_info_t){0}));
        }
        free(ix.entries);
    }
    assert(cpio_index_init(&ix, buf, 0) && !ix.entries);
    assert(!cpio_index_find(&ix, "bin", &(cpio_file_info_t){0}));
}

/* The same over a real archive, given by path. */
static void test_index_image(const char *path)
{
    FILE *f = fopen(path, "rb");
    cpio_file_info_t info;
    struct cpio_index ix;
    size_t off = 0, n = 0;
    uint8_t *buf;
    long size;

    assert(f && fseek(f, 0, SEEK_END) == 0 && (size = ftell(f)) > 0);
    rewind(f);
    buf = malloc((size_t) size);
    assert(buf && fread(buf, 1, (size_t) size, f) == (size_t) size);
    (void) fclose(f);
    assert(cpio_index_init(&ix, buf, (size_t) size));
    for (; cpio_next(buf, (size_t) size, &off, &info); n++)
        same_lookup(&ix, buf, (size_t) size, info.filename);
    assert(n > 0 && n == ix.count);
    printf("cpio-parser-test: %zu names of %s\n", n, path);
    free(ix.entries);
    free(buf);
}

int main(int argc, char **argv)
{
    uint8_t buf[512];
    cpio_file_info_t info;
    size_t off;
    int count = 0;

    memset(buf, 0, sizeof(buf));
    off = put_entry(buf, 0, "file", sizeof("file"), "abc", 3);
    off = put_entry(buf, off, "TRAILER!!!", sizeof("TRAILER!!!"), NULL, 0);
    assert(cpio_check_valid(buf, off));
    assert(cpio_find_file(buf, off, "file", &info));
    assert(info.filesize == 3 && memcmp(info.data, "abc", 3) == 0);
    assert(info.mode == 0100644 && info.uid == 1000 && info.gid == 4242);
    cpio_iterate(buf, off, count_cb, &count);
    assert(count == 1);

    memset(buf, 0, sizeof(buf));
    off = put_entry(buf, 0, "bad!", 4, "x", 1);
    assert(!cpio_find_file(buf, off, "bad", &info));
    count = 0;
    cpio_iterate(buf, off, count_cb, &count);
    assert(count == 0);

    memset(buf, 0, sizeof(buf));
    (void) put_entry(buf, 0, "huge", sizeof("huge"), NULL, 0x1000);
    off = align4(sizeof(struct newc_hdr) + sizeof("huge"));
    assert(!cpio_find_file(buf, off, "huge", &info));

    /* A listing takes the entries of its directory however they are stored. */
    assert(!strcmp(cpio_child_name("./dir/file", "dir", 3), "file"));
    assert(!strcmp(cpio_child_name("/dir/file", "dir/", 4), "file"));
    assert(!strcmp(cpio_child_name("./file", "", 0), "file"));
    assert(!cpio_child_name("dirfile", "dir", 3));
    assert(!cpio_child_name("dir", "dir", 3));
    assert(!cpio_child_name("dir/sub/file", "dir", 3));
    assert(!cpio_child_name("./dirfile/x", "dir", 3));
    assert(!cpio_child_name("dir/x", "di", 2));
    assert(!cpio_child_name("./dir/", "dir", 3));
    assert(!cpio_child_name("dir//", "dir/", 4));

    test_index();
    if (argc > 1)
        test_index_image(argv[1]);

    puts("cpio-parser-test: ok");
    return 0;
}
