/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * In FreeBSD, ldso avoids libc by redirecting standard C functions to __sys_*
 * direct syscall stubs. In RTMux, the kernel uses message passing instead of
 * syscall numbers, so we redirect to our own rtmux_ldso_* wrappers declared in
 * rtmux-shim.h.
 *
 * These wrappers are thin shims that call into RTMux's own libc implementations
 * (open, close, read, write, mmap, etc.), which are statically linked into the
 * ldso binary.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _DYNLINK_LIBC_H_
#define _DYNLINK_LIBC_H_

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <signal.h>

#include "rtmux-shim.h"

/* Redirect the POSIX names used throughout dynlink.c to the rtmux_ldso_*
 * implementations, which use RTMux message passing internally (same approach as
 * FreeBSD's libc.h).
 */
#define __sys_openat(dirfd, path, flags, ...) \
    rtmux_ldso_openat(dirfd, path, flags, ##__VA_ARGS__)
#define close(fd) rtmux_ldso_close(fd)
#define exit(status) rtmux_ldso_exit(status)
#define _exit(status) rtmux_ldso_exit(status)
#define fcntl(fd, cmd, arg) rtmux_ldso_fcntl(fd, cmd, arg)
#define open(path, ...) rtmux_ldso_open(path, __VA_ARGS__)
#define pread(fd, buf, n, off) rtmux_ldso_pread(fd, buf, n, off)
#define read(fd, buf, n) rtmux_ldso_read(fd, buf, n)
#define strerror(err) ldso_strerror(err)
#define write(fd, buf, n) rtmux_ldso_write(fd, buf, n)

/* Redirect errno to use ldso's own private storage (__error() in
 * rtmux-ldso-stubs.c) instead of the libc __get_errno_ptr() which would
 * generate a PLT call — fatal during self-relocation when .got.plt entries have
 * not yet been resolved.
 */
int *__error(void);
#undef errno
#define errno (*__error())
#define __get_errno_ptr __error

/* Prevent any accidental use of __libc_interposing (FreeBSD concept that does
 * not exist in RTMux).
 */
#define __libc_interposing error_must_not_use_this_variable_inside_ldso

/* Declarations used by dynlink.c. */
const char *ldso_strerror(int errnum);
char *realpath(const char *path, char *resolved);

#endif /* _DYNLINK_LIBC_H_ */
