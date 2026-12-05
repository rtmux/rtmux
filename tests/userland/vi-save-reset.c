/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* What survives a machine reset around vi's save, on the ext4 volume at
 * /fs/root. The guest asks for a reset with a "reset-now" line and waits; the
 * harness answers with QEMU's system_reset, and the next boot carries on from a
 * phase file:
 *
 *   first boot   save over a file, reset as soon as the save has succeeded
 *   second boot  the new text is whole; save again, reset before the rename
 *   third boot   the text of the first save is still whole
 *
 * A reset keeps what the host cached for the disk, so this is no power-loss
 * test.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int reset_before_rename;

static _Noreturn void ask_for_reset(const char *when)
{
    printf("vi-save-reset: reset-now (%s)\n", when);
    (void) fflush(stdout);
    for (;;)
        (void) sleep(1);
}

static int observed_rename(const char *old, const char *new)
{
    if (reset_before_rename)
        ask_for_reset("before the rename");
    return rename(old, new);
}

#define rename observed_rename
#include "../../userland/utils/vi-save.c"
#undef rename

#define ROOT "/fs/root"
#define DOC ROOT "/vi-doc"
#define PHASE ROOT "/vi-phase"

/* Enough text that a partly written file cannot pass for a whole one. */
#define LINES 4000
#define LINE_LEN 24

static void line_at(const void *arg,
                    size_t index,
                    const char **data,
                    size_t *len)
{
    static char line[LINE_LEN + 1];

    *len = (size_t) snprintf(line, sizeof line, "%s line %06u",
                             (const char *) arg, (unsigned) index);
    *data = line;
}

/* Whether the file holds exactly the LINES lines tagged `tag`. */
static int holds(const char *tag)
{
    FILE *fp = fopen(DOC, "r");
    char got[LINE_LEN + 2];
    unsigned n = 0;
    int ok = 1;

    if (!fp)
        return 0;
    while (ok && fgets(got, sizeof got, fp)) {
        const char *want;
        size_t len;

        line_at(tag, n++, &want, &len);
        ok = strlen(got) == len + 1 && !memcmp(got, want, len) &&
             got[len] == '\n';
    }
    ok = ok && !ferror(fp) && n == LINES;
    (void) fclose(fp);
    return ok;
}

static int save(const char *tag)
{
    const char *what;

    if (vi_save_file(DOC, LINES, line_at, tag, &what) == 0)
        return 0;
    printf("vi-save-reset: %s failed: %s\n", what, strerror(errno));
    return -1;
}

/* Replace a small file durably, without the code under test. */
static int put(const char *path, const char *text, mode_t mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    int dir = open(ROOT, O_RDONLY);
    int ok = fd >= 0 && dir >= 0 &&
             write(fd, text, strlen(text)) == (ssize_t) strlen(text) &&
             fsync(fd) == 0 && fsync(dir) == 0;

    if (fd >= 0)
        (void) close(fd);
    if (dir >= 0)
        (void) close(dir);
    return ok ? 0 : -1;
}

static int phase(void)
{
    char c = '0';
    int fd = open(PHASE, O_RDONLY);

    if (fd < 0)
        return errno == ENOENT ? 0 : -1;
    if (read(fd, &c, 1) != 1)
        c = '?';
    (void) close(fd);
    return c == '1' || c == '2' ? c - '0' : -1;
}

static int verdict(int ok, const char *what)
{
    struct stat st;

    ok = ok && stat(DOC, &st) == 0 && (st.st_mode & 07777) == 0640;
    printf("vi-save-reset: %s %s\n", ok ? "ok" : "FAILED", what);
    return ok ? 0 : -1;
}

int main(void)
{
    switch (phase()) {
    case 0:
        if (put(DOC, "before any save\n", 0640) != 0 ||
            put(PHASE, "1", 0600) != 0 || save("first") != 0)
            break;
        ask_for_reset("after the save");
    case 1:
        if (verdict(holds("first"), "the saved text is whole after a reset") ||
            put(PHASE, "2", 0600) != 0)
            break;
        reset_before_rename = 1;
        (void) save("second");
        break; /* the rename must not be passed */
    case 2:
        if (verdict(holds("first"),
                    "the old text is whole after a reset before the rename"))
            break;
        return EXIT_SUCCESS;
    default:
        printf("vi-save-reset: unreadable phase file\n");
        break;
    }
    return EXIT_FAILURE;
}
