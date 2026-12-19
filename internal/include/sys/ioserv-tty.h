/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * What the terminal services (the console and the serial drivers) share: a
 * hung-up line, who may read from or control a line, and the cooked settings a
 * line starts with.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RTMUX_SYS_IOSERV_TTY_H
#define RTMUX_SYS_IOSERV_TTY_H

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <termios.h>
#include <devctl/tty.h>
#include <sys/poll.h>
#include <sys/ioserv.h>
#include <sys/rtmux-core.h>

/* Set t to the cooked settings a terminal starts with, and that getty gives a
 * line back before each login.
 */
static inline void ioserv_tty_cooked(struct termios *t)
{
    memset(t, 0, sizeof *t);
    t->c_iflag = ICRNL | BRKINT;
    t->c_oflag = OPOST | ONLCR;
    t->c_cflag = CS8 | CREAD | HUPCL;
    t->c_ispeed = t->c_ospeed = B38400;
    t->c_lflag = ECHO | ECHOE | ECHOK | ICANON | ISIG | IEXTEN;
    t->c_cc[VMIN] = 1;
    t->c_cc[VEOF] = 0x04;    /* ^D */
    t->c_cc[VERASE] = 0x7f;  /* DEL, what Backspace sends on most terminals */
    t->c_cc[VERASE2] = 0x08; /* ^H, what it sends on others */
    t->c_cc[VINTR] = 0x03;   /* ^C */
    t->c_cc[VKILL] = 0x15;   /* ^U */
    t->c_cc[VQUIT] = 0x1c;   /* ^\ */
    t->c_cc[VSUSP] = 0x1a;   /* ^Z */
    t->c_cc[VSTART] = 0x11;  /* ^Q */
    t->c_cc[VSTOP] = 0x13;   /* ^S */
}

/* Who holds a line: root until roottask binds it to a session, then that
 * session's leader (DEVCTL_TTY_SET_OWNER). Only root and the holder may read
 * the line or change it; anybody who opened it may write. gen counts the
 * bindings that ended: an open from an earlier generation belongs to a session
 * that is gone, even one of the holder's own user. All zero is a line nobody
 * has held. The server's terminal lock, if it has one, guards it.
 */

/* The value a terminal server keeps for an open: its ioflag, and above it the
 * line's generation when it was opened.
 */
static inline void *ioserv_tty_ocb(unsigned ioflag, uint32_t gen)
{
    return (void *) (((uintptr_t) gen << 32) | ioflag);
}

static inline unsigned ioserv_tty_ioflag(const void *ocb)
{
    return (unsigned) (uintptr_t) ocb;
}

static inline uint32_t ioserv_tty_gen(const void *ocb)
{
    return (uint32_t) ((uintptr_t) ocb >> 32);
}

/* The effective uid behind the server connection scoid, or -1, which holds
 * nothing, when it cannot be told.
 */
static inline uid_t ioserv_tty_client_uid(int scoid)
{
    struct _client_info info;

    if (connect_client_info(scoid, &info, 0) == -1)
        return (uid_t) -1;
    return info.cred.euid;
}

/* Whether a client of effective uid euid may read or control the line through
 * the open ocb: 0, EIO for an open from a binding that has ended, or denied for
 * a client that is neither root nor the holder.
 */
static inline int ioserv_tty_access(const struct tty_owner *line,
                                    const void *ocb,
                                    uid_t euid,
                                    int denied)
{
    if (ioserv_tty_gen(ocb) < line->gen)
        return EIO;
    return euid == 0 || (euid != (uid_t) -1 && euid == line->uid) ? 0 : denied;
}

/* Whether the devctl cmd changes the line or its input, which only the holder
 * may do: such a command is checked with ioserv_tty_access() first.
 */
static inline int ioserv_tty_holder_cmd(uint32_t cmd)
{
    switch (cmd) {
    case DEVCTL_TTY_SET_ATTR:
    case DEVCTL_TTY_SET_ATTR_DRAIN:
    case DEVCTL_TTY_SET_ATTR_FLUSH:
    case DEVCTL_TTY_FLUSH:
    case DEVCTL_TTY_FLOW:
    case DEVCTL_TTY_SENDBREAK:
        return 1;
    default:
        return 0;
    }
}

/* Apply DEVCTL_TTY_SET_OWNER. Returns nonzero when the line moved to a new
 * generation, which ends what the earlier ones were doing on it.
 */
static inline int ioserv_tty_set_owner(struct tty_owner *line,
                                       const struct tty_owner *set)
{
    uint32_t gen = line->gen;

    line->uid = set->uid;
    line->gid = set->gid;
    if (set->gen <= gen)
        return 0;
    line->gen = set->gen;
    return 1;
}

/* Wake every poller armed on lists, so that it looks at the line again. */
static inline void ioserv_tty_wake_all(ioserv_notify_t *lists)
{
    for (int i = 0; i < IOSERV_NOTIFY_COUNT; i++)
        ioserv_notify_trigger(lists, INT_MAX, i);
}

/* A line is hung up while its output speed is B0 (tcsetattr, POSIX 11.2.5),
 * until a speed is set again. A read on it returns end of file and a write
 * fails with EIO (POSIX 11.1.10), and a poll reports POLLHUP and never
 * POLLOUT. The caller holds whatever lock guards t.
 */
static inline int ioserv_tty_hung_up(const struct termios *t)
{
    return t->c_ospeed == B0;
}

/* The hangup code ioserv_notify takes for the line t: POLLHUP while it is hung
 * up, else none.
 */
static inline unsigned ioserv_tty_hup(const struct termios *t)
{
    return ioserv_tty_hung_up(t) ? POLLHUP : 0;
}

/* The errno of a write to the line t: EIO while it is hung up, else 0. */
static inline int ioserv_tty_write_err(const struct termios *t)
{
    return ioserv_tty_hung_up(t) ? EIO : 0;
}

/* After a new termios was stored in t: a line that is now hung up wakes every
 * poller armed on lists, a hangup-only one included, to see POLLHUP.
 */
static inline void ioserv_tty_hangup_wake(ioserv_notify_t *lists,
                                          const struct termios *t)
{
    if (ioserv_tty_hung_up(t))
        ioserv_tty_wake_all(lists);
}

#endif /* RTMUX_SYS_IOSERV_TTY_H */
