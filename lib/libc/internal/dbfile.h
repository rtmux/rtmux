/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Line scanning shared by the colon-separated /etc/passwd and /etc/group
 * parsers.
 */

#ifndef _RTMUX_LIBC_DBFILE_H
#define _RTMUX_LIBC_DBFILE_H

#include <stdio.h>
#include <string.h>

/* Split *sp at the next ':' (or NUL), replacing the ':' with '\0' in place.
 *
 * Returns the start of the field; *sp is left past the separator, or at the
 * trailing NUL.
 */
static inline char *_db_next_field(char **sp)
{
    char *start = *sp;
    char *p = start;

    while (*p && *p != ':')
        p++;
    if (*p == ':')
        *p++ = '\0';
    *sp = p;
    return start;
}

/* Read the next record line of fp into line[size], with its line ending
 * stripped. Blank lines and '#' comments are skipped, and so is a line too long
 * for the buffer: its rest is drained so that its tail is not read as a record
 * of its own. Partial fields would be worse than a missing entry.
 *
 * Returns 1 with a record in line, or 0 at end of file or on a read error.
 */
static inline int _db_read_record(FILE *fp, char *line, size_t size)
{
    char *eol;

    while (fgets(line, (int) size, fp)) {
        eol = line + strlen(line);
        while (eol > line && (eol[-1] == '\n' || eol[-1] == '\r'))
            *--eol = '\0';
        if (eol == line + size - 1) {
            int c;

            while ((c = fgetc(fp)) != '\n' && c != EOF)
                ;
            continue;
        }
        if (line[0] == '\0' || line[0] == '#')
            continue;
        return 1;
    }
    return 0;
}

#endif /* _RTMUX_LIBC_DBFILE_H */
