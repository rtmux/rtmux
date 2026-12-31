/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * cpio-index.c - the names of a CPIO archive, sorted.
 *
 * An archive is a list, so finding a name in it means parsing every header up
 * to the entry, and opening a file looks up each directory of its path too. The
 * archive does not change once loaded: sort its names once, and parse only the
 * header of the entry found.
 */

#include "cpio-index.h"

#include <stdlib.h>
#include <string.h>

static int entry_compare(const void *a, const void *b)
{
    const struct cpio_index_entry *x = a, *y = b;
    int order = strcmp(x->name, y->name);

    /* One name twice: in archive order, for the first to be found. */
    return order ? order : (x->off > y->off) - (x->off < y->off);
}

bool cpio_index_init(struct cpio_index *ix, const uint8_t *data, size_t size)
{
    cpio_file_info_t info;
    size_t off = 0, count = 0;

    *ix = (struct cpio_index) {.data = data, .size = size};
    while (cpio_next(data, size, &off, &info))
        count++;
    if (count == 0)
        return true;
    ix->entries = calloc(count, sizeof(*ix->entries));
    if (!ix->entries)
        return false;
    off = 0;
    for (size_t i = 0; i < count; i++) {
        struct cpio_index_entry *e = &ix->entries[i];

        e->off = off;
        e->name = cpio_normalize_name(
            (const char *) (data + off + CPIO_NEWC_HEADER_LEN));
        (void) cpio_next(data, size, &off, &info);
    }
    qsort(ix->entries, count, sizeof(*ix->entries), entry_compare);
    ix->count = count;
    return true;
}

int cpio_index_find(const struct cpio_index *ix,
                    const char *filename,
                    cpio_file_info_t *info)
{
    const char *name = cpio_normalize_name(filename);
    size_t lo = 0, hi = ix->count;
    size_t off;

    if (!ix->entries)
        return cpio_find_file(ix->data, ix->size, filename, info);

    /* The first entry not below name. */
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;

        if (strcmp(ix->entries[mid].name, name) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == ix->count || strcmp(ix->entries[lo].name, name) != 0)
        return 0;
    off = ix->entries[lo].off;
    return cpio_next(ix->data, ix->size, &off, info);
}
