/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RTMUX_INJECT_SERVE_H
#define RTMUX_INJECT_SERVE_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

struct inject_serve {
    pid_t pid;
    int to, from;
};
int inject_serve_start(struct inject_serve *);
/* The same helper, confined to the harts of runmask (0: any). */
int inject_serve_start_on(struct inject_serve *, unsigned runmask);
void inject_serve_send(struct inject_serve *, const char *line);
bool inject_serve_line(struct inject_serve *, char *buf, size_t n);
int inject_serve_cmd(struct inject_serve *, const char *fmt, ...);
int inject_serve_stat(struct inject_serve *, const char *cmd, const char *key);
void inject_serve_stop(struct inject_serve *);

#endif
