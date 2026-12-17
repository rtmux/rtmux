/*
 * toolbox shared applet interface.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TOOLBOX_H
#define TOOLBOX_H

#include <stddef.h>
#include <stdio.h>

struct toolbox_applet {
    const char *name;
    int (*main)(int, char **);
    const char *usage;
};

int toolbox_vi_main(int argc, char **argv);
int toolbox_sh_main(int argc, char **argv);
int toolbox_getty_main(int argc, char **argv);
int toolbox_mount_main(int argc, char **argv);
int toolbox_dmesg_main(int argc, char **argv);
const struct toolbox_applet *toolbox_applets(void);

/* After memset(buf, 0, bufsz) and fgets(buf, bufsz, fp): 1 when the line filled
 * buf without its newline and the rest of it was read and dropped, so that its
 * tail is not taken for the next line; else 0.
 */
int toolbox_drop_line_tail(FILE *fp, const char *buf, size_t bufsz);

#endif
