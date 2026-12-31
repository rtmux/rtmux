/**
 * \file cpio.h
 *
 * CPIO newc format parser.
 *
 * Adapted from gRouvr hypervisor CPIO parser.
 *
 * \license SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef _SYS_CPIO_H
#define _SYS_CPIO_H

#include <stdint.h>
#include <stddef.h>

/* CPIO newc format magic number */
#define CPIO_NEWC_MAGIC "070701"

/* Bytes of an entry's header; its name follows, NUL-terminated. */
#define CPIO_NEWC_HEADER_LEN 110

/* File information structure returned by the parser */
typedef struct {
    char filename[256];
    uint32_t filesize;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    const uint8_t *data;
} cpio_file_info_t;

/* Callback function type for iterating through CPIO entries */
typedef void (*cpio_callback_t)(const cpio_file_info_t *file_info,
                                void *user_data);

/**
 * Check if the data is a valid CPIO newc archive.
 * Returns: 1 if valid, 0 if not.
 */
int cpio_check_valid(const uint8_t *data, size_t size);

/**
 * Iterate through all files in the CPIO archive. Calls the callback function
 * for each file found.
 */
void cpio_iterate(const uint8_t *data,
                  size_t size,
                  cpio_callback_t callback,
                  void *user_data);

/**
 * Parse the entry at *off: 1 with info filled and *off at the entry after it
 * (size after the last), 0 at the end of the archive or at an entry that cannot
 * be parsed, *off left alone. cpio_iterate walks the archive this way from 0.
 */
int cpio_next(const uint8_t *data,
              size_t size,
              size_t *off,
              cpio_file_info_t *info);

/* name without its leading "/" and "./", as cpio_find_file compares names. A
 * caller that walks the prefixes of a path must walk this one.
 */
const char *cpio_normalize_name(const char *name);

/* The name the archive entry has in a listing of the directory dir, a looked-up
 * name of len bytes ("" for the root), or NULL where the entry is not directly
 * in it.
 */
const char *cpio_child_name(const char *entry, const char *dir, size_t len);

/**
 * Find a file in CPIO archive by name.
 * Returns 1 if found, 0 if not found, info then being left alone.
 */
int cpio_find_file(const uint8_t *data,
                   size_t size,
                   const char *filename,
                   cpio_file_info_t *info);

#endif /* _SYS_CPIO_H */
