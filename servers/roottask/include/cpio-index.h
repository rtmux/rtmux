/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef CPIO_INDEX_H
#define CPIO_INDEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/cpio.h>

struct cpio_index_entry {
    const char *name; /* in the archive, normalized */
    size_t off;       /* of its header */
};

/* The entries of a CPIO archive by name. Without a table (entries NULL) a
 * lookup scans the archive.
 */
struct cpio_index {
    const uint8_t *data;
    size_t size;
    struct cpio_index_entry *entries;
    size_t count;
};

/* Index the archive, which must stay in place and unchanged from here on. False
 * when there is no memory for the table: the index still answers, by scanning.
 */
bool cpio_index_init(struct cpio_index *ix, const uint8_t *data, size_t size);

/* As cpio_find_file on the indexed archive: 1 with info filled, or 0. The first
 * of several entries of one name is the one found.
 */
int cpio_index_find(const struct cpio_index *ix,
                    const char *filename,
                    cpio_file_info_t *info);

#endif /* CPIO_INDEX_H */
