/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _RTMUX_VI_SAVE_H
#define _RTMUX_VI_SAVE_H

#include <stddef.h>
#include <stdio.h>

/* Line `index` of the text, without its newline. */
typedef void (*vi_save_line_t)(const void *arg,
                               size_t index,
                               const char **data,
                               size_t *len);

/* Replace the file at path with `count` lines, each ended by a newline, so that
 * a failure or a crash leaves either the old contents or the new ones, whole,
 * as far as the filesystem and the disk keep what was synced. The text goes to
 * a new file in the same directory, which is synced and then renamed over the
 * old one; the directory is synced where it can be. A symbolic link is
 * followed, and the save refused with EXDEV where following it here does not
 * lead to what opening it does. The new file is the caller's, so saving
 * another's file takes it over, and other hard links keep the old contents. An
 * existing file keeps its permission bits, except that where the group changes,
 * group and others both keep only what both had, and a set-id bit is dropped
 * where its id changes; under another owner they keep no more than the old
 * owner had. A step a busy server refuses with EAGAIN is repeated for some
 * seconds.
 *
 * Returns 0, or -1 with errno set and *what naming the step that failed. Only a
 * failed "directory sync", or a "follow link" check after the rename that could
 * not be made, leaves the new file in place; a crash before the rename can
 * leave the temporary file behind.
 */
int vi_save_file(const char *path,
                 size_t count,
                 vi_save_line_t line,
                 const void *arg,
                 const char **what);

/* Read the next piece of the text vi edits: up to size bytes of fp into chunk,
 * ending after a newline.
 *
 * Returns the length, 0 at the end of the file or on a read error (see
 * ferror()), and -1 with errno EILSEQ on a NUL byte: the editor keeps lines as
 * strings, so a save would drop what follows one.
 */
int vi_read_chunk(FILE *fp, char *chunk, size_t size);

#endif /* _RTMUX_VI_SAVE_H */
