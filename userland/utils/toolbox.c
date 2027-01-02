/*
 * toolbox - small multi-call utility for early RTMux userland.
 *
 * This is not a full BusyBox clone. It collects tiny commands whose interface
 * is much smaller than a standalone source file, so /bin can grow useful
 * script-building blocks without adding one binary and one build rule per
 * command.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <ctype.h>
#include <crypt.h>
#include <devctl/common.h>
#include <devctl.h>
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pthread.h>
#include <pwd.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <sys/procfs.h>
#include <sys/procmsg.h>
#include <sys/rtmux-core.h>
#include <sys/states.h>
#include <sys/stat.h>
#include <sys/roottask.h>
#include <sys/sysmsg.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <generated/autoconf.h>

#include "../dev-nvme/nvme-devctl.h"
#include "login-check.h"
#include "toolbox.h"

#define COPY_BUFSZ 4096
#define TOOLBOX_LINE_MAX 512
#define LOGIN_MAX_TRIES 3
#define LOGIN_BACKOFF_SECONDS 3
#define LOGIN_DEFAULT_PATH "/bin:/sbin:/usr/bin:/usr/sbin"
#define LOGIN_DEFAULT_SHELL "/bin/sh"
#define LOGIN_NAME_MAX 32
#define SHADOW_PATH "/etc/shadow"

/* The usage of inject, too long for its row in toolbox-applets.def. */
#define INJECT_USAGE                                                           \
    "inject spin-irqoff HART MS | spin-console HART MS | hang-hart HART | "    \
    "tlb-held HART MS [UNDER_MS] | tlb-print UNMAP_HART PRINT_HART KB | "      \
    "fail-alloc POOL PID | fail-turnstile PID | fail-unblock PID [any] | "     \
    "site-wait SITE | site-status "                                            \
    "SITE | site-ended SITE | site-release "                                   \
    "SITE | site-watch-spin SITE | site-watch imto-disarm | disarm-imto | "    \
    "imto-arm-is PID | "                                                       \
    "imto-disarmed | check-stall-arm SITE | check-snapshot | "                 \
    "check-arm-contract | alloc-status | "                                     \
    "defer-exit | exit-status PID | "                                          \
    "fail-sched-set PID COUNT | sched-set-status | "                           \
    "sched-set-displaced MIN | stall-lock PID MS | "                           \
    "stall-lock-early PID MS | stall-lock-propagated PID MS | "                \
    "stall-force-ready PID MS | stall-cancel PID MS | "                        \
    "stall-sync-waker PID MS | sync-wake-claims | "                            \
    "intr-before-switch PID | intr-after-select PID | intr-select-seen [TID] " \
    "| "                                                                       \
    "stall-block PID TID [MS] | stall-ready PID TID MS | stall-steal PID TID " \
    "MS | "                                                                    \
    "stall-reprio PID TID MS | stall-reprio-lock PID TID MS | "                \
    "stall-ready-link PID TID MS | stall-sched-set PID TID MS | "              \
    "stall-sched-set-free PID TID MS | "                                       \
    "stall-prio-settle PID TID MS | "                                          \
    "stall-timer-fire PID TID MS | timer-fire-hold FROM TO | "                 \
    "poke PID TID ready|stop|unblock|intr | sched-stats | "                    \
    "steal-stats [CPUS] | "                                                    \
    "sched-set-waits PID TID | spent-wakes [reset] | sched-set-free-ack | "    \
    "handed-pin-waits [reset] | "                                              \
    "as-lock-stats | "                                                         \
    "serve | "                                                                 \
    "hold-exit-destroy PID MS | hold-exit-thread PID TID MS | "                \
    "slow-reap PPID MS | abandon-exec PID | "                                  \
    "stall-switch PID TID MS | crash [shutdown] | stall-reply-claim PID MS | " \
    "expect-invalid-reply-claim PID MS | "                                     \
    "preempt-reply-unblock PID | stall-unblock-race PID MS | "                 \
    "slow-kpage-zero PID US/COUNT | fail-kpage-zero PID [SKIP] | "             \
    "kpage-zero-failed | "                                                     \
    "stall-imto-bounce PID TID MS | stall-block-recheck PID TID MS | "         \
    "stall-timeout-start PID TID MS | stall-deferred-fire PID TID MS | "       \
    "deferred-fire-returned | "                                                \
    "stall-imto-pending PID TID MS | stall-stop-park PID TID MS | "            \
    "stall-stop-parked PID TID MS | stop-park-readies 0|1 | "                  \
    "stall-thread-cont PID TID MS | "                                          \
    "debug-pins fill|give PID | "                                              \
    "pin PID TID saturate|restore|idle | "                                     \
    "wake-claim PID TID sleep|intr|copier | "                                  \
    "fire-ist PID ID | take-race PID TID | take-race-status | "                \
    "stall-thread-create PID MS | stall-irq-dispatch PID MS | "                \
    "stall-irq-target PID MS | stall-irq-claim PID MS | "                      \
    "stall-irq-claim-swap PID MS | stall-irq-mark PID MS | "                   \
    "irq-heir-arm PID | "                                                      \
    "irq-heir-passed PID MIN | valid-thp PID TID [exit-held|create-held] | "   \
    "stall-timer-settime PID MS | stall-notification-lend PID MS | "           \
    "stall-loan-match PID CHID | "                                             \
    "stall-stop PID MS | stall-send-handoff PID MS | "                         \
    "stall-netcon-ready PID MS | stall-runmask-move PID MS | "                 \
    "stall-remote-end PID MS | stall-remote-forward PID MS | "                 \
    "stall-exit-heir PID MS | stall-exit-flag PID FLAG_MS GROW_MS | "          \
    "exit-overlaps MIN | stall-thread-counted PID MS | "                       \
    "stall-send-lend PID MS | stall-copier PID MS | "                          \
    "stall-chan-destroy PID MS | stall-force-join PID MS | "                   \
    "stall-join-kill PID MS | stall-exit-kill PID MS | "                       \
    "stall-block-release PID TID MS | "                                        \
    "block-release-sender PID TID [repair] | "                                 \
    "xfer-trace PID | xfer-stats N | copier-hold-info | "                      \
    "stall-claim-held PID MS | stall-force-claimed PID MS | "                  \
    "stall-notify-claim PID MS | stall-notify-status PID MS | "                \
    "stall-ss-drop PID MS | stall-ss-restore PID MS | "                        \
    "ss-watch PID TID | switch-unblock PID TID | switch-unblock-taken | "      \
    "ss-stats N | "                                                            \
    "stall-seen-ready PID MS [parked|copy|now|dead] | "                        \
    "stall-cap-peek PID TID | stall-send-pick PID TID | "                      \
    "stall-cap-sweep PID TID MS | "                                            \
    "grant-cap PID ipc|pa|debug|process|sched | net-cred PID COID | "          \
    "net-vthread PID VTID | remote-reach MASK [reset] | "                      \
    "pte-superpage PID VA | "                                                  \
    "pte-clear-superpage PID VA | pte-probe PID VA | "                         \
    "fail-pte-map PID PAGES | fail-pte-table PID [bad] | "                     \
    "fail-msync map|write|short|collect|collect-all|collect-lost|off | "       \
    "msync-failed map|write|short|collect|collect-all|collect-lost | "         \
    "manip-partial MIN | "                                                     \
    "prio-settle-thread MIN | prio-settle-idle MIN | prio-settle-departure "   \
    "MAX | "                                                                   \
    "prio-settle-reset | prio-settle-hold MS | prio-settle-held MIN | "        \
    "prio-settle-hold-settles MIN | busy-settle-arm PID SPINNER SERVER | "     \
    "busy-settle-report | rcu-stall-waits HART [reset] | "                     \
    "poison-process PID | poison-status | poison-release | "                   \
    "stall-remote-pin PID MS | remote-pin-seen | stall-keydata PID MS | "      \
    "stall-attach-publish PID MS | stall-event-copied PID MS | "               \
    "stall-detach PID MS | stall-detach-preempt PID MS | "                     \
    "stall-detach-woke PID MS | stall-page-refresh PID MS | "                  \
    "stall-xfer-store PID MS | stall-pi-walk-owner PID MS | "                  \
    "stall-pi-cycle-confirm PID MS | stall-sync-keyed PID MS | "               \
    "stall-sync-probed PID MS | "                                              \
    "drop-death-notice PID | hold-reap PID MS | "                              \
    "fail-cred-alloc PID | "                                                   \
    "soul-grow POOL PID | soul-grow-status"

#define APPLET(name, handler, where, usage) \
    static int handler(int argc, char **argv);
#define APPLET_EXT(name, handler, where, usage)
#include "toolbox-applets.def"
#undef APPLET
#undef APPLET_EXT

static char **toolbox_environ(void)
{
    return environ;
}

static const struct toolbox_applet applets[] = {
#define APPLET(name, handler, where, usage) {name, handler, usage},
#define APPLET_EXT APPLET
#include "toolbox-applets.def"
#undef APPLET
#undef APPLET_EXT
    {NULL, NULL, NULL},
};

const struct toolbox_applet *toolbox_applets(void)
{
    return applets;
}

struct proc_row {
    pid_t pid;
    pid_t ppid;
    pid_t sid;
    unsigned pri;
    unsigned threads;
    uint64_t cpu_ns;
    unsigned tid;
    char state[12];
    char name[64];
};

static const char *progname(const char *path)
{
    const char *slash = strrchr(path, '/');

    return slash ? slash + 1 : path;
}

static const char *applet_name(const char *name)
{
    if (name[0] == '-' && name[1] != '\0')
        return name + 1;
    return name;
}

static const struct toolbox_applet *find_applet(const char *name)
{
    const struct toolbox_applet *ap;

    for (ap = applets; ap->name; ap++) {
        if (!strcmp(name, ap->name))
            return ap;
    }
    return NULL;
}

static void usage_all(FILE *out)
{
    const struct toolbox_applet *ap;

    fprintf(out, "usage: APPLET [args...]\n");
    fprintf(out, "available applets:\n");
    for (ap = applets; ap->name; ap++)
        fprintf(out, "  %-10s %s\n", ap->name, ap->usage);
}

/* Write all len bytes of buf to fd: 0, or -1 and errno. */
static int write_full(int fd, const char *buf, size_t len)
{
    for (size_t off = 0; off < len;) {
        ssize_t w = write(fd, buf + off, len - off);

        if (w <= 0) {
            /* write(2) returning 0 isn't an error in POSIX but it stalls the
             * loop, so surface it as EIO rather than spin.
             */
            if (w == 0)
                errno = EIO;
            return -1;
        }
        off += (size_t) w;
    }
    return 0;
}

static int copy_fd(int in, int out, const char *name)
{
    static char buf[COPY_BUFSZ];
    ssize_t n;

    while ((n = read(in, buf, sizeof(buf))) > 0) {
        if (write_full(out, buf, (size_t) n) != 0) {
            fprintf(stderr, "write: %s\n", strerror(errno));
            return -1;
        }
    }
    if (n < 0) {
        fprintf(stderr, "%s: %s\n", name, strerror(errno));
        return -1;
    }
    return 0;
}

static int parse_positive(const char *s, long *out)
{
    char *end;
    long v;

    errno = 0;
    v = strtol(s, &end, 10);
    if (errno != 0 || *end != '\0' || v < 0)
        return -1;
    *out = v;
    return 0;
}

#define THREAD_STATE_NAMES(X)       \
    X(STATE_DEAD, "DEAD")           \
    X(STATE_RUNNING, "RUN")         \
    X(STATE_READY, "READY")         \
    X(STATE_STOPPED, "STOP")        \
    X(STATE_SEND, "SEND")           \
    X(STATE_RECEIVE, "RECV")        \
    X(STATE_REPLY, "REPLY")         \
    X(STATE_STACK, "STACK")         \
    X(STATE_WAITTHREAD, "WAIT")     \
    X(STATE_WAITPAGE, "WAITPG")     \
    X(STATE_SIGSUSPEND, "SIGSUSP")  \
    X(STATE_SIGWAITINFO, "SIGWAIT") \
    X(STATE_NANOSLEEP, "NANOSLP")   \
    X(STATE_MUTEX, "MUTEX")         \
    X(STATE_CONDVAR, "COND")        \
    X(STATE_JOIN, "JOIN")           \
    X(STATE_INTR, "INTR")           \
    X(STATE_SEM, "SEM")             \
    X(STATE_WAITCTX, "WAITCTX")     \
    X(STATE_NET_SEND, "NETSND")     \
    X(STATE_NET_REPLY, "NETRPL")

#define THREAD_STATE_ENTRY(state, name) [state] = name,

static const char *thread_state_name(unsigned state)
{
    static const char *const names[] = {THREAD_STATE_NAMES(THREAD_STATE_ENTRY)};

    if (state < sizeof(names) / sizeof(names[0]) && names[state])
        return names[state];
    return "?";
}

#undef THREAD_STATE_ENTRY
#undef THREAD_STATE_NAMES

static int process_state_rank(unsigned state)
{
    switch (state) {
    case STATE_RUNNING:
        return 0;
    case STATE_READY:
        return 1;
    case STATE_SEND:
    case STATE_REPLY:
        return 2;
    case STATE_RECEIVE:
        return 3;
    case STATE_DEAD:
        return 5;
    default:
        return 4;
    }
}

static void trim_newline(char *s)
{
    size_t n = strlen(s);

    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r'))
        s[--n] = '\0';
}

/* Read a line of any length from fp into *bufp, grown as needed (*capp is its
 * size), newline kept and NUL-terminated: its length, -1 at end of file, or -2
 * out of memory. The length counts the bytes read, not strlen(), so a NUL in
 * the line neither cuts it short nor joins the next line to it.
 */
static long read_line(FILE *fp, char **bufp, size_t *capp)
{
    size_t len = 0;
    int c;

    for (;;) {
        if (*capp - len < 2) {
            size_t ncap = *capp ? *capp * 2 : TOOLBOX_LINE_MAX;
            char *nbuf = realloc(*bufp, ncap);

            if (!nbuf)
                return -2;
            *bufp = nbuf;
            *capp = ncap;
        }
        if ((c = getc(fp)) == EOF) {
            /* A signal ends neither the line nor the input. */
            if (ferror(fp) && errno == EINTR) {
                clearerr(fp);
                continue;
            }
            break;
        }
        (*bufp)[len++] = (char) c;
        if (c == '\n')
            break;
    }
    (*bufp)[len] = '\0';
    return len ? (long) len : -1;
}

/* Strip the newline read_line() kept, if any: the length without it. */
static size_t chop_line(char *line, long len)
{
    size_t n = (size_t) len;

    if (n && line[n - 1] == '\n')
        line[--n] = '\0';
    return n;
}

/* The input an applet reads: standard input for "-", or path opened for
 * reading. NULL, said why, when it cannot be opened.
 */
static FILE *open_input(const char *applet, const char *path)
{
    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    FILE *fp = !strcmp(path, "-") ? stdin : fopen(path, "r");

    if (!fp)
        fprintf(stderr, "%s: %s: %s\n", applet, path, strerror(errno));
    return fp;
}

static void close_input(FILE *fp)
{
    if (fp != stdin)
        fclose(fp);
}

int toolbox_drop_line_tail(FILE *fp, const char *buf, size_t bufsz)
{
    int dropped = 0;
    int c;

    /* buf was cleared before fgets, so a newline anywhere in it is this line's,
     * even past a NUL the line carried. Without one, a line that ended at end
     * of file or on an error is complete: reading on would wait on a terminal
     * for a line nobody typed.
     */
    if (bufsz < 2 || memchr(buf, '\n', bufsz - 1) || feof(fp) || ferror(fp))
        return 0;
    while ((c = getc(fp)) != '\n') {
        if (c == EOF) {
            /* A signal does not end the line: what it left unread would be
             * taken for the next one.
             */
            if (ferror(fp) && errno == EINTR) {
                clearerr(fp);
                continue;
            }
            break;
        }
        dropped = 1;
    }
    return dropped;
}

static const char *shadow_hash_for(const char *name)
{
    static char hash[TOOLBOX_LINE_MAX];

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    FILE *fp = fopen(SHADOW_PATH, "r");
    char line[TOOLBOX_LINE_MAX];

    if (!fp)
        return NULL;

    while (fgets(line, sizeof(line), fp)) {
        char *user = line;
        char *pass = strchr(user, ':');
        char *end;

        if (!pass || user[0] == '#' || user[0] == '\n')
            continue;
        *pass++ = '\0';
        if (strcmp(user, name) != 0)
            continue;

        end = strchr(pass, ':');
        if (end)
            *end = '\0';
        trim_newline(pass);
        snprintf(hash, sizeof(hash), "%s", pass);
        fclose(fp);
        return hash;
    }

    fclose(fp);
    return NULL;
}

static const char *account_hash(const struct passwd *pw)
{
    if (!pw || !pw->pw_passwd)
        return NULL;
    if (strcmp(pw->pw_passwd, "x") != 0)
        return pw->pw_passwd;
    return shadow_hash_for(pw->pw_name);
}

static int read_proc_name(pid_t pid, char *buf, size_t len)
{
    struct {
        procfs_debuginfo info;
        char path[PATH_MAX];
    } debug;
    char path[64];
    int fd;
    ssize_t n;

    if (len == 0)
        return -1;
    buf[0] = '\0';
    snprintf(path, sizeof(path), "/proc/%d", (int) pid);

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    fd = open(path, O_RDONLY);
    if (fd >= 0) {
        memset(&debug, 0, sizeof(debug));
        if (devctl(fd, DEVCTL_PROC_MAPDEBUG_BASE, &debug, sizeof(debug),
                   NULL) == EOK &&
            debug.info.path[0] != '\0') {
            snprintf(buf, len, "%s", progname(debug.info.path));
            close(fd);
            return 0;
        }
        close(fd);
    }

    snprintf(path, sizeof(path), "/proc/%d/name", (int) pid);

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        snprintf(buf, len, "?");
        return -1;
    }
    n = read(fd, buf, len - 1);
    close(fd);
    if (n <= 0) {
        snprintf(buf, len, "?");
        return -1;
    }
    buf[n] = '\0';
    trim_newline(buf);
    if (buf[0] == '\0')
        snprintf(buf, len, "?");
    return 0;
}

static int read_proc_status(int fd,
                            const procfs_info *info,
                            procfs_status *status)
{
    procfs_status best;
    int best_rank = 999;
    int lasttid;
    int tid;
    int scanned = 0;
    int have_best = 0;
    int limit = (int) info->num_threads * 2 + 16;

    if (limit < 32)
        limit = 32;
    memset(&best, 0, sizeof(best));
    for (lasttid = tid = 1; scanned < limit; lasttid = ++tid, scanned++) {
        int rank;

        memset(status, 0, sizeof(*status));
        status->tid = tid;
        if (devctl(fd, DEVCTL_PROC_TIDSTATUS, status, sizeof(*status), NULL) !=
            EOK)
            break;
        tid = (int) status->tid;
        if (tid < lasttid)
            break;
        if (status->state != 0 || status->tid_flags != 0 ||
            status->priority != 0 || status->sutime != 0) {
            rank = process_state_rank(status->state);
            if (!have_best || rank < best_rank) {
                best = *status;
                best_rank = rank;
                have_best = 1;
                if (rank == 0)
                    break;
            }
        }
    }
    if (have_best) {
        *status = best;
        return 0;
    }
    return -1;
}

static int read_proc_row(pid_t pid, struct proc_row *row)
{
    char path[64];
    int fd;
    procfs_info info;
    procfs_status status;
    int have_status;

    snprintf(path, sizeof(path), "/proc/%d", (int) pid);

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    memset(&info, 0, sizeof(info));
    if (devctl(fd, DEVCTL_PROC_INFO, &info, sizeof(info), NULL) != EOK) {
        close(fd);
        return -1;
    }
    if (info.flags & RTMUX_FLG_PROC_ZOMBIE) {
        close(fd);
        return -1;
    }

    have_status = read_proc_status(fd, &info, &status) == 0;
    if (have_status)
        snprintf(row->state, sizeof(row->state), "%s",
                 thread_state_name(status.state));
    else
        snprintf(row->state, sizeof(row->state), "?");
    close(fd);

    row->pid = info.pid;
    row->ppid = info.parent;
    row->sid = info.sid;
    row->pri = info.priority;
    row->threads = info.num_threads;
    row->cpu_ns = info.utime + info.stime;
    row->tid = have_status ? (unsigned) status.tid : 0;
    read_proc_name(pid, row->name, sizeof(row->name));
    if (!strcmp(row->name, "?")) {
        if (pid == ROOTTASK_PID)
            snprintf(row->name, sizeof(row->name), "roottask");
        else if (info.flags & RTMUX_FLG_PROC_LOADING)
            snprintf(row->name, sizeof(row->name), "(Loading)");
        else
            snprintf(row->name, sizeof(row->name), "[%d]", (int) pid);
    }
    return 0;
}

static int collect_procs(struct proc_row **out, size_t *out_count)
{
    DIR *dp;
    struct dirent *de;
    struct proc_row *rows = NULL;
    size_t count = 0;
    size_t cap = 0;

    /* ipc-send: utils -> roottask-core */
    dp = opendir("/proc");
    if (!dp) {
        fprintf(stderr, "ps: /proc: %s\n", strerror(errno));
        return -1;
    }
    while ((de = readdir(dp))) {
        struct proc_row row;
        char *end;
        long pid;

        if (!isdigit((unsigned char) de->d_name[0]))
            continue;
        pid = strtol(de->d_name, &end, 10);
        if (*end != '\0' || pid <= 0)
            continue;
        if (read_proc_row((pid_t) pid, &row) != 0)
            continue;
        if (count == cap) {
            size_t new_cap = cap == 0 ? 16 : cap * 2;
            struct proc_row *new_rows =
                realloc(rows, new_cap * sizeof(*new_rows));
            if (!new_rows) {
                free(rows);
                closedir(dp);
                errno = ENOMEM;
                return -1;
            }
            rows = new_rows;
            cap = new_cap;
        }
        rows[count++] = row;
    }
    closedir(dp);
    *out = rows;
    *out_count = count;
    return 0;
}

static int cmp_proc_cpu(const void *a, const void *b)
{
    const struct proc_row *pa = a;
    const struct proc_row *pb = b;

    if (pa->cpu_ns < pb->cpu_ns)
        return 1;
    if (pa->cpu_ns > pb->cpu_ns)
        return -1;
    return (int) pa->pid - (int) pb->pid;
}

static void print_ps_rows(struct proc_row *rows, size_t count)
{
    printf("%5s %5s %5s %3s %3s %-8s %8s %s\n", "PID", "PPID", "SID", "PRI",
           "THR", "STATE", "CPUms", "COMMAND");
    for (size_t i = 0; i < count; i++) {
        printf("%5d %5d %5d %3u %3u %-8s %8llu %s\n", (int) rows[i].pid,
               (int) rows[i].ppid, (int) rows[i].sid, rows[i].pri,
               rows[i].threads, rows[i].state,
               (unsigned long long) (rows[i].cpu_ns / 1000000ULL),
               rows[i].name);
    }
}

static void mode_string(mode_t mode, char out[11])
{
    out[0] = S_ISDIR(mode)    ? 'd'
             : S_ISLNK(mode)  ? 'l'
             : S_ISCHR(mode)  ? 'c'
             : S_ISBLK(mode)  ? 'b'
             : S_ISFIFO(mode) ? 'p'
             : S_ISSOCK(mode) ? 's'
                              : '-';
    out[1] = (mode & S_IRUSR) ? 'r' : '-';
    out[2] = (mode & S_IWUSR) ? 'w' : '-';
    out[3] = (mode & S_IXUSR) ? 'x' : '-';
    out[4] = (mode & S_IRGRP) ? 'r' : '-';
    out[5] = (mode & S_IWGRP) ? 'w' : '-';
    out[6] = (mode & S_IXGRP) ? 'x' : '-';
    out[7] = (mode & S_IROTH) ? 'r' : '-';
    out[8] = (mode & S_IWOTH) ? 'w' : '-';
    out[9] = (mode & S_IXOTH) ? 'x' : '-';
    out[10] = '\0';
}

static void ls_print_entry(const char *name,
                           const char *path,
                           struct stat *st,
                           int long_mode)
{
    char target[PATH_MAX];
    int target_len = -1;

    if (S_ISLNK(st->st_mode) && path) {
        target_len = (int) readlink(path, target, sizeof(target) - 1);
        if (target_len >= 0)
            target[target_len] = '\0';
    }
    if (!long_mode) {
        if (target_len >= 0)
            printf("%s -> %s\n", name, target);
        else
            printf("%s\n", name);
        return;
    }

    {
        char mode[11];
        mode_string(st->st_mode, mode);
        if (target_len >= 0)
            printf("%s %2d %5d %5d %8ld %s -> %s\n", mode, (int) st->st_nlink,
                   (int) st->st_uid, (int) st->st_gid, (long) st->st_size, name,
                   target);
        else
            printf("%s %2d %5d %5d %8ld %s\n", mode, (int) st->st_nlink,
                   (int) st->st_uid, (int) st->st_gid, (long) st->st_size,
                   name);
    }
}

static int ls_one(const char *path, int all_mode, int long_mode)
{
    struct stat st;
    DIR *dp;
    struct dirent *de;
    int rc = 0;

    if (lstat(path, &st) < 0) {
        fprintf(stderr, "ls: %s: %s\n", path, strerror(errno));
        return 1;
    }
    if (!S_ISDIR(st.st_mode)) {
        ls_print_entry(progname(path), path, &st, long_mode);
        return 0;
    }

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    dp = opendir(path);
    if (!dp) {
        fprintf(stderr, "ls: %s: %s\n", path, strerror(errno));
        return 1;
    }
    while ((de = readdir(dp))) {
        char child[PATH_MAX];

        if (!all_mode && de->d_name[0] == '.')
            continue;
        snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        if (lstat(child, &st) < 0) {
            fprintf(stderr, "ls: %s: %s\n", child, strerror(errno));
            rc = 1;
            continue;
        }
        ls_print_entry(de->d_name, child, &st, long_mode);
    }
    closedir(dp);
    return rc;
}

/* Cap on directory-recursion depth. Each frame carries a PATH_MAX buffer, so an
 * unbounded walk of a deep (or crafted) tree overflows the stack; 64 is far
 * deeper than any realistic layout. Tuning bound; revisit if a real tree needs
 * it.
 */
#define FIND_MAX_DEPTH 64

static int find_one(const char *path, int depth)
{
    struct stat st;
    DIR *dp;
    struct dirent *de;
    int rc = 0;

    if (lstat(path, &st) < 0) {
        fprintf(stderr, "find: %s: %s\n", path, strerror(errno));
        return 1;
    }
    puts(path);
    if (!S_ISDIR(st.st_mode))
        return 0;
    if (depth >= FIND_MAX_DEPTH) {
        fprintf(stderr, "find: %s: max directory depth (%d) exceeded\n", path,
                FIND_MAX_DEPTH);
        return 1;
    }

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    dp = opendir(path);
    if (!dp) {
        fprintf(stderr, "find: %s: %s\n", path, strerror(errno));
        return 1;
    }
    while ((de = readdir(dp))) {
        char child[PATH_MAX];

        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        rc |= find_one(child, depth + 1);
    }
    closedir(dp);
    return rc;
}

static int applet_find(int argc, char **argv)
{
    int rc = 0;

    if (argc == 1)
        return find_one(".", 0);
    for (int i = 1; i < argc; i++)
        rc |= find_one(argv[i], 0);
    return rc;
}

static int applet_basename(int argc, char **argv)
{
    const char *name;

    if (argc != 2) {
        fprintf(stderr, "usage: basename PATH\n");
        return 1;
    }
    name = progname(argv[1]);
    printf("%s\n", *name != '\0' ? name : "/");
    return 0;
}

static char *read_password(const char *prompt)
{
    static char password[128];
    bool opened_tty = false, have_tio = false;
    /* ipc-send: utils -> roottask-core */
    int tty_fd = open("/dev/tty", O_RDWR | O_NOCTTY);

    if (tty_fd >= 0) {
        opened_tty = true;
    } else {
        tty_fd = STDIN_FILENO;
    }

    struct termios saved, raw;
    if (tcgetattr(tty_fd, &saved) == 0) {
        have_tio = true;
        raw = saved;
        raw.c_lflag &= (tcflag_t) ~(ECHO | ECHONL);
        raw.c_lflag |= ICANON;
        (void) tcsetattr(tty_fd, TCSANOW, &raw);
    }

    FILE *out = opened_tty ? NULL : stderr;
    if (prompt && *prompt) {
        if (out) {
            fputs(prompt, out);
        } else {
            (void) !write(tty_fd, prompt, strlen(prompt));
        }
    }
    if (out)
        fflush(out);

    /* A line longer than password is read to its end all the same: its tail
     * must not be taken for the next login name.
     */
    size_t len = 0;
    for (;;) {
        char ch;
        ssize_t n = read(tty_fd, &ch, 1);

        if (n <= 0 || ch == '\n' || ch == '\r')
            break;
        if (len + 1 < sizeof(password))
            password[len++] = ch;
    }
    password[len] = '\0';

    if (have_tio)
        (void) tcsetattr(tty_fd, TCSANOW, &saved);
    if (out) {
        fputc('\n', out);
        fflush(out);
    } else {
        (void) !write(tty_fd, "\n", 1);
    }
    if (opened_tty)
        close(tty_fd);

    return password;
}

static int applet_authtest(int argc, char **argv)
{
    struct passwd *pw;
    const char *stored;
    char *guess;
    bool ok, failed;

    if (argc != 2) {
        fprintf(stderr, "usage: authtest USER\n");
        return 2;
    }
    pw = getpwnam(argv[1]);
    if (!pw) {
        fprintf(stderr, "authtest: %s: not in /etc/passwd\n", argv[1]);
        return 1;
    }
    printf("user:    %s\n", pw->pw_name);
    printf("uid/gid: %u/%u\n", (unsigned) pw->pw_uid, (unsigned) pw->pw_gid);
    printf("home:    %s\n", pw->pw_dir);
    printf("shell:   %s\n", pw->pw_shell);

    stored = account_hash(pw);

    if (!stored) {
        fprintf(stderr, "authtest: %s: shadow entry missing\n", argv[1]);
        return 1;
    }
    guess = read_password("Password: ");
    ok = login_check(guess, stored);
    failed = !ok && !crypt(guess, stored);
    memset(guess, 0, strlen(guess));
    if (failed) {
        fprintf(stderr, "authtest: crypt failed\n");
        return 1;
    }
    if (ok) {
        puts("OK - password matches.");
        return 0;
    }
    puts("FAIL - password does not match.");
    return 1;
}

static void login_prompt_name(char *buf, size_t bufsz)
{
    for (;;) {
        fputs("login: ", stdout);
        fflush(stdout);
        memset(buf, 0, bufsz);
        if (!fgets(buf, (int) bufsz, stdin))
            exit(0);

        /* What does not fit is no name, and must not be read as the password;
         * nor is the prefix that fit, which could name another account.
         */
        if (!toolbox_drop_line_tail(stdin, buf, bufsz))
            break;
        fputs("invalid login name\n", stdout);
    }
    trim_newline(buf);
}

static char *login_argv0(const char *shell)
{
    const char *base = progname(shell);
    size_t len = strlen(base);
    char *out = malloc(len + 2);

    if (!out)
        return NULL;
    out[0] = '-';
    memcpy(out + 1, base, len + 1);
    return out;
}

/* Bind (fd) or let go (-1) the terminal of the session login leads, waiting a
 * few seconds out what passes, as another request for the terminal under way.
 * 0, or -1 and errno.
 */
static int login_tcsetsid(int fd)
{
    static const struct timespec nap = {.tv_nsec = 10000000};

    for (int tries = 0;; tries++) {
        if (tcsetsid(fd, getpid()) == 0)
            return 0;
        if ((errno != EPERM && errno != EBUSY && errno != EAGAIN) ||
            tries == 500)
            return -1;
        (void) nanosleep(&nap, NULL);
    }
}

/* Start the user's shell, the first program of the session, with the terminal's
 * signals at their defaults, whatever getty and login ignored on the way.
 *
 * Returns 0 or an errno, as posix_spawn.
 */
static int login_spawn_shell(pid_t *pid,
                             const char *shell,
                             char *const argv[],
                             char *const envp[])
{
    posix_spawnattr_t attr;
    sigset_t dflt;
    int err;

    sigemptyset(&dflt);
    sigaddset(&dflt, SIGINT);
    sigaddset(&dflt, SIGQUIT);
    sigaddset(&dflt, SIGTSTP);
    sigaddset(&dflt, SIGTTIN);
    sigaddset(&dflt, SIGTTOU);
    if ((err = posix_spawnattr_init(&attr)) != 0)
        return err;
    err = posix_spawnattr_setsigdefault(&attr, &dflt);
    if (!err)
        err = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF);
    if (!err)
        err = posix_spawn(pid, shell, NULL, &attr, argv, envp);
    (void) posix_spawnattr_destroy(&attr);
    return err;
}

static int applet_login(int argc, char **argv)
{
    char name[LOGIN_NAME_MAX + 1] = "";
    struct passwd *pw = NULL;
    char *guess;
    int tries = 0;
    bool ok;
    const char *shell;
    char *shell_argv0;
    pid_t pid;
    int status;

    /* getty starts login in a session of its own, which takes the terminal for
     * the user who logs in. A login run inside a session leaves its terminal
     * alone.
     */
    bool handoff = getsid(0) == getpid() && isatty(STDIN_FILENO) > 0;

    if (argc > 2) {
        fprintf(stderr, "usage: login [USER]\n");
        return 1;
    }

    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);

    if (argc == 2) {
        strncpy(name, argv[1], sizeof(name) - 1);
        name[sizeof(name) - 1] = '\0';
    }

    for (;;) {
        if (name[0] == '\0')
            login_prompt_name(name, sizeof(name));

        pw = getpwnam(name);
        guess = read_password("Password: ");
        ok = login_check(guess, account_hash(pw));
        memset(guess, 0, strlen(guess));
        if (ok)
            break;

        if (++tries >= LOGIN_MAX_TRIES) {
            fputs("Maximum number of tries exceeded.\n", stderr);
            return 1;
        }
        fputs("Login incorrect\n", stdout);
        sleep(LOGIN_BACKOFF_SECONDS);
        name[0] = '\0';
    }

    if (chdir(pw->pw_dir) != 0)
        chdir("/");

    /* A login inside a session leaves the terminal with that session, and a
     * user it is not held for could not read it.
     */
    {
        struct stat line;

        if (!handoff && pw->pw_uid != 0 && isatty(STDIN_FILENO) > 0 &&
            fstat(STDIN_FILENO, &line) == 0 && line.st_uid != pw->pw_uid) {
            fprintf(stderr,
                    "login: this terminal belongs to another user's session; "
                    "log %s in at a login: prompt\n",
                    pw->pw_name);
            return 1;
        }
    }

    /* A terminal the session already has is let go while still root, and taken
     * again below as the user's.
     */
    if (handoff && tcgetsid(STDIN_FILENO) == getpid() &&
        login_tcsetsid(-1) != 0) {
        perror("login: cannot let the terminal go");
        return 1;
    }

    if (setgid(pw->pw_gid) < 0) {
        perror("setgid");
        return 1;
    }
    if (setuid(pw->pw_uid) < 0) {
        perror("setuid");
        return 1;
    }

    /* The terminal's holder is the session leader's user, so it is taken now.
     * Without it the login ends: it never goes on in a session without one.
     */
    if (handoff && login_tcsetsid(STDIN_FILENO) != 0) {
        perror("login: cannot take the terminal");
        return 1;
    }

    shell = pw->pw_shell[0] != '\0' ? pw->pw_shell : LOGIN_DEFAULT_SHELL;
    shell_argv0 = login_argv0(shell);
    if (!shell_argv0)
        return 1;
    {
        char *spawn_argv[] = {
            [0] = shell_argv0,
            [1] = NULL,
        };
        int err;

        const char *term = getenv("TERM");
        const struct {
            const char *name;
            const char *value;
        } vars[] = {{"HOME", pw->pw_dir},
                    {"USER", pw->pw_name},
                    {"LOGNAME", pw->pw_name},
                    {"SHELL", shell},
                    {"PATH", LOGIN_DEFAULT_PATH},
                    {"TERM", term && *term ? term : "vt100"}};
        char *envp[sizeof(vars) / sizeof(vars[0]) + 1] = {0};
        size_t i;
        for (i = 0; i < sizeof(vars) / sizeof(vars[0]); i++) {
            size_t n = strlen(vars[i].name) + strlen(vars[i].value) + 2;
            if (!(envp[i] = malloc(n)))
                break;
            snprintf(envp[i], n, "%s=%s", vars[i].name, vars[i].value);
        }
        err = i == sizeof(vars) / sizeof(vars[0])
                  ? login_spawn_shell(&pid, shell, spawn_argv, envp)
                  : ENOMEM;
        while (i)
            free(envp[--i]);
        if (err != EOK) {
            fprintf(stderr, "%s: %s\n", shell, strerror(err));
            free(shell_argv0);
            return 1;
        }
    }
    free(shell_argv0);

    if (waitpid(pid, &status, 0) < 0) {
        perror("waitpid");
        return 1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static int stream_files(const char *applet, int argc, char **argv)
{
    int rc = 0;

    if (argc == 1)
        return copy_fd(STDIN_FILENO, STDOUT_FILENO, "stdin") != 0;

    for (int i = 1; i < argc; i++) {
        int fd;

        if (!strcmp(argv[i], "-")) {
            if (copy_fd(STDIN_FILENO, STDOUT_FILENO, "stdin") != 0)
                rc = 1;
            continue;
        }

        /* ipc-send: utils ->
         * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
         */
        fd = open(argv[i], O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "%s: %s: %s\n", applet, argv[i], strerror(errno));
            rc = 1;
            continue;
        }
        if (copy_fd(fd, STDOUT_FILENO, argv[i]) != 0)
            rc = 1;
        close(fd);
    }
    return rc;
}

static int applet_cat(int argc, char **argv)
{
    return stream_files("cat", argc, argv);
}

static int print_file(const char *applet, const char *path);

static int applet_hello(int argc, char **argv)
{
    (void) argv;
    if (argc != 1) {
        fprintf(stderr, "usage: hello\n");
        return 1;
    }
    puts("LKL-fsd reuses Linux ext4 inside a contained user-mode server.");
    puts("Mount it with:");
    puts("  mount -t lkl-ext4 /dev/nvme0n1p1 /fs/root");
    puts("");
    puts("/fs/root/hello.txt:");
    return print_file("hello", "/fs/root/hello.txt");
}

static int print_file(const char *applet, const char *path)
{
    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    int fd = open(path, O_RDONLY);
    int rc;

    if (fd < 0) {
        fprintf(stderr, "%s: %s: %s\n", applet, path, strerror(errno));
        if (errno == ENOENT) {
            if (strncmp(path, "/net/", 5) == 0)
                fprintf(stderr, "%s: start /sbin/lkl-netd --serve-net first\n",
                        applet);
        }
        return 1;
    }
    rc = copy_fd(fd, STDOUT_FILENO, path) != 0;
    close(fd);
    return rc;
}

#define TOOLBOX_NETD_SLOTS 4

static int net_clone_id(const char *applet,
                        const char *proto,
                        char *id,
                        size_t idsz);
static void net_close_id(const char *proto, const char *id);
static int copy_http_response_fd(const char *applet,
                                 int fd,
                                 bool require_content_length);
static int dns_lookup_a(const char *name, char *addr, size_t addrsz);

static int applet_dns(int argc, char **argv)
{
    char line[64];
    int fd;
    size_t len;

    if (argc == 1)
        return print_file("dns", "/net/dns");
    if ((argc != 3 && argc != 4) || strcmp(argv[1], "nameserver") != 0) {
        fprintf(stderr, "usage: dns [nameserver A.B.C.D [PORT]]\n");
        return 1;
    }
    if (snprintf(line, sizeof(line),
                 argc == 4 ? "nameserver %s %s\n" : "nameserver %s\n", argv[2],
                 argc == 4 ? argv[3] : "") >= (int) sizeof(line)) {
        fprintf(stderr, "dns: nameserver too long\n");
        return 1;
    }
    /* ipc-send: utils -> roottask-core,lkl-netd */
    fd = open("/net/dns", O_WRONLY);
    if (fd < 0) {
        fprintf(stderr, "dns: /net/dns: %s\n", strerror(errno));
        return 1;
    }
    len = strlen(line);
    if (write(fd, line, len) != (ssize_t) len) {
        fprintf(stderr, "dns: write: %s\n", strerror(errno));
        close(fd);
        return 1;
    }
    close(fd);
    return 0;
}

/* Connect the clone id of proto to host and port: its data file, open for
 * reading and writing, or -1. applet names the messages saying why not; NULL
 * keeps quiet.
 */
static int net_dial(const char *applet,
                    const char *proto,
                    const char *id,
                    const char *host,
                    const char *port)
{
    char ctl[80];
    char file[32];
    int fd;
    size_t len;

    if (snprintf(ctl, sizeof(ctl), "connect %s %s\n", host, port) >=
        (int) sizeof(ctl)) {
        if (applet)
            fprintf(stderr, "%s: address too long\n", applet);
        return -1;
    }
    snprintf(file, sizeof(file), "/net/%s/%s/ctl", proto, id);

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    fd = open(file, O_WRONLY);
    if (fd < 0) {
        if (applet)
            fprintf(stderr, "%s: %s: %s\n", applet, file, strerror(errno));
        return -1;
    }
    len = strlen(ctl);
    if (write(fd, ctl, len) != (ssize_t) len) {
        if (applet)
            fprintf(stderr, "%s: connect: %s\n", applet, strerror(errno));
        close(fd);
        return -1;
    }
    close(fd);
    snprintf(file, sizeof(file), "/net/%s/%s/data", proto, id);

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    fd = open(file, O_RDWR);
    if (fd < 0 && applet)
        fprintf(stderr, "%s: %s: %s\n", applet, file, strerror(errno));
    return fd;
}

static int fetch_http(const char *applet,
                      const char *host,
                      const char *port,
                      const char *path,
                      bool require_content_length)
{
    char req[256];
    char id[8];
    int data_fd;
    int rc = 1;
    size_t len;

    if (net_clone_id(applet, "tcp", id, sizeof(id)) != 0)
        return 1;
    data_fd = net_dial(applet, "tcp", id, host, port);
    if (data_fd < 0)
        goto out;
    if (snprintf(req, sizeof(req), "GET %s HTTP/1.0\r\nHost: %s\r\n\r\n", path,
                 host) >= (int) sizeof(req)) {
        fprintf(stderr, "%s: request too long\n", applet);
        close(data_fd);
        goto out;
    }
    len = strlen(req);
    if (write(data_fd, req, len) != (ssize_t) len) {
        fprintf(stderr, "%s: request: %s\n", applet, strerror(errno));
        close(data_fd);
        goto out;
    }
    rc = copy_http_response_fd(applet, data_fd, require_content_length);
    close(data_fd);
out:
    net_close_id("tcp", id);
    return rc;
}

static int write_all(const char *applet, const char *buf, size_t len)
{
    if (write_full(STDOUT_FILENO, buf, len) != 0) {
        fprintf(stderr, "%s: stdout: %s\n", applet, strerror(errno));
        return 1;
    }
    return 0;
}

static char *http_header_value(char *header, char *end, const char *name)
{
    size_t name_len = strlen(name);

    for (char *line = header; line < end;) {
        char *next = memchr(line, '\n', (size_t) (end - line));
        char *line_end = next ? next : end;

        if (line_end > line && line_end[-1] == '\r')
            line_end--;
        if ((size_t) (line_end - line) >= name_len &&
            strncasecmp(line, name, name_len) == 0)
            return line + name_len;
        line = next ? next + 1 : end;
    }
    return NULL;
}

/* Read an HTTP/1.0 response and copy it (headers included, matching the old
 * dumb copy) to stdout. Honor Content-Length when present; otherwise the body
 * is EOF-delimited, so a clean EOF is success. Headers are bounded; the body
 * streams without a size cap.
 */
static int copy_http_response_fd(const char *applet,
                                 int fd,
                                 bool require_content_length)
{
    char header[8192 + 1];
    char buf[8192];
    size_t hlen = 0;
    size_t body_off = 0;
    long content_len = -1;
    long body_seen;

    while (body_off == 0 && hlen < sizeof(header) - 1) {
        ssize_t n = read(fd, header + hlen, sizeof(header) - 1 - hlen);
        char *end;

        if (n < 0) {
            fprintf(stderr, "%s: response: %s\n", applet, strerror(errno));
            return 1;
        }
        if (n == 0)
            break;
        hlen += (size_t) n;
        header[hlen] = '\0';
        end = strstr(header, "\r\n\r\n");
        if (!end)
            end = strstr(header, "\n\n");
        if (end) {
            body_off = (size_t) (end - header) + (end[0] == '\r' ? 4U : 2U);
            char *cl = http_header_value(header, end, "Content-Length:");

            if (cl && cl < end) {
                char *ep;

                while (*cl == ' ' || *cl == '\t')
                    cl++;
                errno = 0;
                content_len = strtol(cl, &ep, 10);
                if (errno != 0 || ep == cl || content_len < 0)
                    content_len = -1;
            }
        }
    }
    if (body_off == 0) {
        fprintf(stderr, "%s: incomplete HTTP response\n", applet);
        return 1;
    }
    if (require_content_length && content_len < 0) {
        fprintf(stderr, "%s: missing Content-Length\n", applet);
        return 1;
    }

    /* Emit headers, then the body capped to Content-Length when present, so
     * trailing/pipelined bytes past the declared length are not copied out.
     */
    if (write_all(applet, header, body_off))
        return 1;

    size_t have = hlen - body_off;

    if (content_len >= 0 && have > (size_t) content_len)
        have = (size_t) content_len;
    if (have > 0 && write_all(applet, header + body_off, have))
        return 1;
    body_seen = (long) have;

    while (content_len < 0 || body_seen < content_len) {
        size_t want = sizeof(buf);
        ssize_t n;

        if (content_len >= 0 && (size_t) (content_len - body_seen) < want)
            want = (size_t) (content_len - body_seen);
        n = read(fd, buf, want);

        if (n < 0) {
            fprintf(stderr, "%s: response: %s\n", applet, strerror(errno));
            return 1;
        }
        if (n == 0) {
            if (content_len >= 0 && body_seen < content_len) {
                fprintf(stderr, "%s: incomplete HTTP response\n", applet);
                return 1;
            }
            break; /* clean EOF: EOF-delimited body or exact Content-Length */
        }
        if (write_all(applet, buf, (size_t) n))
            return 1;
        body_seen += n;
    }
    return 0;
}

static int parse_http_url(const char *url,
                          char *host,
                          size_t hostsz,
                          char *port,
                          size_t portsz,
                          char *path,
                          size_t pathsz)
{
    const char *p = url;
    const char *slash;
    const char *colon;
    size_t hostlen;
    size_t portlen;

    if (strncmp(p, "http://", 7))
        return -1;
    p += 7;
    slash = strchr(p, '/');
    if (!slash)
        slash = p + strlen(p);
    colon = memchr(p, ':', (size_t) (slash - p));
    hostlen = (size_t) ((colon ? colon : slash) - p);
    if (hostlen == 0 || hostlen >= hostsz)
        return -1;
    memcpy(host, p, hostlen);
    host[hostlen] = '\0';
    if (colon) {
        portlen = (size_t) (slash - colon - 1);
        if (portlen == 0 || portlen >= portsz)
            return -1;
        memcpy(port, colon + 1, portlen);
        port[portlen] = '\0';
    } else {
        snprintf(port, portsz, "80");
    }
    if (*slash == '\0')
        snprintf(path, pathsz, "/");
    else if (strlen(slash) >= pathsz)
        return -1;
    else
        snprintf(path, pathsz, "%s", slash);
    return 0;
}

static int applet_httpget(int argc, char **argv)
{
    bool require_content_length = false;

    if (argc == 2 && !strcmp(argv[1], "--require-content-length")) {
        require_content_length = true;
    } else if (argc != 1) {
        fprintf(stderr, "usage: httpget [--require-content-length]\n");
        return 1;
    }
    return fetch_http("httpget", "10.0.2.2", "8000", "/",
                      require_content_length);
}

/* host itself when it is dotted digits, else its A record looked up into addr:
 * the address to reach host at, or NULL when the lookup failed.
 */
static const char *resolve_host(const char *host, char *addr, size_t addrsz)
{
    for (const char *p = host; *p != '\0'; p++) {
        if ((*p < '0' || *p > '9') && *p != '.')
            return dns_lookup_a(host, addr, addrsz) == 0 ? addr : NULL;
    }
    return host;
}

static int applet_wget(int argc, char **argv)
{
    char host[32];
    char addr[32];
    char port[8];
    char path[128];
    const char *target;
    bool require_content_length = false;

    if (argc == 3 && !strcmp(argv[2], "--require-content-length")) {
        require_content_length = true;
    } else if (argc != 2) {
        fprintf(stderr, "usage: wget URL [--require-content-length]\n");
        return 1;
    }
    if (parse_http_url(argv[1], host, sizeof(host), port, sizeof(port), path,
                       sizeof(path)) != 0) {
        fprintf(stderr, "wget: only http://HOST[:PORT]/PATH is supported\n");
        return 1;
    }
    if (!(target = resolve_host(host, addr, sizeof(addr))))
        return 1;
    return fetch_http("wget", target, port, path, require_content_length);
}

static void net_close_id(const char *proto, const char *id)
{
    char path[32];
    int fd;

    snprintf(path, sizeof(path), "/net/%s/%s/ctl", proto, id);

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    fd = open(path, O_WRONLY);
    if (fd < 0)
        return;
    (void) write(fd, "close\n", 6);
    close(fd);
}

/* Open a new connection id of proto into id; on a failed open, name applet
 * (NULL keeps quiet, as net_dial does).
 */
static int net_clone_id(const char *applet,
                        const char *proto,
                        char *id,
                        size_t idsz)
{
    char path[32];
    int fd;
    ssize_t n;

    snprintf(path, sizeof(path), "/net/%s/clone", proto);

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        if (applet)
            fprintf(stderr, "%s: %s: %s\n", applet, path, strerror(errno));
        return -1;
    }
    n = read(fd, id, idsz - 1);
    close(fd);
    if (n <= 0)
        return -1;
    id[n] = '\0';
    trim_newline(id);
    return id[0] != '\0' && !strchr(id, '/') ? 0 : -1;
}

static int wait_child_seconds(pid_t pid, int *status, unsigned seconds)
{
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 100000000L};
    unsigned ticks = seconds * 10U;

    while (ticks-- > 0) {
        pid_t got = waitpid(pid, status, WNOHANG);

        if (got == pid)
            return 0;
        if (got == -1 && errno != EINTR)
            return -1;
        (void) nanosleep(&ts, NULL);
    }
    (void) kill(pid, SIGKILL);
    for (unsigned i = 0; i < 10U; i++) {
        pid_t got = waitpid(pid, status, WNOHANG);

        if (got == pid)
            break;
        if (got == -1 && errno != EINTR)
            break;
        (void) nanosleep(&ts, NULL);
    }
    errno = ETIMEDOUT;
    return -1;
}

static int net_probe_clones(const char *proto)
{
    char a[8] = "";
    char b[8] = "";
    int rc = 0;

    if (net_clone_id("nc", proto, a, sizeof(a)) != 0 ||
        net_clone_id("nc", proto, b, sizeof(b)) != 0 || !strcmp(a, b)) {
        fprintf(stderr, "nc: %s clone probe failed\n", proto);
        rc = 1;
    }
    net_close_id(proto, a);
    net_close_id(proto, b);
    return rc;
}

static int net_probe_owner(const char *proto)
{
    char id[8] = "";
    char *spawn_argv[] = {"nc", "--try-owner", (char *) proto, id, NULL};
    pid_t pid;
    int status;
    int err;

    if (net_clone_id("nc", proto, id, sizeof(id)) != 0)
        return 1;
    err = posix_spawn(&pid, "/bin/nc", NULL, NULL, spawn_argv, NULL);
    if (err != EOK) {
        fprintf(stderr, "nc: spawn owner probe: %s\n", strerror(err));
        net_close_id(proto, id);
        return 1;
    }
    if (wait_child_seconds(pid, &status, 3) != 0 || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        fprintf(stderr, "nc: %s owner probe failed\n", proto);
        net_close_id(proto, id);
        return 1;
    }
    net_close_id(proto, id);
    return 0;
}

static int net_try_owner(const char *proto, const char *id)
{
    char path[32];
    int fd;

    snprintf(path, sizeof(path), "/net/%s/%s/ctl", proto, id);

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    fd = open(path, O_WRONLY);
    if (fd != -1) {
        close(fd);
        return 1;
    }
    return errno == EACCES ? 0 : 1;
}

static int net_leak_clone(const char *proto)
{
    char id[8];

    return net_clone_id("nc", proto, id, sizeof(id)) == 0 ? 0 : 1;
}

static int net_probe_stale_clone(const char *proto)
{
    char *spawn_argv[] = {"nc", "--leak-clone", (char *) proto, NULL};
    char ids[TOOLBOX_NETD_SLOTS][8];
    pid_t pid;
    int status;
    int err;
    int rc = 0;

    err = posix_spawn(&pid, "/bin/nc", NULL, NULL, spawn_argv, NULL);
    if (err != EOK) {
        fprintf(stderr, "nc: spawn stale probe: %s\n", strerror(err));
        return 1;
    }
    if (wait_child_seconds(pid, &status, 3) != 0 || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        fprintf(stderr, "nc: %s stale clone child timed out\n", proto);
        return 1;
    }
    for (int i = 0; i < TOOLBOX_NETD_SLOTS; i++)
        ids[i][0] = '\0';
    for (int i = 0; i < TOOLBOX_NETD_SLOTS; i++) {
        if (net_clone_id("nc", proto, ids[i], sizeof(ids[i])) != 0) {
            fprintf(stderr, "nc: %s stale clone probe failed\n", proto);
            rc = 1;
            break;
        }
    }
    for (int i = 0; i < TOOLBOX_NETD_SLOTS; i++)
        net_close_id(proto, ids[i]);
    return rc;
}

/* A read of a UDP data file that gives up after NET_UDP_WAIT_MS: lkl-netd parks
 * a blocking read until a datagram comes, so a lost reply would otherwise wait
 * for ever. A timeout fails with EAGAIN.
 */
#define NET_UDP_WAIT_MS 3000

static ssize_t net_udp_read(int fd, void *buf, size_t len)
{
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    int rc = poll(&pfd, 1, NET_UDP_WAIT_MS);

    if (rc < 0)
        return -1;
    if (rc == 0) {
        errno = EAGAIN;
        return -1;
    }
    return read(fd, buf, len);
}

static int net_udp_exchange(const char *host,
                            const char *port,
                            const void *tx,
                            size_t txlen,
                            void *rx,
                            size_t rxsz)
{
    char id[8];
    int fd;
    ssize_t n;

    if (net_clone_id(NULL, "udp", id, sizeof(id)) != 0)
        return -1;
    fd = net_dial(NULL, "udp", id, host, port);
    if (fd < 0)
        goto fail;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (write(fd, tx, txlen) != (ssize_t) txlen) {
            close(fd);
            goto fail;
        }
        n = net_udp_read(fd, rx, rxsz);
        if (n > 0) {
            close(fd);
            net_close_id("udp", id);
            return (int) n;
        }
    }
    close(fd);
    net_close_id("udp", id);
    return -1;
fail:
    net_close_id("udp", id);
    return -1;
}

static int dns_name(unsigned char *buf, size_t bufsz, const char *name)
{
    const char *p = name;
    unsigned char *out = buf;

    while (*p != '\0') {
        const char *dot = strchr(p, '.');
        size_t len = dot ? (size_t) (dot - p) : strlen(p);

        if (len == 0 || len > 63 || (size_t) (out - buf) + len + 2 > bufsz)
            return -1;
        *out++ = (unsigned char) len;
        memcpy(out, p, len);
        out += len;
        if (!dot)
            break;
        p = dot + 1;
    }
    if ((size_t) (out - buf) + 1 > bufsz)
        return -1;
    *out++ = 0;
    return (int) (out - buf);
}

static unsigned dns_u16(const unsigned char *p)
{
    return ((unsigned) p[0] << 8) | p[1];
}

static int read_dns_server(char *host, size_t hostsz, char *port, size_t portsz)
{
    char line[80];
    /* ipc-send: utils -> roottask-core,lkl-netd */
    int fd = open("/net/dns", O_RDONLY);
    ssize_t n;
    char *p;
    char *sp;

    if (fd < 0)
        return -1;
    n = read(fd, line, sizeof(line) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    line[n] = '\0';
    if (strncmp(line, "nameserver ", 11))
        return -1;
    p = line + 11;
    sp = strchr(p, ' ');
    if (!sp)
        return -1;
    *sp++ = '\0';
    trim_newline(sp);
    snprintf(host, hostsz, "%s", p);
    snprintf(port, portsz, "%s", sp);
    return 0;
}

static int dns_lookup_a(const char *name, char *addr, size_t addrsz)
{
    unsigned char q[256] = {
        [0] = 0x12,
        [1] = 0x34,
        [2] = 0x01,
        [5] = 0x01,
    };
    unsigned char r[512];
    char host[32];
    char port[8];
    int qn;
    int rn;
    size_t off;
    unsigned an;

    if (read_dns_server(host, sizeof(host), port, sizeof(port)) != 0) {
        fprintf(stderr, "nslookup: /net/dns unavailable\n");
        return -1;
    }
    qn = dns_name(q + 12, sizeof(q) - 16, name);
    if (qn < 0) {
        fprintf(stderr, "nslookup: bad name\n");
        return -1;
    }
    off = 12 + (size_t) qn;
    q[off + 1] = 1;
    q[off + 3] = 1;
    rn = net_udp_exchange(host, port, q, off + 4, r, sizeof(r));
    if (rn < 12 || r[0] != 0x12 || r[1] != 0x34) {
        fprintf(stderr, "nslookup: no response\n");
        return -1;
    }
    an = dns_u16(r + 6);
    off += 4;
    for (unsigned i = 0; i < an && off + 12 <= (size_t) rn; i++) {
        unsigned type;
        unsigned len;

        if ((r[off] & 0xc0) == 0xc0)
            off += 2;
        else {
            while (off < (size_t) rn && r[off] != 0)
                off += (size_t) r[off] + 1;
            off++;
        }
        if (off + 10 > (size_t) rn)
            break;
        type = dns_u16(r + off);
        len = dns_u16(r + off + 8);
        off += 10;
        if (off + len > (size_t) rn)
            break;
        if (type == 1 && len == 4) {
            snprintf(addr, addrsz, "%u.%u.%u.%u", r[off], r[off + 1],
                     r[off + 2], r[off + 3]);
            return 0;
        }
        off += len;
    }
    fprintf(stderr, "nslookup: no A record\n");
    return -1;
}

static int applet_nslookup(int argc, char **argv)
{
    char addr[32];

    if (argc == 4 && !strcmp(argv[1], "--expect")) {
        if (dns_lookup_a(argv[2], addr, sizeof(addr)) != 0)
            return 1;
        printf("%s %s\n", argv[2], addr);
        if (strcmp(addr, argv[3]) != 0) {
            fprintf(stderr, "nslookup: expected %s, got %s\n", argv[3], addr);
            return 1;
        }
        return 0;
    }
    if (argc != 2) {
        fprintf(stderr, "usage: nslookup [--expect] HOST [ADDR]\n");
        return 1;
    }
    if (dns_lookup_a(argv[1], addr, sizeof(addr)) != 0)
        return 1;
    printf("%s %s\n", argv[1], addr);
    return 0;
}

static int applet_host(int argc, char **argv)
{
    char addr[32];

    if (argc == 4 && !strcmp(argv[1], "--expect")) {
        if (dns_lookup_a(argv[2], addr, sizeof(addr)) != 0)
            return 1;
        printf("%s has address %s\n", argv[2], addr);
        if (strcmp(addr, argv[3]) != 0) {
            fprintf(stderr, "host: expected %s, got %s\n", argv[3], addr);
            return 1;
        }
        return 0;
    }
    if (argc != 2) {
        fprintf(stderr, "usage: host [--expect] NAME [ADDR]\n");
        return 1;
    }
    if (dns_lookup_a(argv[1], addr, sizeof(addr)) != 0)
        return 1;
    printf("%s has address %s\n", argv[1], addr);
    return 0;
}

static int ping_once(const char *host,
                     long timeout,
                     long seq,
                     int expect_fail,
                     int expect_revoke)
{
    char line[48];
    char addr[32];
    const char *target = host;
    char reply[80];
    int fd;
    size_t len;
    uint64_t start_ns = 0;
    uint64_t end_ns = 0;
    long elapsed_us;
    long bytes;
    long ttl;
    char from[32];
    ssize_t n;
    int rc;

    if (!expect_fail && !expect_revoke &&
        !(target = resolve_host(host, addr, sizeof(addr))))
        return 1;
    if (snprintf(line, sizeof(line), "%s %ld\n", target, timeout) >=
        (int) sizeof(line)) {
        fprintf(stderr, "ping: host too long\n");
        return 1;
    }
    /* ipc-send: utils -> roottask-core,lkl-netd */
    fd = open("/net/ping", O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "ping: /net/ping: %s\n", strerror(errno));
        if (errno == ENOENT)
            fputs("ping: start /sbin/lkl-netd --serve-net first\n", stderr);
        return 1;
    }
    len = strlen(line);
    (void) __clock_time(CLOCK_MONOTONIC, NULL, &start_ns);
    if (write(fd, line, len) != (ssize_t) len) {
        if (expect_revoke) {
            close(fd);
            return 0;
        }
        if (expect_fail && errno == EIO) {
            close(fd);
            return 0;
        }
        if (errno == EIO)
            fprintf(stderr, "ping: %s: no response\n", host);
        else
            fprintf(stderr, "ping: %s: %s\n", host, strerror(errno));
        close(fd);
        return 1;
    }
    if (expect_fail) {
        fprintf(stderr, "ping: %s unexpectedly succeeded\n", host);
        close(fd);
        return 1;
    }
    if (expect_revoke) {
        fprintf(stderr, "ping: %s did not revoke\n", host);
        close(fd);
        return 1;
    }
    n = read(fd, reply, sizeof(reply) - 1);
    (void) __clock_time(CLOCK_MONOTONIC, NULL, &end_ns);
    if (n <= 0) {
        if (n == 0)
            errno = EIO;
        fprintf(stderr, "ping: %s: %s\n", host, strerror(errno));
        close(fd);
        return 1;
    }
    reply[n] = '\0';
    char *p = reply;
    char *parse_end;

    errno = 0;
    bytes = strtol(p, &parse_end, 10);
    if (errno != 0 || parse_end == p || *parse_end != ' ') {
        fprintf(stderr, "ping: %s: bad reply\n", host);
        close(fd);
        return 1;
    }
    p = parse_end + 1;
    errno = 0;
    ttl = strtol(p, &parse_end, 10);
    if (errno != 0 || parse_end == p || *parse_end != ' ') {
        fprintf(stderr, "ping: %s: bad reply\n", host);
        close(fd);
        return 1;
    }
    p = parse_end + 1;
    trim_newline(p);
    if (strlen(p) >= sizeof(from)) {
        fprintf(stderr, "ping: %s: bad reply\n", host);
        close(fd);
        return 1;
    }
    snprintf(from, sizeof(from), "%s", p);
    elapsed_us = end_ns >= start_ns ? (long) ((end_ns - start_ns) / 1000U) : 0;
    printf("%ld bytes from %s: icmp_seq=%ld ttl=%ld time=%ld.%03ld ms\n", bytes,
           from, seq, ttl, elapsed_us / 1000L, elapsed_us % 1000L);
    rc = 0;
    close(fd);
    return rc;
}

/* ping -X N or -XN at argv[*arg], N from 1 to max: 1 with *value and *arg past
 * it; 0 when argv[*arg] is another option, or when N is missing or out of
 * range, which then leaves *arg on it.
 */
static int ping_opt(int argc,
                    char **argv,
                    int *arg,
                    char flag,
                    long max,
                    long *value)
{
    const char *o = argv[*arg];
    const char *text;
    long v;
    int next = *arg + 1;

    if (o[0] != '-' || o[1] != flag)
        return 0;
    if (o[2] != '\0') {
        text = o + 2;
    } else if (next < argc) {
        text = argv[next++];
    } else {
        return 0;
    }
    if (parse_positive(text, &v) != 0 || v == 0 || v > max)
        return 0;
    *value = v;
    *arg = next;
    return 1;
}

static int applet_ping(int argc, char **argv)
{
    long count = 3;
    long timeout = 3;
    int expect_fail = 0;
    int expect_revoke = 0;
    int arg = 1;
    int rc = 0;

    if (argc == 3 && !strcmp(argv[1], "--expect-fail")) {
        expect_fail = 1;
        arg = 2;
    } else if (argc == 3 && !strcmp(argv[1], "--expect-revoke")) {
        expect_revoke = 1;
        arg = 2;
    } else {
        while (arg < argc && argv[arg][0] == '-') {
            if (!strcmp(argv[arg], "-4")) {
                arg++;
            } else if (ping_opt(argc, argv, &arg, 'c', LONG_MAX, &count) ||
                       ping_opt(argc, argv, &arg, 'W', 30, &timeout)) {
                continue;
            } else {
                goto usage;
            }
        }
    }
    if (argc != arg + 1)
        goto usage;
    if (!expect_fail && !expect_revoke)
        printf("PING %s (%s): 56 data bytes\n", argv[arg], argv[arg]);
    for (long seq = 0; seq < count; seq++) {
        rc = ping_once(argv[arg], timeout, seq, expect_fail, expect_revoke);
        if (rc != 0 || expect_fail || expect_revoke)
            break;
        if (seq + 1 < count)
            sleep(1);
    }
    return rc;

usage:
    fprintf(stderr, "usage: ping [-4] [-c COUNT] [-W SEC] HOST\n");
    return 1;
}

static int decode_escape_text(const char *src, char *dst, size_t dstsz)
{
    size_t out = 0;

    while (*src != '\0') {
        char c = *src++;

        if (out == dstsz)
            return -1;
        if (c == '\\') {
            c = *src++;
            switch (c) {
            case '0':
                c = '\0';
                break;
            case 'n':
                c = '\n';
                break;
            case 'r':
                c = '\r';
                break;
            case 't':
                c = '\t';
                break;
            case '\\':
                c = '\\';
                break;
            case '\0':
                return -1;
            default:
                break;
            }
        }
        dst[out++] = c;
    }
    return (int) out;
}

static int applet_nc(int argc, char **argv)
{
    char ctl[80];
    char id[8];
    char out[512];
    char rx[512];
    char expect[512];
    const char *expect_text = NULL;
    const char *proto = "tcp";
    int arg = 1;
    int udp = 0;
    int data_fd;
    int len = 0;
    int rc = 1;
    ssize_t n = -1;

    if (argc == 2 && !strcmp(argv[1], "--probe-clones"))
        return net_probe_clones("tcp") || net_probe_clones("udp");
    if (argc == 2 && !strcmp(argv[1], "--probe-owners"))
        return net_probe_owner("tcp") || net_probe_owner("udp");
    if (argc == 2 && !strcmp(argv[1], "--probe-stale-clones"))
        return net_probe_stale_clone("tcp") || net_probe_stale_clone("udp");
    if (argc == 3 && !strcmp(argv[1], "--leak-clone"))
        return net_leak_clone(argv[2]);
    if (argc == 4 && !strcmp(argv[1], "--try-owner"))
        return net_try_owner(argv[2], argv[3]);

    if (argc > 1 && !strcmp(argv[1], "-u")) {
        proto = "udp";
        arg = 2;
        udp = 1;
    }
    if (!udp && argc >= arg + 3 && !strcmp(argv[arg + 2], "--http-get")) {
        bool require_content_length = false;

        if (argc == arg + 4 &&
            !strcmp(argv[arg + 3], "--require-content-length"))
            require_content_length = true;
        else if (argc != arg + 3) {
            fprintf(
                stderr,
                "usage: nc HOST PORT --http-get [--require-content-length]\n");
            return 1;
        }
        return fetch_http("nc", argv[arg], argv[arg + 1], "/",
                          require_content_length);
    }
    if (udp && argc == arg + 5 && !strcmp(argv[arg + 3], "--expect")) {
        expect_text = argv[arg + 4];
    } else if (argc != arg + 3) {
        fprintf(stderr,
                "usage: nc [-u] HOST PORT TEXT [--expect TEXT]|--http-get "
                "[--require-content-length]|--probe-owners\n");
        return 1;
    }
    if (net_clone_id("nc", proto, id, sizeof(id)) != 0)
        return 1;

    /* Past the clone every exit goes through done_id: so the netd connection
     * slot (only NETD_SLOTS exist) is always released, not leaked on error.
     */
    data_fd = net_dial("nc", proto, id, argv[arg], argv[arg + 1]);
    if (data_fd < 0)
        goto done_id;
    len = decode_escape_text(argv[arg + 2], out, sizeof(out));
    if (len < 0) {
        fprintf(stderr, "nc: text too long or malformed escape\n");
        goto done_fd;
    }
    if ((size_t) len >= sizeof(out)) {
        fprintf(stderr, "nc: text too long\n");
        goto done_fd;
    }
    if (write(data_fd, out, (size_t) len) != len) {
        fprintf(stderr, "nc: write: %s\n", strerror(errno));
        goto done_fd;
    }
    if (udp) {
        n = net_udp_read(data_fd, rx, sizeof(rx));
        if (n <= 0) {
            if (n == 0)
                errno = EIO;
            fprintf(stderr, "nc: read: %s\n", strerror(errno));
            goto done_fd;
        }
        if (write_all("nc", rx, (size_t) n) != 0)
            goto done_fd;
        if (expect_text) {
            int expect_len =
                decode_escape_text(expect_text, expect, sizeof(expect));

            if (expect_len < 0 || n != expect_len ||
                memcmp(rx, expect, (size_t) expect_len) != 0) {
                fprintf(stderr, "nc: unexpected UDP payload\n");
                goto done_fd;
            }
        }
        rc = 0;
        goto done_fd;
    }
    snprintf(ctl, sizeof(ctl), "/net/%s/%s/data", proto, id);
    n = copy_fd(data_fd, STDOUT_FILENO, ctl);
    rc = n != 0;
done_fd:
    close(data_fd);
done_id:
    net_close_id(proto, id);
    return rc;
}

static int applet_ifconfig(int argc, char **argv)
{
    (void) argv;
    if (argc != 1) {
        fprintf(stderr, "usage: ifconfig\n");
        return 1;
    }
    return print_file("ifconfig", "/net/ipifc");
}

static int applet_ip(int argc, char **argv)
{
    if (argc == 1 || !strcmp(argv[1], "addr") || !strcmp(argv[1], "link")) {
        if (argc > 2) {
            fprintf(stderr, "usage: ip [addr|route|link]\n");
            return 1;
        }
        return print_file("ip", "/net/ipifc");
    }
    if (!strcmp(argv[1], "route")) {
        if (argc > 2) {
            fprintf(stderr, "usage: ip [addr|route|link]\n");
            return 1;
        }
        return print_file("ip", "/net/route");
    }
    fprintf(stderr, "usage: ip [addr|route|link]\n");
    return 1;
}

static int applet_route(int argc, char **argv)
{
    (void) argv;
    if (argc != 1) {
        fprintf(stderr, "usage: route\n");
        return 1;
    }
    return print_file("route", "/net/route");
}

static int netstat_routes(bool numeric)
{
    char buf[128];
    char gwstr[16];
    char netstr[16];
    unsigned gw[4];
    const char *p;
    int fd;
    int n;

    /* ipc-send: utils -> roottask-core,lkl-netd */
    fd = open("/net/route", O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "netstat: /net/route: %s\n", strerror(errno));
        if (errno == ENOENT)
            fprintf(stderr,
                    "netstat: start /sbin/lkl-netd --serve-net first\n");
        return 1;
    }
    n = (int) read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n < 0)
        n = 0;
    buf[n] = '\0';

    puts("Kernel IP routing table");
    puts(
        "Destination     Gateway         Genmask         "
        "Flags   MSS Window  irtt Iface");

    /* lkl-netd publishes a single "default A.B.C.D" line. Without it there is
     * nothing to show, matching BusyBox's empty routing table. Parse the four
     * octets by hand — this libc has no scanf family.
     */
    if (strncmp(buf, "default ", 8))
        return 0;
    p = buf + 8;
    for (int i = 0; i < 4; i++) {
        char *end;
        unsigned long v = strtoul(p, &end, 10);

        if (end == p || v > 255)
            return 0;
        gw[i] = (unsigned) v;
        p = end;
        if (i < 3) {
            if (*p != '.')
                return 0;
            p++;
        }
    }

    snprintf(gwstr, sizeof(gwstr), "%u.%u.%u.%u", gw[0], gw[1], gw[2], gw[3]);

    /* lkl-netd hands out a /24 slirp subnet, so mask the gateway to derive the
     * on-link network. Read /net/ipifc if the prefix ever varies.
     */
    snprintf(netstr, sizeof(netstr), "%u.%u.%u.0", gw[0], gw[1], gw[2]);

    printf("%-16s%-16s%-16s%-6s%5d %-6d%6d %s\n",
           numeric ? "0.0.0.0" : "default", gwstr, "0.0.0.0", "UG", 0, 0, 0,
           "eth0");
    printf("%-16s%-16s%-16s%-6s%5d %-6d%6d %s\n", netstr,
           numeric ? "0.0.0.0" : "*", "255.255.255.0", "U", 0, 0, 0, "eth0");
    return 0;
}

static int applet_netstat(int argc, char **argv)
{
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "-r")))
        return netstat_routes(false);
    if (argc == 2 && (!strcmp(argv[1], "-rn") || !strcmp(argv[1], "-n")))
        return netstat_routes(true);
    if (argc == 2 && !strcmp(argv[1], "-l")) {
        puts("Proto Local Address");
        puts("tcp   /net/tcp/clone");
        puts("udp   /net/udp/clone");
        return 0;
    }
    fprintf(stderr, "usage: netstat [-rn|-l]\n");
    return 1;
}


static int applet_clear(int argc, char **argv)
{
    (void) argv;
    if (argc != 1) {
        fprintf(stderr, "usage: clear\n");
        return 1;
    }
    fputs("\033[H\033[J", stdout);
    return 0;
}

static int applet_cp(int argc, char **argv)
{
    struct stat src_st;
    struct stat dst_st;
    int in;
    int out;
    int rc;

    if (argc != 3) {
        fprintf(stderr, "usage: cp SRC DST\n");
        return 1;
    }

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    in = open(argv[1], O_RDONLY);
    if (in < 0) {
        fprintf(stderr, "cp: %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    if (fstat(in, &src_st) < 0) {
        fprintf(stderr, "cp: %s: %s\n", argv[1], strerror(errno));
        close(in);
        return 1;
    }
    if (stat(argv[2], &dst_st) == 0) {
        if (src_st.st_dev == dst_st.st_dev && src_st.st_ino == dst_st.st_ino) {
            fprintf(stderr, "cp: '%s' and '%s' are the same file\n", argv[1],
                    argv[2]);
            close(in);
            return 1;
        }
    } else if (errno != ENOENT) {
        fprintf(stderr, "cp: %s: %s\n", argv[2], strerror(errno));
        close(in);
        return 1;
    }

    /* ipc-send: utils ->
     * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
     */
    out = open(argv[2], O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) {
        fprintf(stderr, "cp: %s: %s\n", argv[2], strerror(errno));
        close(in);
        return 1;
    }
    rc = copy_fd(in, out, argv[1]) != 0;
    close(out);
    close(in);
    return rc;
}

static int applet_less(int argc, char **argv)
{
    return stream_files("less", argc, argv);
}

static int applet_more(int argc, char **argv)
{
    return stream_files("more", argc, argv);
}

static int applet_mv(int argc, char **argv)
{
    int rc;

    if (argc != 3) {
        fprintf(stderr, "usage: mv SRC DST\n");
        return 1;
    }

    /* A rename within one filesystem is atomic. Copy and unlink only when the
     * names are on different servers or the server has no rename.
     */
    if (rename(argv[1], argv[2]) == 0)
        return 0;
    if (errno != EXDEV && errno != ENOSYS) {
        fprintf(stderr, "mv: %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    rc = applet_cp(argc, argv);
    if (rc != 0)
        return rc;
    if (unlink(argv[1]) != 0) {
        fprintf(stderr, "mv: %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    return 0;
}

static int applet_date(int argc, char **argv)
{
    time_t now;
    char buf[64];

    (void) argv;
    if (argc != 1) {
        fprintf(stderr, "usage: date\n");
        return 1;
    }
    now = time(NULL);
    if (strftime(buf, sizeof(buf), "%a %b %d %H:%M:%S UTC %Y", gmtime(&now)) ==
        0)
        return 1;
    puts(buf);
    return 0;
}

static unsigned long long df_kbytes(unsigned long long blocks,
                                    unsigned long frsize)
{
    return (blocks * (unsigned long long) frsize) / 1024ULL;
}

static int applet_df(int argc, char **argv)
{
    int rc = 0;

    if (argc < 2) {
        fprintf(stderr, "usage: df PATH ...\n");
        return 1;
    }
    puts("Filesystem 1K-blocks Used Available Mounted-on");
    for (int i = 1; i < argc; i++) {
        struct statvfs stv;
        unsigned long frsize;
        unsigned long long blocks;
        unsigned long long free_blocks;

        /* ipc-send: utils ->
         * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
         */
        int fd = open(argv[i], O_RDONLY);

        if (fd < 0) {
            fprintf(stderr, "df: %s: %s\n", argv[i], strerror(errno));
            rc = 1;
            continue;
        }
        int st = devctl(fd, DEVCTL_STATVFS, &stv, sizeof(stv), NULL);

        if (st != EOK) {
            /* devctl returns the error code directly; errno is untouched. */
            fprintf(stderr, "df: %s: %s\n", argv[i], strerror(st));
            close(fd);
            rc = 1;
            continue;
        }
        close(fd);
        frsize = stv.f_frsize != 0 ? stv.f_frsize : stv.f_bsize;
        blocks = (unsigned long long) stv.f_blocks;
        free_blocks = (unsigned long long) stv.f_bfree;
        /* A buggy server can report f_bfree > f_blocks; don't underflow. */
        printf(
            "%-10s %9llu %4llu %9llu %s\n",
            stv.f_basetype[0] != '\0' ? stv.f_basetype : "fs",
            df_kbytes(blocks, frsize),
            df_kbytes(blocks > free_blocks ? blocks - free_blocks : 0, frsize),
            df_kbytes((unsigned long long) stv.f_bavail, frsize), argv[i]);
    }
    return rc;
}

static int applet_dirname(int argc, char **argv)
{
    char *slash;

    if (argc != 2) {
        fprintf(stderr, "usage: dirname PATH\n");
        return 1;
    }
    slash = strrchr(argv[1], '/');
    if (!slash) {
        puts(".");
        return 0;
    }
    while (slash > argv[1] && slash[-1] == '/')
        slash--;
    if (slash == argv[1]) {
        puts("/");
        return 0;
    }
    *slash = '\0';
    puts(argv[1]);
    return 0;
}

static int applet_echo(int argc, char **argv)
{
    int newline = 1;
    int first = 1;

    if (argc > 1 && !strcmp(argv[1], "-n")) {
        newline = 0;
        first = 2;
    }
    for (int i = first; i < argc; i++)
        printf("%s%s", i == first ? "" : " ", argv[i]);
    if (newline)
        putchar('\n');
    return 0;
}

static int applet_env(int argc, char **argv)
{
    int arg = 1;

    while (arg < argc && strchr(argv[arg], '=')) {
        char *tmp = strdup(argv[arg]);
        char *eq;

        if (!tmp)
            return 1;
        eq = strchr(tmp, '=');
        *eq++ = '\0';
        if (setenv(tmp, eq, 1) != 0) {
            fprintf(stderr, "env: %s: %s\n", tmp, strerror(errno));
            free(tmp);
            return 1;
        }
        free(tmp);
        arg++;
    }
    if (arg < argc) {
        pid_t pid;
        int status;
        int err;

        err = posix_spawnp(&pid, argv[arg], NULL, NULL, &argv[arg], NULL);
        if (err != EOK) {
            fprintf(stderr, "env: %s: %s\n", argv[arg], strerror(err));
            return 127;
        }
        if (waitpid(pid, &status, 0) < 0)
            return 1;
        return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    }
    for (char **ep = toolbox_environ(); ep && *ep; ep++)
        puts(*ep);
    return 0;
}

static int applet_not(int argc, char **argv)
{
    pid_t pid;
    int status;
    int err;

    if (argc < 2) {
        fprintf(stderr, "usage: not COMMAND [ARG ...]\n");
        return 1;
    }
    err = posix_spawnp(&pid, argv[1], NULL, NULL, &argv[1], NULL);
    if (err != EOK) {
        fprintf(stderr, "not: %s: %s\n", argv[1], strerror(err));
        return 1;
    }
    if (waitpid(pid, &status, 0) < 0) {
        fprintf(stderr, "not: waitpid: %s\n", strerror(errno));
        return 1;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return 1;
    return 0;
}

static int applet_false(int argc, char **argv)
{
    (void) argc;
    (void) argv;
    return 1;
}

static int applet_help(int argc, char **argv)
{
    const struct toolbox_applet *ap;

    if (argc > 2) {
        fprintf(stderr, "usage: help [APPLET]\n");
        return 1;
    }
    if (argc == 2) {
        ap = find_applet(argv[1]);
        if (!ap) {
            fprintf(stderr, "help: unknown applet '%s'\n", argv[1]);
            return 1;
        }
        printf("usage: %s\n", ap->usage);
        return 0;
    }
    usage_all(stdout);
    return 0;
}

static int applet_head(int argc, char **argv)
{
    long lines = 10;
    int arg = 1;
    int rc = 0;

    if (argc > 2 && !strcmp(argv[1], "-n")) {
        if (parse_positive(argv[2], &lines) != 0) {
            fprintf(stderr, "head: invalid line count '%s'\n", argv[2]);
            return 1;
        }
        arg = 3;
    }
    if (arg == argc)
        argv[--arg] = "-";

    char *buf = NULL;
    size_t cap = 0;

    for (int i = arg; i < argc; i++) {
        FILE *fp = open_input("head", argv[i]);
        long n = 0, got = -1;

        if (!fp) {
            rc = 1;
            continue;
        }
        while (n < lines && (got = read_line(fp, &buf, &cap)) >= 0) {
            fputs(buf, stdout);
            n++;
        }
        if (got == -2) {
            fprintf(stderr, "head: no memory\n");
            rc = 1;
        }
        close_input(fp);
    }
    free(buf);
    return rc;
}

static int applet_ls(int argc, char **argv)
{
    int all_mode = 0;
    int long_mode = 0;
    int arg = 1;
    int rc = 0;

    for (; arg < argc && argv[arg][0] == '-' && argv[arg][1] != '\0'; arg++) {
        const char *p = argv[arg] + 1;
        while (*p != '\0') {
            if (*p == 'a')
                all_mode = 1;
            else if (*p == 'l')
                long_mode = 1;
            else {
                fprintf(stderr, "usage: ls [-la] [PATH ...]\n");
                return 1;
            }
            p++;
        }
    }
    if (arg == argc)
        return ls_one(".", all_mode, long_mode);
    for (int i = arg; i < argc; i++)
        rc |= ls_one(argv[i], all_mode, long_mode);
    return rc;
}

static int applet_stat(int argc, char **argv)
{
    int rc = 0;

    if (argc < 2) {
        fprintf(stderr, "usage: stat FILE ...\n");
        return 1;
    }
    for (int i = 1; i < argc; i++) {
        struct stat st;
        char mode[11];

        if (stat(argv[i], &st) < 0) {
            fprintf(stderr, "stat: %s: %s\n", argv[i], strerror(errno));
            rc = 1;
            continue;
        }
        mode_string(st.st_mode, mode);
        printf("%s: size=%lld mode=%s inode=%llu links=%llu\n", argv[i],
               (long long) st.st_size, mode, (unsigned long long) st.st_ino,
               (unsigned long long) st.st_nlink);
    }
    return rc;
}

static int applet_test(int argc, char **argv)
{
    if (argc == 2)
        return argv[1][0] == '\0';
    if (argc == 3 && !strcmp(argv[1], "-n"))
        return argv[2][0] == '\0';
    if (argc == 4 && !strcmp(argv[2], "="))
        return strcmp(argv[1], argv[3]) != 0;
    if (argc == 4 && !strcmp(argv[2], "!="))
        return !strcmp(argv[1], argv[3]);
    return 1;
}

static int applet_sync(int argc, char **argv)
{
    int rc = 0;

    if (argc == 1) {
        sync();
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        /* ipc-send: utils ->
         * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
         */
        int fd = open(argv[i], O_RDONLY);

        if (fd < 0) {
            fprintf(stderr, "sync: %s: %s\n", argv[i], strerror(errno));
            rc = 1;
            continue;
        }
        if (fsync(fd) != 0 || fdatasync(fd) != 0) {
            fprintf(stderr, "sync: %s: %s\n", argv[i], strerror(errno));
            rc = 1;
        }
        close(fd);
    }
    return rc;
}

static bool nvmestat_print(int fd, const char *dev)
{
    struct nvme_cache_stats s;
    int err = devctl(fd, DEVCTL_NVME_CACHE_STATS, &s, sizeof s, NULL);

    if (err != EOK) {
        fprintf(stderr, "nvmestat: %s: %s\n", dev, strerror(err));
        return false;
    }
    printf("nvmestat: vwc=%u flushes=%llu errors=%llu\n", s.vwc,
           (unsigned long long) s.flushes, (unsigned long long) s.flush_errors);
    fflush(stdout);
    return true;
}

/* Print a dev-nvme node's write cache counters; with -f, fsync() it once
 * between two prints.
 */
static int applet_nvmestat(int argc, char **argv)
{
    bool flush = argc == 3 && !strcmp(argv[1], "-f");
    const char *dev;
    int fd, rc = 1;

    if (argc != 2 + flush) {
        fprintf(stderr, "usage: nvmestat [-f] DEVICE\n");
        return 1;
    }
    dev = argv[argc - 1];
    /* ipc-send: utils -> roottask-fsio,dev-nvme */
    fd = open(dev, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "nvmestat: %s: %s\n", dev, strerror(errno));
        return 1;
    }
    if (!nvmestat_print(fd, dev))
        goto out;
    rc = 0;
    if (flush) {
        rc = fsync(fd) != 0;
        printf("nvmestat: fsync %s\n", rc ? strerror(errno) : "ok");
        if (!nvmestat_print(fd, dev))
            rc = 1;
    }
out:
    close(fd);
    return rc;
}

static int applet_id(int argc, char **argv)
{
    struct passwd *pw = NULL;
    uid_t uid;
    gid_t gid;

    if (argc > 2) {
        fprintf(stderr, "usage: id [USER]\n");
        return 1;
    }
    if (argc == 2) {
        pw = getpwnam(argv[1]);
        if (!pw) {
            fprintf(stderr, "id: %s: no such user\n", argv[1]);
            return 1;
        }
        uid = pw->pw_uid;
        gid = pw->pw_gid;
    } else {
        uid = getuid();
        gid = getgid();
        pw = getpwuid(uid);
    }
    printf("uid=%u", (unsigned) uid);
    if (pw)
        printf("(%s)", pw->pw_name);
    printf(" gid=%u\n", (unsigned) gid);
    return 0;
}

static int applet_ps(int argc, char **argv)
{
    struct proc_row *rows = NULL;
    size_t count = 0;

    (void) argv;
    if (argc != 1) {
        fprintf(stderr, "usage: ps\n");
        return 1;
    }
    if (collect_procs(&rows, &count) != 0) {
        fprintf(stderr, "ps: %s\n", strerror(errno));
        return 1;
    }
    print_ps_rows(rows, count);
    free(rows);
    return 0;
}

static int applet_printenv(int argc, char **argv)
{
    int rc = 0;

    if (argc == 1) {
        for (char **ep = toolbox_environ(); ep && *ep; ep++)
            puts(*ep);
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        const char *v = getenv(argv[i]);

        if (v) {
            puts(v);
        } else {
            rc = 1;
        }
    }
    return rc;
}

static int applet_pwd(int argc, char **argv)
{
    char *cwd;

    (void) argv;
    if (argc != 1) {
        fprintf(stderr, "usage: pwd\n");
        return 1;
    }
    cwd = getcwd(NULL, 0);
    if (!cwd) {
        fprintf(stderr, "pwd: %s\n", strerror(errno));
        return 1;
    }
    puts(cwd);
    free(cwd);
    return 0;
}

static int applet_rm(int argc, char **argv)
{
    int rc = 0;

    if (argc < 2) {
        fprintf(stderr, "usage: rm FILE ...\n");
        return 1;
    }
    for (int i = 1; i < argc; i++) {
        if (unlink(argv[i]) != 0) {
            fprintf(stderr, "rm: %s: %s\n", argv[i], strerror(errno));
            rc = 1;
        }
    }
    return rc;
}

static int applet_seq(int argc, char **argv)
{
    long first = 1;
    long inc = 1;
    long last;
    char *end;

    if (argc < 2 || argc > 4) {
        fprintf(stderr, "usage: seq [FIRST [INCREMENT]] LAST\n");
        return 1;
    }
    errno = 0; /* catch out-of-range operands from any strtol below */
    if (argc == 2) {
        last = strtol(argv[1], &end, 10);
    } else if (argc == 3) {
        first = strtol(argv[1], &end, 10);
        if (*end != '\0')
            goto bad;
        last = strtol(argv[2], &end, 10);
    } else {
        first = strtol(argv[1], &end, 10);
        if (*end != '\0')
            goto bad;
        inc = strtol(argv[2], &end, 10);
        if (*end != '\0' || inc == 0)
            goto bad;
        last = strtol(argv[3], &end, 10);
    }
    if (*end != '\0' || errno != 0)
        goto bad;
    for (long v = first;;) {
        if (inc > 0 ? v > last : v < last)
            break;
        printf("%ld\n", v);
        long next;
        if (__builtin_add_overflow(v, inc, &next))
            break; /* stop before signed overflow wraps the counter */
        v = next;
    }
    return 0;

bad:
    fprintf(stderr, "seq: invalid number\n");
    return 1;
}

static int applet_shutdown(int argc, char **argv)
{
    sys_cmd_t msg;
    int reboot = 0;
    int nosync = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h"))
            reboot = 0;
        else if (!strcmp(argv[i], "-r"))
            reboot = 1;
        else if (!strcmp(argv[i], "-n"))
            nosync = 1;
        else {
            fprintf(stderr, "usage: shutdown [-h | -r] [-n]\n");
            return 1;
        }
    }

    memset(&msg, 0, sizeof(msg));
    msg.i.type = _SYS_CMD;
    msg.i.cmd = reboot ? _SYS_CMD_REBOOT : _SYS_CMD_SHUTDOWN;
    if (nosync)
        msg.i.flags = _SYS_CMD_FLAG_NOSYNC;
    printf("%s...\n", reboot ? "Rebooting" : "Shutting down");
    /* ipc-send: utils -> roottask-core */
    if (msg_sendnc(ROOTTASK_COID, &msg.i, sizeof(msg.i), NULL, 0) == -1) {
        fprintf(stderr, "shutdown: %s\n", strerror(errno));
        return 1;
    }
    return 0;
}

static int applet_sleep(int argc, char **argv)
{
    char *end;
    unsigned long seconds;

    if (argc != 2) {
        fprintf(stderr, "usage: sleep SECONDS\n");
        return 1;
    }
    errno = 0;
    seconds = strtoul(argv[1], &end, 10);
    if (errno != 0 || *end != '\0') {
        fprintf(stderr, "sleep: invalid seconds '%s'\n", argv[1]);
        return 1;
    }
    /* sleep() takes an unsigned: a longer wait goes in pieces. */
    while (seconds != 0) {
        unsigned piece = seconds > UINT_MAX ? UINT_MAX : (unsigned) seconds;

        seconds -= piece - sleep(piece);
    }
    return 0;
}

/* Print a control character the way stty does: ^C, or <undef> when disabled. */
static void stty_print_cc(const char *name, cc_t c)
{
    if (c == _POSIX_VDISABLE)
        printf("%s = <undef>; ", name);
    else if (c < ' ')
        printf("%s = ^%c; ", name, c + '@');
    else if (c == 0x7f)
        printf("%s = ^?; ", name);
    else
        printf("%s = %c; ", name, c);
}

/* stty — show or change the terminal on standard input. Only the settings that
 * decide job control and typing are changeable: isig (the INTR/QUIT/SUSP
 * characters raise signals), tostop (a background write stops with SIGTTOU),
 * icanon (input by lines) and echo.
 */
static int applet_stty(int argc, char **argv)
{
    struct termios t;
    int changed = 0, i;

    if (tcgetattr(STDIN_FILENO, &t) != 0) {
        fprintf(stderr, "stty: standard input: %s\n", strerror(errno));
        return 1;
    }
    for (i = 1; i < argc; i++) {
        tcflag_t bit;
        int on = argv[i][0] != '-';
        const char *name = on ? argv[i] : argv[i] + 1;

        if (!strcmp(argv[i], "-a"))
            continue; /* the settings are shown whenever none is changed */
        if (!strcmp(name, "isig")) {
            bit = ISIG;
        } else if (!strcmp(name, "tostop")) {
            bit = TOSTOP;
        } else if (!strcmp(name, "icanon")) {
            bit = ICANON;
        } else if (!strcmp(name, "echo")) {
            bit = ECHO;
        } else {
            fprintf(stderr, "stty: invalid argument '%s'\n", argv[i]);
            return 1;
        }
        changed = 1;
        if (on)
            t.c_lflag |= bit;
        else
            t.c_lflag &= ~bit;
    }
    if (!changed) {
        stty_print_cc("intr", t.c_cc[VINTR]);
        stty_print_cc("quit", t.c_cc[VQUIT]);
        stty_print_cc("susp", t.c_cc[VSUSP]);
        stty_print_cc("eof", t.c_cc[VEOF]);
        printf("\n%cisig %ctostop %cicanon %cecho\n",
               t.c_lflag & ISIG ? ' ' : '-', t.c_lflag & TOSTOP ? ' ' : '-',
               t.c_lflag & ICANON ? ' ' : '-', t.c_lflag & ECHO ? ' ' : '-');
    }
    if (changed && tcsetattr(STDIN_FILENO, TCSANOW, &t) != 0) {
        fprintf(stderr, "stty: standard input: %s\n", strerror(errno));
        return 1;
    }
    return 0;
}

static int applet_setconsole(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: setconsole DEVICE\n");
        return 1;
    }
    if (roottask_console_set(argv[1]) == -1) {
        fprintf(stderr, "setconsole: %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    return 0;
}

static int applet_crash(int argc, char **argv)
{
    volatile int *p = NULL;

    if (argc != 1) {
        fprintf(stderr, "usage: crash\n");
        return 1;
    }
    fprintf(stderr, "crash: dereferencing NULL...\n");
    fflush(stderr);
    *p = 0;
    return 1;
}

/* inject — drive the debug fault-injection private call. Always compiled (the
 * toolbox object must not change with the kernel config) but installed as
 * /bin/inject, with its own boot-manifest grant, only when the kernel is built
 * with CONFIG_DEBUG_INJECT; against any other kernel the call is unbound and
 * this prints ENOSYS.
 */
#include <sys/rtmux-core.h>
#include "../../kernel/include/private/priv-calls.h"
#include "../../kernel/include/private/inject.h"
#include "../../kernel/include/private/kstats.h"

/* The PRIO_SETTLE_STATS counter a "NAME MIN" command reads, or -1: deferred
 * settles in thread context, those on idle harts, idle holds begun, and settles
 * run while a hold was in progress.
 */
static int prio_settle_min_what(const char *name)
{
    static const char *const names[] = {[0] = "prio-settle-thread",
                                        [3] = "prio-settle-idle",
                                        [5] = "prio-settle-held",
                                        [6] = "prio-settle-hold-settles"};

    for (int i = 0; i < (int) (sizeof names / sizeof names[0]); i++)
        if (names[i] && !strcmp(name, names[i]))
            return i;
    return -1;
}

/* One byte of a site watcher's report on stdout, retried if interrupted. */
static bool watch_put(char c)
{
    ssize_t n;

    while ((n = write(STDOUT_FILENO, &c, 1)) < 0 && errno == EINTR)
        ;
    return n == 1;
}

/* Arm roottask to fail the next write-back of a modified file page as name says
 * ("off" disarms), or with query ask whether one took that arm: 0 on success or
 * if one did, 1 otherwise, 2 for an unknown name. The write-back is roottask's,
 * so this is its debug request rather than the kernel's.
 */
static int inject_msync(const char *name, bool query)
{
    static const char *const names[] = {
        [0] = "off",
        [PGRP_MSYNC_FAIL_MAP] = "map",
        [PGRP_MSYNC_FAIL_WRITE] = "write",
        [PGRP_MSYNC_FAIL_SHORT] = "short",
        [PGRP_MSYNC_FAIL_COLLECT] = "collect",
        [PGRP_MSYNC_FAIL_COLLECT_ALL] = "collect-all",
        [PGRP_MSYNC_FAIL_COLLECT_LOST] = "collect-lost",
    };
    struct _proc_jobctl msg;

    for (int i = query; i < (int) (sizeof names / sizeof names[0]); i++) {
        if (strcmp(name, names[i]))
            continue;
        memset(&msg, 0, sizeof msg);
        msg.type = _PROC_JOBCTL;
        msg.subtype = _PROC_JOBCTL_DEBUG;
        msg.arg = PGRP_DEBUG_MSYNC_FAIL;
        msg.arg2 = query ? -i : i;
        /* ipc-send: utils -> roottask-core */
        return msg_sendnc(ROOTTASK_COID, &msg, sizeof msg, NULL, 0) != 0;
    }
    return 2;
}

static int inject_call(unsigned op, uint64_t a0, uint64_t a1)
{
    struct kcall_args_debug_inject args = {.op = op, .arg0 = a0, .arg1 = a1};
    long rc = syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &args);

    if (rc != 0) {
        fprintf(stderr, "inject: call refused: %s\n",
                strerror((int) (rc < 0 ? -rc : rc)));
        return -1;
    }
    return args.ret;
}

/* The RCU-sched waits, summed over the online harts, that found a hart held in
 * a stall; with reset, cleared after the read.
 */
static int rcu_stall_waits_sum(bool reset)
{
    long harts = sysconf(_SC_NPROCESSORS_ONLN);
    int sum = 0;

    for (long h = 0; h < harts; h++) {
        int n = inject_call(INJECT_OP_RCU_STALL_WAITS, (uint64_t) h, reset);

        sum += n > 0 ? n : 0;
    }
    return sum;
}

/* One command to a site watcher whose site is held, from its stdin: 'z' clears
 * the grace-period wait counts and answers 'Z'; 'w' polls, without sleeping,
 * until a grace-period wait has found a held hart and answers 'W', or 'N' after
 * INJECT_SPIN_MAX_MS. The watcher is asked because it already runs: a process
 * spawned while a hart is held may itself wait for that hart.
 *
 * Returns false on the end of stdin or any other byte, which release the site.
 */
static bool watch_command(void)
{
    struct timespec t0, now;
    int waits;
    char cmd;
    ssize_t n;

    while ((n = read(STDIN_FILENO, &cmd, 1)) < 0 && errno == EINTR)
        ;
    if (n != 1 || (cmd != 'z' && cmd != 'w'))
        return false;
    if (cmd == 'z') {
        (void) rcu_stall_waits_sum(true);
        return watch_put('Z');
    }
    (void) clock_gettime(CLOCK_MONOTONIC, &t0);
    while (!(waits = rcu_stall_waits_sum(false))) {
        (void) sched_yield();
        (void) clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - t0.tv_sec) * 1000 +
                (now.tv_nsec - t0.tv_nsec) / 1000000 >=
            INJECT_SPIN_MAX_MS)
            break;
    }
    return watch_put(waits ? 'W' : 'N');
}

struct inject_arm_case {
    const char *name;
    unsigned op, site;
};

/* Print SCHED_STATS count which as name=N, reset to 0 by the read if reset; the
 * applet's exit status.
 */
static int inject_sched_stat(const char *name, unsigned which, bool reset)
{
    int rc = inject_call(INJECT_OP_SCHED_STATS, which, reset);

    if (rc >= 0)
        printf("%s=%d\n", name, rc);
    return rc >= 0 ? 0 : 1;
}

static int inject_parse_u64(const char *text, uint64_t *value)
{
    char *end;
    unsigned long long n;

    if (*text < '0' || *text > '9')
        return -1;
    errno = 0;
    n = strtoull(text, &end, 0);
    if (errno || *end)
        return -1;
    *value = (uint64_t) n;
    return 0;
}

/* Pack only after checking each half: otherwise an oversized duration can
 * silently change the target tid. Zero and values over the kernel's duration
 * limit still reach the kernel so its EINVAL contract can be tested.
 */
static int inject_tid_arm(unsigned op,
                          const char *pid_arg,
                          const char *tid_arg,
                          const char *ms_arg)
{
    uint64_t pid, tid, ms = INJECT_SPIN_MAX_MS;

    if (inject_parse_u64(pid_arg, &pid) || inject_parse_u64(tid_arg, &tid) ||
        (ms_arg && inject_parse_u64(ms_arg, &ms)) || tid > UINT32_MAX ||
        ms > UINT32_MAX)
        return 2;
    return inject_call(op, pid, tid << 32 | ms) == 0 ? 0 : 1;
}

/* The test uses a pid that cannot be a fixture process, and serializes all arms
 * and queries. ARM_QUERY is diagnostic, not an atomic snapshot.
 */
static int inject_check_stall_arm(const char *name)
{
    static const struct inject_arm_case cases[] = {
        {"ready", INJECT_OP_STALL_READY, STALL_READY},
        {"switch", INJECT_OP_STALL_SWITCH, STALL_SWITCH},
        {"timer-fire", INJECT_OP_STALL_TIMER_FIRE, STALL_TIMER_FIRE},
        {"steal", INJECT_OP_STALL_STEAL, STALL_STEAL},
        {"reprio", INJECT_OP_STALL_REPRIO, STALL_REPRIO},
        {"sched-set-free", INJECT_OP_STALL_SCHED_SET_FREE,
         STALL_SCHED_SET_FREE},
        {"reprio-lock", INJECT_OP_STALL_REPRIO_LOCK, STALL_REPRIO_LOCK},
        {"ready-link", INJECT_OP_STALL_READY_LINK, STALL_READY_LINK},
        {"sched-set", INJECT_OP_STALL_SCHED_SET, STALL_SCHED_SET},
        {"prio-settle", INJECT_OP_STALL_PRIO_SETTLE, STALL_PRIO_SETTLE},
        {"block", INJECT_OP_STALL_BLOCK, STALL_BLOCK},
        {"cap-peek", INJECT_OP_STALL_CAP_PEEK, STALL_CAP_PEEK},
        {"send-pick", INJECT_OP_STALL_SEND_PICK, STALL_SEND_PICK},
        {"imto-bounce", INJECT_OP_STALL_IMTO_BOUNCE, STALL_IMTO_BOUNCE},
        {"block-recheck", INJECT_OP_STALL_BLOCK_RECHECK, STALL_BLOCK_RECHECK},
        {"timeout-start", INJECT_OP_STALL_TIMEOUT_START, STALL_TIMEOUT_START},
        {"block-release", INJECT_OP_STALL_BLOCK_RELEASE, STALL_BLOCK_RELEASE},
        {"deferred-fire", INJECT_OP_STALL_DEFERRED_FIRE, STALL_DEFERRED_FIRE},
        {"imto-pending", INJECT_OP_STALL_IMTO_PENDING, STALL_IMTO_PENDING},
        {"stop-park", INJECT_OP_STALL_STOP_PARK, STALL_STOP_PARK},
        {"stop-parked", INJECT_OP_STALL_STOP_PARKED, STALL_STOP_PARKED},
        {"thread-cont", INJECT_OP_STALL_THREAD_CONT, STALL_THREAD_CONT},
    };
    const struct inject_arm_case *c = NULL;
    const uint64_t pid = INT32_MAX, first_tid = 1234, second_tid = 5678;
    struct kcall_args_debug_inject a;
    long result;

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        if (!strcmp(name, cases[i].name))
            c = &cases[i];
    if (!c)
        return 2;
    const struct {
        uint64_t site, reserved;
    } bad_queries[] = {
        {STALL_LOCK, 0},
        {STALL_SITES, 0},
        {UINT64_MAX, 0},
        {c->site, 1},
        {(1ULL << 32) | c->site, 0},
        {c->site, 1ULL << 32},
    };
    for (size_t i = 0; i < sizeof bad_queries / sizeof bad_queries[0]; i++) {
        a = (struct kcall_args_debug_inject) {.op = INJECT_OP_ARM_QUERY,
                                              .arg0 = bad_queries[i].site,
                                              .arg1 = bad_queries[i].reserved};
        if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) != 0 ||
            a.ret != -EINVAL || a.arg0 != bad_queries[i].site ||
            a.arg1 != bad_queries[i].reserved) {
            fprintf(stderr, "inject: %s invalid query %u failed\n", name,
                    (unsigned) i);
            return 1;
        }
    }
    a = (struct kcall_args_debug_inject) {
        .op = c->op,
        .arg0 = pid,
        .arg1 = first_tid << 32 | INJECT_SPIN_MAX_MS,
    };
    if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) != 0 ||
        inject_call(INJECT_OP_SITE_RELEASE, c->site, 0) != 0) {
        fprintf(stderr, "inject: %s baseline arm or release failed\n", name);
        return 1;
    }

    const struct {
        uint64_t pid, ms;
    } invalid[] = {
        {INT32_MAX + 1ULL, 1},
        {UINT64_MAX, 1},
        {(1ULL << 32) + INT32_MAX, 1},
        {INT32_MAX, 0},
        {INT32_MAX, INJECT_SPIN_MAX_MS + 1ULL},
        {INT32_MAX, UINT32_MAX},
        {INT32_MAX + 1ULL, 0},
    };
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; i++) {
        a = (struct kcall_args_debug_inject) {
            .op = c->op,
            .arg0 = invalid[i].pid,
            .arg1 = second_tid << 32 | invalid[i].ms,
        };
        result = syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a);
        if (result != EINVAL && result != -EINVAL) {
            fprintf(stderr, "inject: %s invalid case %u returned %ld\n", name,
                    (unsigned) i, result);
            return 1;
        }
        a = (struct kcall_args_debug_inject) {.op = INJECT_OP_ARM_QUERY,
                                              .arg0 = c->site};
        if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) != 0 || a.ret != 2 ||
            a.arg0 != pid || a.arg1 != (first_tid << 32 | INJECT_SPIN_MAX_MS)) {
            fprintf(stderr, "inject: %s invalid case %u changed arm state\n",
                    name, (unsigned) i);
            return 1;
        }
    }
    a = (struct kcall_args_debug_inject) {
        .op = c->op,
        .arg0 = pid,
        .arg1 = second_tid << 32 | 1,
    };
    if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) != 0) {
        fprintf(stderr, "inject: %s valid rearm failed\n", name);
        return 1;
    }
    a = (struct kcall_args_debug_inject) {.op = INJECT_OP_ARM_QUERY,
                                          .arg0 = c->site};
    if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) != 0 || a.ret != 0 ||
        a.arg0 != pid || a.arg1 != (second_tid << 32 | 1)) {
        fprintf(stderr, "inject: %s rearm state mismatch\n", name);
        return 1;
    }

    /* A rejected command that happens to use the existing values must not
     * silently re-arm: a re-arm would clear this release flag.
     */
    if (inject_call(INJECT_OP_SITE_RELEASE, c->site, 0) != 0)
        return 1;

    /* Exercise the real command dispatcher, not only the parser. Every
     * malformed argument must fail before it can replace the valid arm.
     */
    char command[40];
    snprintf(command, sizeof command, "stall-%s", name);
    bool fixed_ms = c->site == STALL_CAP_PEEK || c->site == STALL_SEND_PICK;
    const char *bad[] = {"4294967296", "-1", "1x", "", "18446744073709551616"};
    for (unsigned field = 2; field <= (fixed_ms ? 3u : 4u); field++) {
        for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
            /* 2^32 is a valid PID input; kernel PID validation covers it. */
            if (field == 2 && i == 0)
                continue;
            char *argv[] = {"inject", command, "2147483647", "5678", "1", NULL};
            argv[field] = (char *) bad[i];
            if (applet_inject(fixed_ms ? 4 : 5, argv) != 2) {
                fprintf(stderr,
                        "inject: %s accepted malformed field %u case %u\n",
                        name, field, (unsigned) i);
                return 1;
            }
            a = (struct kcall_args_debug_inject) {.op = INJECT_OP_ARM_QUERY,
                                                  .arg0 = c->site};
            if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) != 0 || a.ret != 2 ||
                a.arg0 != pid || a.arg1 != (second_tid << 32 | 1)) {
                fprintf(stderr, "inject: %s malformed field %u changed arm\n",
                        name, field);
                return 1;
            }
        }
    }
    const char *large_pid[] = {"4294967296", "6442450943"};
    for (size_t i = 0; i < sizeof large_pid / sizeof large_pid[0]; i++) {
        char *argv[] = {"inject", command, (char *) large_pid[i],
                        "5678",   "1",     NULL};
        if (applet_inject(fixed_ms ? 4 : 5, argv) != 1) {
            fprintf(stderr, "inject: %s accepted oversized pid case %u\n", name,
                    (unsigned) i);
            return 1;
        }
        a = (struct kcall_args_debug_inject) {.op = INJECT_OP_ARM_QUERY,
                                              .arg0 = c->site};
        if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) != 0 || a.ret != 2 ||
            a.arg0 != pid || a.arg1 != (second_tid << 32 | 1)) {
            fprintf(stderr, "inject: %s oversized pid changed arm\n", name);
            return 1;
        }
    }

    /* Check invalid arities for every command, including the optional block
     * duration and the two commands with a fixed duration.
     */
    char *arity_argv[] = {"inject", command, "2147483647", "5678",
                          "1",      "extra", NULL};
    int short_argc = fixed_ms || c->site == STALL_BLOCK ? 3 : 4;
    int long_argc = fixed_ms ? 5 : 6;
    if (applet_inject(short_argc, arity_argv) != 2 ||
        applet_inject(long_argc, arity_argv) != 2) {
        fprintf(stderr, "inject: %s accepted an invalid argument count\n",
                name);
        return 1;
    }
    a = (struct kcall_args_debug_inject) {.op = INJECT_OP_ARM_QUERY,
                                          .arg0 = c->site};
    if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) != 0 || a.ret != 2 ||
        a.arg0 != pid || a.arg1 != (second_tid << 32 | 1)) {
        fprintf(stderr, "inject: %s bad arity changed arm\n", name);
        return 1;
    }
    if (!fixed_ms) {
        char *explicit_argv[] = {"inject", command, "2147483647",
                                 "5678",   "1234",  NULL};
        if (applet_inject(5, explicit_argv) != 0) {
            fprintf(stderr, "inject: %s explicit duration arm failed\n", name);
            return 1;
        }
        a = (struct kcall_args_debug_inject) {.op = INJECT_OP_ARM_QUERY,
                                              .arg0 = c->site};
        if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) != 0 || a.ret != 0 ||
            a.arg0 != pid || a.arg1 != (second_tid << 32 | 1234)) {
            fprintf(stderr, "inject: %s explicit duration mismatch\n", name);
            return 1;
        }
    }
    char max_ms[24];
    snprintf(max_ms, sizeof max_ms, "%u", (unsigned) INJECT_SPIN_MAX_MS);
    char *max_argv[] = {"inject",     command, "2147483647",
                        "4294967295", max_ms,  NULL};
    if (applet_inject(fixed_ms ? 4 : 5, max_argv) != 0) {
        fprintf(stderr, "inject: %s rejected valid packed boundary\n", name);
        return 1;
    }
    a = (struct kcall_args_debug_inject) {.op = INJECT_OP_ARM_QUERY,
                                          .arg0 = c->site};
    if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) != 0 || a.ret != 0 ||
        a.arg0 != pid ||
        a.arg1 != ((uint64_t) UINT32_MAX << 32 | INJECT_SPIN_MAX_MS)) {
        fprintf(stderr, "inject: %s packed boundary state mismatch\n", name);
        return 1;
    }
    if (c->site == STALL_BLOCK) {
        char *default_argv[] = {"inject", command, "2147483647", "5678", NULL};
        if (applet_inject(4, default_argv) != 0) {
            fprintf(stderr, "inject: %s default duration arm failed\n", name);
            return 1;
        }
        a = (struct kcall_args_debug_inject) {.op = INJECT_OP_ARM_QUERY,
                                              .arg0 = c->site};
        if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) != 0 || a.ret != 0 ||
            a.arg0 != pid ||
            a.arg1 != (second_tid << 32 | INJECT_SPIN_MAX_MS)) {
            fprintf(stderr, "inject: %s default duration mismatch\n", name);
            return 1;
        }
    }
    a = (struct kcall_args_debug_inject) {.op = c->op, .arg0 = pid, .arg1 = 1};
    if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) != 0) {
        fprintf(stderr, "inject: %s cleanup rearm failed\n", name);
        return 1;
    }
    return 0;
}

struct inject_snapshot_fixture {
    struct kcall_args_debug_inject args;
    atomic_int ready, go, done;
    pthread_t tid;
    int pin_result;
    long result;
};

static void *inject_snapshot_victim(void *raw)
{
    struct inject_snapshot_fixture *f = raw;

    f->pin_result = thread_ctl(RTMUX_TCTL_RUNMASK, (void *) (uintptr_t) 2);
    f->tid = pthread_self();
    atomic_store_explicit(&f->ready, 1, memory_order_release);
    while (!atomic_load_explicit(&f->go, memory_order_acquire))
        sched_yield();
    f->result = syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &f->args);
    atomic_store_explicit(&f->done, 1, memory_order_release);
    return NULL;
}

static bool inject_snapshot_wait(atomic_int *flag, unsigned ms)
{
    struct timespec start, now;

    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0)
        return false;
    do {
        if (atomic_load_explicit(flag, memory_order_acquire))
            return true;
        sched_yield();
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
            return false;
    } while ((now.tv_sec - start.tv_sec) * 1000L +
                 (now.tv_nsec - start.tv_nsec) / 1000000L <
             (long) ms);
    return atomic_load_explicit(flag, memory_order_acquire) != 0;
}

static bool inject_snapshot_arm_state(unsigned site,
                                      uint64_t pid,
                                      uint64_t packed)
{
    struct kcall_args_debug_inject a = {.op = INJECT_OP_ARM_QUERY,
                                        .arg0 = site};

    return syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) == 0 && a.ret == 0 &&
           a.arg0 == pid && a.arg1 == packed;
}

/* Mutate one shared request only after the kernel has loaded its input and
 * reported the injected hold. No child or thread is created while held. The arm
 * contract: an out-of-range pid for an allocation failure and an unknown or
 * malformed priority-settle query are refused, the query with a negative errno
 * (it returns a count), and an arm of a site whose arm word another arm holds
 * fails with EBUSY and leaves the armed tid as it was.
 */
static int inject_check_arm_contract(void)
{
    static struct inject_snapshot_fixture f;
    const uint64_t pid = INT32_MAX;
    const uint64_t first = 1234ULL << 32 | 1000, held = 5678ULL << 32 | 1000;
    struct kcall_args_debug_inject a;
    const char *stage = "allocation failure pid";
    unsigned saved_mask = 1;
    bool pinned = false, victim_live = false;
    pthread_t victim;
    long result;
    int answer = 1;

    a = (struct kcall_args_debug_inject) {
        .op = INJECT_OP_FAIL_NEXT_ALLOC, .arg0 = 0, .arg1 = INT32_MAX + 1ULL};
    result = syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a);
    if (result != EINVAL && result != -EINVAL)
        goto out;
    stage = "priority-settle query";
    static const uint64_t settle_bad[][2] = {
        {7, 0}, {4, 0}, {4, INJECT_SPIN_MAX_MS + 1ULL}};
    for (size_t i = 0; i < sizeof settle_bad / sizeof settle_bad[0]; i++) {
        if (inject_call(INJECT_OP_PRIO_SETTLE_STATS, settle_bad[i][0],
                        settle_bad[i][1]) != -EINVAL)
            goto out;
    }

    stage = "two harts";
    if (sysconf(_SC_NPROCESSORS_ONLN) < 2)
        goto out;
    stage = "baseline arm";
    a = (struct kcall_args_debug_inject) {
        .op = INJECT_OP_STALL_BLOCK_RECHECK, .arg0 = pid, .arg1 = first};
    if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) != 0 ||
        !inject_snapshot_arm_state(STALL_BLOCK_RECHECK, pid, first))
        goto out;
    f = (struct inject_snapshot_fixture) {0};
    f.args = (struct kcall_args_debug_inject) {
        .op = INJECT_OP_STALL_BLOCK_RECHECK, .arg0 = pid, .arg1 = held};
    stage = "victim";
    if (pthread_create(&victim, NULL, inject_snapshot_victim, &f) != 0)
        goto out;
    victim_live = true;
    if (!inject_snapshot_wait(&f.ready, 5000) || f.pin_result != 0)
        goto out;
    pinned = thread_ctl(RTMUX_TCTL_RUNMASK_GET_AND_SET, &saved_mask) == 0;
    stage = "hold the victim's arm";
    a = (struct kcall_args_debug_inject) {
        .op = INJECT_OP_STALL_ARM,
        .arg0 = (uint64_t) getpid(),
        .arg1 = (uint64_t) (unsigned) f.tid << 32 | STALL_BLOCK_RECHECK};
    if (!pinned || syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) != 0)
        goto out;
    atomic_store_explicit(&f.go, 1, memory_order_release);
    struct timespec start, now;
    bool taken = false;
    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0)
        goto out;
    do {
        taken = inject_call(INJECT_OP_SITE_STATUS, STALL_ARM, 0) == 1;
        if (taken || clock_gettime(CLOCK_MONOTONIC, &now) != 0)
            break;
        sched_yield();
    } while ((now.tv_sec - start.tv_sec) * 1000L +
                 (now.tv_nsec - start.tv_nsec) / 1000000L <
             5000);
    if (!taken)
        goto out;
    stage = "concurrent arm";
    a = (struct kcall_args_debug_inject) {.op = INJECT_OP_STALL_BLOCK_RECHECK,
                                          .arg0 = pid,
                                          .arg1 = 9999ULL << 32 | 1000};
    result = syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a);
    if ((result != EBUSY && result != -EBUSY) ||
        !inject_snapshot_arm_state(STALL_BLOCK_RECHECK, pid, first))
        goto out;
    stage = "held arm completes";
    (void) inject_call(INJECT_OP_SITE_RELEASE, STALL_ARM, 0);
    if (!inject_snapshot_wait(&f.done, 10000))
        goto out;
    (void) pthread_join(victim, NULL);
    victim_live = false;
    if (f.result != 0 ||
        !inject_snapshot_arm_state(STALL_BLOCK_RECHECK, pid, held))
        goto out;
    answer = 0;
out:
    (void) inject_call(INJECT_OP_SITE_RELEASE, STALL_ARM, 0);
    if (victim_live) {
        atomic_store_explicit(&f.go, 1, memory_order_release);
        if (inject_snapshot_wait(&f.done, 10000))
            (void) pthread_join(victim, NULL);
    }
    if (pinned)
        (void) thread_ctl(RTMUX_TCTL_RUNMASK, (void *) (uintptr_t) saved_mask);
    if (answer)
        fprintf(stderr, "inject: arm contract failed at %s\n", stage);
    return answer;
}

static int inject_check_snapshot(void)
{
    static struct inject_snapshot_fixture f;
    static bool fixture_unusable;
    const uint64_t pid = INT32_MAX, base_pid = INT32_MAX - 1ULL;
    const uint64_t base = 9ULL << 32 | 1, original = 1234ULL << 32 | 10000;
    const struct {
        unsigned op, changed_op;
        uint64_t arg0, arg1, changed0, changed1;
        bool succeeds, expires;
    } cases[] = {
        {INJECT_OP_STALL_BLOCK, INJECT_OP_STALL_READY, pid, original, base_pid,
         5678ULL << 32, true},
        {INJECT_OP_STALL_BLOCK, INJECT_OP_STALL_READY, pid, original, pid,
         original, true},
        {INJECT_OP_STALL_BLOCK, INJECT_OP_STALL_BLOCK, pid, original,
         (1ULL << 32) | INT32_MAX, original, true},
        {INJECT_OP_STALL_BLOCK, INJECT_OP_STALL_BLOCK, pid, original, pid,
         1234ULL << 32, true},
        {INJECT_OP_STALL_BLOCK, INJECT_OP_STALL_BLOCK, pid, original, pid,
         5678ULL << 32 | 10000, true},
        {INJECT_OP_STALL_BLOCK, INJECT_OP_STALL_BLOCK, pid, 1234ULL << 32, pid,
         original, false},
        {0, INJECT_OP_SITE_STATUS, pid, original, pid, original, false},
        {INJECT_OP_STALL_BLOCK, INJECT_OP_STALL_BLOCK, pid, original, pid,
         5678ULL << 32 | 10000, true, true},
    };
    int answer = 1;
    const char *stage = "processor count";
    size_t case_index = 0;
    bool snapshot_owned = false, victim_live = false;
    bool controller_pinned = false;
    unsigned saved_mask = 0;

    if (fixture_unusable) {
        fprintf(stderr, "inject: snapshot fixture has a live victim\n");
        return 1;
    }
    if (sysconf(_SC_NPROCESSORS_ONLN) < 2)
        goto out;
    /* Invalid snapshot arms must not replace a valid one. */
    struct kcall_args_debug_inject control = {
        .op = INJECT_OP_STALL_SNAPSHOT,
        .arg0 = pid,
        .arg1 = 4321ULL << 32 | 1,
    };
    stage = "initial snapshot arm";
    snapshot_owned = true; /* a failed helper call may still have armed it */
    if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &control) != 0)
        goto out;
    const struct {
        uint64_t pid, packed;
    } invalid[] = {
        {INT32_MAX, 1},
        {INT32_MAX + 1ULL, 6789ULL << 32 | 1},
        {INT32_MAX, 6789ULL << 32},
        {INT32_MAX, 6789ULL << 32 | (INJECT_SPIN_MAX_MS + 1ULL)},
    };
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; i++) {
        stage = "invalid snapshot arm";
        case_index = i;
        control =
            (struct kcall_args_debug_inject) {.op = INJECT_OP_STALL_SNAPSHOT,
                                              .arg0 = invalid[i].pid,
                                              .arg1 = invalid[i].packed};
        long result = syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &control);
        if ((result != EINVAL && result != -EINVAL) ||
            !inject_snapshot_arm_state(STALL_INJECT_SNAPSHOT, pid,
                                       4321ULL << 32 | 1))
            goto out;
    }

    /* An arm for this thread must not consume itself on status or release.
     * Releasing before the target call is latched and ends that call's hold.
     */
    control = (struct kcall_args_debug_inject) {
        .op = INJECT_OP_STALL_SNAPSHOT,
        .arg0 = (uint64_t) getpid(),
        .arg1 = (uint64_t) (unsigned) pthread_self() << 32 | 1000,
    };
    stage = "self arm and early release";
    case_index = 0;
    if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &control) != 0 ||
        inject_call(INJECT_OP_SITE_STATUS, INJECT_SITE_SNAPSHOT_RELEASED, 0) !=
            0 ||
        inject_call(INJECT_OP_SITE_STATUS, STALL_INJECT_SNAPSHOT, 0) != 0 ||
        inject_call(INJECT_OP_SITE_RELEASE, STALL_INJECT_SNAPSHOT, 0) != 0)
        goto out;
    control = (struct kcall_args_debug_inject) {.op = INJECT_OP_ARM_QUERY,
                                                .arg0 = STALL_BLOCK};
    if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &control) != 0 ||
        inject_call(INJECT_OP_SITE_STATUS, STALL_INJECT_SNAPSHOT, 0) != 1 ||
        inject_call(INJECT_OP_SITE_STATUS, INJECT_SITE_SNAPSHOT_RELEASED, 0) !=
            1)
        goto out;
    const uint64_t self_packed =
        (uint64_t) (unsigned) pthread_self() << 32 | 1000;
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; i++) {
        stage = "invalid arm after claim";
        case_index = i;
        control =
            (struct kcall_args_debug_inject) {.op = INJECT_OP_STALL_SNAPSHOT,
                                              .arg0 = invalid[i].pid,
                                              .arg1 = invalid[i].packed};
        long result = syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &control);
        struct kcall_args_debug_inject query = {.op = INJECT_OP_ARM_QUERY,
                                                .arg0 = STALL_INJECT_SNAPSHOT};
        if ((result != EINVAL && result != -EINVAL) ||
            syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &query) != 0 ||
            query.ret != 3 || query.arg0 != UINT64_MAX ||
            query.arg1 != self_packed ||
            inject_call(INJECT_OP_SITE_STATUS, INJECT_SITE_SNAPSHOT_RELEASED,
                        0) != 1)
            goto out;
    }
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        stage = "baseline arm";
        case_index = i;
        pthread_t victim;
        struct kcall_args_debug_inject a = {
            .op = INJECT_OP_STALL_BLOCK, .arg0 = base_pid, .arg1 = base};
        if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) != 0)
            goto out;
        a = (struct kcall_args_debug_inject) {
            .op = INJECT_OP_STALL_READY, .arg0 = base_pid, .arg1 = base};
        if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) != 0)
            goto out;
        f = (struct inject_snapshot_fixture) {0};
        f.args = (struct kcall_args_debug_inject) {
            .op = cases[i].op, .arg0 = cases[i].arg0, .arg1 = cases[i].arg1};
        stage = "victim creation and affinity";
        if (pthread_create(&victim, NULL, inject_snapshot_victim, &f) != 0)
            goto out;
        victim_live = true;
        bool ready = inject_snapshot_wait(&f.ready, 5000);
        if (ready && f.pin_result == 0 && !controller_pinned) {
            stage = "controller affinity";
            saved_mask = 1;
            controller_pinned =
                thread_ctl(RTMUX_TCTL_RUNMASK_GET_AND_SET, &saved_mask) == 0;
        }
        if (!ready || f.pin_result != 0 || !controller_pinned) {
            atomic_store_explicit(&f.go, 1, memory_order_release);
            if (inject_snapshot_wait(&f.done, 10000)) {
                (void) pthread_join(victim, NULL);
                victim_live = false;
            }
            goto out;
        }
        a = (struct kcall_args_debug_inject) {
            .op = INJECT_OP_STALL_SNAPSHOT,
            .arg0 = (uint64_t) getpid(),
            .arg1 = (uint64_t) (unsigned) f.tid << 32 |
                    (cases[i].expires ? 1000 : INJECT_SPIN_MAX_MS),
        };
        stage = "hold and mutation";
        bool armed = syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &a) == 0;
        atomic_store_explicit(&f.go, 1, memory_order_release);
        struct timespec start, now;
        bool taken = false;
        if (armed && clock_gettime(CLOCK_MONOTONIC, &start) == 0) {
            do {
                if (inject_call(INJECT_OP_SITE_STATUS, STALL_INJECT_SNAPSHOT,
                                0) == 1) {
                    taken = true;
                    break;
                }
                sched_yield();
                if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
                    break;
            } while ((now.tv_sec - start.tv_sec) * 1000L +
                         (now.tv_nsec - start.tv_nsec) / 1000000L <
                     5000);
        }
        if (armed && !taken)
            taken = inject_call(INJECT_OP_SITE_STATUS, STALL_INJECT_SNAPSHOT,
                                0) == 1;
        bool held =
            taken && !atomic_load_explicit(&f.done, memory_order_acquire);
        if (held) {
            __atomic_store_n(&f.args.op, cases[i].changed_op, __ATOMIC_RELAXED);
            __atomic_store_n(&f.args.arg0, cases[i].changed0, __ATOMIC_RELAXED);
            __atomic_store_n(&f.args.arg1, cases[i].changed1, __ATOMIC_RELAXED);
            held = !atomic_load_explicit(&f.done, memory_order_acquire) &&
                   __atomic_load_n(&f.args.op, __ATOMIC_RELAXED) ==
                       cases[i].changed_op &&
                   __atomic_load_n(&f.args.arg0, __ATOMIC_RELAXED) ==
                       cases[i].changed0 &&
                   __atomic_load_n(&f.args.arg1, __ATOMIC_RELAXED) ==
                       cases[i].changed1;
        }

        /* An expiry case proves the exit reason only. The released cases
         * establish that mutation precedes the held thread's resumption.
         */
        int released = cases[i].expires ? 0
                                        : inject_call(INJECT_OP_SITE_RELEASE,
                                                      STALL_INJECT_SNAPSHOT, 0);
        bool done = inject_snapshot_wait(&f.done, 10000);
        if (done) {
            (void) pthread_join(victim, NULL);
            victim_live = false;
        }
        if (!held || released != 0 || !done)
            goto out;
        stage = "verify snapshot";
        if (inject_call(INJECT_OP_SITE_STATUS, INJECT_SITE_SNAPSHOT_RELEASED,
                        0) != (cases[i].expires ? 0 : 1) ||
            (cases[i].succeeds ? f.result != 0
                               : (f.result != EINVAL && f.result != -EINVAL)) ||
            f.args.ret != (cases[i].succeeds ? 0 : EINVAL) ||
            !inject_snapshot_arm_state(STALL_BLOCK,
                                       cases[i].succeeds ? pid : base_pid,
                                       cases[i].succeeds ? original : base) ||
            !inject_snapshot_arm_state(STALL_READY, base_pid, base)) {
            goto out;
        }
    }
    answer = 0;
out:
    if (victim_live) {
        (void) inject_call(INJECT_OP_SITE_RELEASE, STALL_INJECT_SNAPSHOT, 0);
        fixture_unusable = true;
    } else if (snapshot_owned) {
        struct kcall_args_debug_inject cleanup = {
            .op = INJECT_OP_STALL_SNAPSHOT,
            .arg0 = INT32_MAX,
            .arg1 = 1ULL << 32 | 1,
        };
        if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &cleanup) != 0) {
            fprintf(stderr, "inject: snapshot cleanup arm failed\n");
            if (answer == 0) {
                stage = "cleanup arm";
                case_index = 0;
            }
            answer = 1;
        }
    }
    if (controller_pinned &&
        thread_ctl(RTMUX_TCTL_RUNMASK, (void *) (uintptr_t) saved_mask) != 0) {
        fprintf(stderr, "inject: snapshot affinity restore failed\n");
        if (answer == 0) {
            stage = "restore affinity";
            case_index = 0;
        }
        answer = 1;
    }
    if (controller_pinned) {
        unsigned observed_mask = 0; /* zero queries without changing it */
        if (thread_ctl(RTMUX_TCTL_RUNMASK_GET_AND_SET, &observed_mask) != 0 ||
            observed_mask != saved_mask) {
            fprintf(stderr, "inject: snapshot affinity verification failed\n");
            if (answer == 0) {
                stage = "verify restored affinity";
                case_index = 0;
            }
            answer = 1;
        }
    }
    if (answer != 0)
        fprintf(stderr, "inject: snapshot %s (case %u) failed\n", stage,
                (unsigned) case_index);
    return answer;
}

/* The kernel refuses to stall the hart its caller runs on, and a spawned
 * process may start on any hart: move off the target before asking.
 */
static unsigned long inject_off_hart(const char *arg)
{
    unsigned long hart = strtoul(arg, NULL, 0);

    if (hart < 32)
        (void) thread_ctl(RTMUX_TCTL_RUNMASK,
                          (void *) (uintptr_t) ~(1u << (unsigned) hart));
    return hart;
}

/* inject tlb-print UNMAP_HART PRINT_HART KB: this thread, on PRINT_HART, prints
 * KB KiB through dbgprint, a kernel call that keeps interrupts off throughout,
 * while another, on UNMAP_HART, maps, touches and unmaps a page over and over,
 * each unmap shooting down the printing hart's TLB. The kernel counts the flush
 * requests dbgprint answers between its chunks (INJECT_OP_DBGPRINT_POLLS); that
 * count must rise across the print. A print during which no unmap began is
 * tried again, up to three in all.
 */
struct tlb_print {
    unsigned hart;
    atomic_int status; /* 0 starting, 1 unmapping, -1 failed */
    atomic_int stop;
    atomic_uint unmaps; /* begun, so one held up by the print counts */
};

static int64_t tlb_print_us(const struct timespec *a, const struct timespec *b)
{
    return (int64_t) (b->tv_sec - a->tv_sec) * 1000000 +
           (b->tv_nsec - a->tv_nsec) / 1000;
}

static void *tlb_print_unmapper(void *raw)
{
    struct tlb_print *tp = raw;

    if (thread_ctl(RTMUX_TCTL_RUNMASK, (void *) (uintptr_t) (1u << tp->hart)) ==
        -1) {
        atomic_store(&tp->status, -1);
        return NULL;
    }
    while (!atomic_load(&tp->stop)) {
        volatile char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANON, -1, 0);

        if (page == MAP_FAILED)
            break;
        page[0] = 1;
        if (atomic_fetch_add(&tp->unmaps, 1) + 1 == 4)
            atomic_store(&tp->status, 1);
        (void) munmap((void *) page, 4096);
    }
    if (atomic_load(&tp->status) == 0)
        atomic_store(&tp->status, -1);
    return NULL;
}

static int inject_tlb_print(const char *unmap_arg,
                            const char *print_arg,
                            const char *kb_arg)
{
    unsigned hart = (unsigned) strtoul(unmap_arg, NULL, 0);
    unsigned printer = (unsigned) strtoul(print_arg, NULL, 0);
    size_t len = (size_t) strtoul(kb_arg, NULL, 0) * 1024;
    struct tlb_print *tp = calloc(1, sizeof(*tp));
    char *buf = malloc(len);
    pthread_t thr;
    int status, rc = 1;

    if (!tp || !buf || !len || hart >= 32 || printer >= 32 || printer == hart) {
        fprintf(stderr, "inject: tlb-print: bad arguments\n");
        return 1;
    }
    for (size_t i = 0; i < len; i++)
        buf[i] = (i % 128) == 127 ? '\n' : '.';
    tp->hart = hart;
    if (thread_ctl(RTMUX_TCTL_RUNMASK, (void *) (uintptr_t) (1u << printer)) ==
            -1 ||
        pthread_create(&thr, NULL, tlb_print_unmapper, tp) != 0) {
        fprintf(stderr, "inject: tlb-print: no thread\n");
        return 1;
    }
    while ((status = atomic_load(&tp->status)) == 0)
        sched_yield();

    for (int try = 1; status > 0 && try <= 3; try++) {
        int p0 = inject_call(INJECT_OP_DBGPRINT_POLLS, printer, 0), p1;
        unsigned u0 = atomic_load(&tp->unmaps), u1;
        struct timespec t0, t1;

        clock_gettime(CLOCK_MONOTONIC, &t0);
        dbgprint(buf, len);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        u1 = atomic_load(&tp->unmaps);
        p1 = inject_call(INJECT_OP_DBGPRINT_POLLS, printer, 0);
        printf(
            "tlb-print: try=%d bytes=%zu print_us=%lld unmaps=%u "
            "polls=%d\n",
            try, len, (long long) tlb_print_us(&t0, &t1), u1 - u0,
            p0 < 0 || p1 < 0 ? -1 : p1 - p0);
        if (u1 != u0) {
            rc = 0;
            break;
        }
    }
    atomic_store(&tp->stop, 1);
    pthread_join(thr, NULL);
    if (rc)
        fprintf(
            stderr, "inject: tlb-print: %s\n",
            status < 0 ? "the unmapper failed" : "no unmap began in a print");
    return rc;
}

/* inject tlb-held HART MS [UNDER_MS]: hold HART as spin-irqoff does and shoot
 * down the TLBs across the hold, printing each try. A try is made again, up to
 * five in all, when the kernel finds the shootdown missed the hold (-EAGAIN),
 * or with UNDER_MS when the wait took UNDER_MS or more, as a host can make it
 * by not running a vCPU.
 */
static int inject_tlb_held(const char *hart_arg,
                           const char *ms_arg,
                           const char *under_arg)
{
    long long under = under_arg ? strtoll(under_arg, NULL, 0) * 1000 : 0;
    int rc = -EAGAIN;

    for (int try = 1; try <= 5; try++) {
        rc = inject_call(INJECT_OP_TLB_FLUSH_HELD, inject_off_hart(hart_arg),
                         strtoul(ms_arg, NULL, 0));
        if (rc == -EAGAIN) {
            printf("tlb-held: hart=%s hold_ms=%s try=%d missed\n", hart_arg,
                   ms_arg, try);
            continue;
        }
        if (rc < 0)
            break;
        printf("tlb-held: hart=%s hold_ms=%s try=%d waited_us=%d\n", hart_arg,
               ms_arg, try, rc);
        if (!under || rc < under)
            return 0;
    }
    fprintf(stderr, "inject: tlb-held: %s\n",
            rc == -1 ? "call refused"
            : rc < 0 ? strerror(-rc)
                     : "every try waited too long");
    return 1;
}

static int applet_inject(int argc, char **argv)
{
    static const char *const pools[] = {
#define KSTAT_SOUL_NAME(name, var) [KSTAT_SOUL_##name] = #name,
        KSTAT_SOUL_LIST(KSTAT_SOUL_NAME)
#undef KSTAT_SOUL_NAME
    };
    int rc;

    if (argc == 2 && !strcmp(argv[1], "check-snapshot")) {
        return inject_check_snapshot();
    } else if (argc == 2 && !strcmp(argv[1], "check-arm-contract")) {
        return inject_check_arm_contract();
    } else if (argc == 3 && !strcmp(argv[1], "check-stall-arm")) {
        return inject_check_stall_arm(argv[2]);
    } else if (argc == 4 && !strcmp(argv[1], "spin-irqoff")) {
        rc = inject_call(INJECT_OP_SPIN_IRQOFF, inject_off_hart(argv[2]),
                         strtoul(argv[3], NULL, 0));
    } else if ((argc == 4 || argc == 5) && !strcmp(argv[1], "tlb-held")) {
        return inject_tlb_held(argv[2], argv[3], argc == 5 ? argv[4] : NULL);
    } else if (argc == 5 && !strcmp(argv[1], "tlb-print")) {
        return inject_tlb_print(argv[2], argv[3], argv[4]);
    } else if (argc == 4 && !strcmp(argv[1], "spin-console")) {
        rc = inject_call(INJECT_OP_SPIN_CONSOLE, inject_off_hart(argv[2]),
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 3 && !strcmp(argv[1], "hang-hart")) {
        rc = inject_call(INJECT_OP_HANG_HART, inject_off_hart(argv[2]), 0);
    } else if (argc == 4 && !strcmp(argv[1], "fail-alloc")) {
        unsigned id;

        for (id = 0; id < KSTAT_SOUL_COUNT; id++)
            if (!strcmp(argv[2], pools[id]))
                break;
        if (id == KSTAT_SOUL_COUNT) {
            fprintf(stderr, "inject: unknown pool %s\n", argv[2]);
            return 2;
        }
        rc = inject_call(INJECT_OP_FAIL_NEXT_ALLOC, id,
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "fail-sched-set")) {
        rc = inject_call(INJECT_OP_FAIL_NEXT_SCHED_SET,
                         strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
    } else if ((argc == 3 || argc == 4) &&
               !strcmp(argv[1], "rcu-stall-waits")) {
        /* inject rcu-stall-waits HART [reset]: exit with that hart's count (at
         * most 254; 255 for an error), cleared after it with reset.
         */
        rc = inject_call(INJECT_OP_RCU_STALL_WAITS, strtoul(argv[2], NULL, 0),
                         argc == 4 && !strcmp(argv[3], "reset"));
        if (rc >= 0)
            printf("rcu-stall-waits=%d\n", rc);
        return rc < 0 ? 255 : (rc > 254 ? 254 : rc);
    } else if (argc == 2 && !strcmp(argv[1], "sched-set-status")) {
        rc = inject_call(INJECT_OP_SCHED_SET_STATUS, 0, 0);
        if (rc >= 0)
            printf("sched-set-consumed=%d\n", rc);
        return rc < 0 ? 1 : 0;
    } else if (argc == 3 && !strcmp(argv[1], "sched-set-displaced")) {
        /* Exit 0 when at least MIN error returns met a switched-out caller. */
        rc = inject_call(INJECT_OP_SCHED_SET_DISPLACED, 0, 0);
        if (rc >= 0)
            printf("sched-set-displaced=%d\n", rc);
        return rc >= 0 && (unsigned long) rc >= strtoul(argv[2], NULL, 0) ? 0
                                                                          : 3;
    } else if (argc == 3 && (!strcmp(argv[1], "site-wait") ||
                             !strcmp(argv[1], "site-watch") ||
                             !strcmp(argv[1], "site-watch-spin") ||
                             !strcmp(argv[1], "site-status") ||
                             !strcmp(argv[1], "site-ended") ||
                             !strcmp(argv[1], "site-release"))) {
        static const char *const names[] = {
            [STALL_LOCK] = "lock",
            [STALL_LOCK_EARLY] = "early",
            [STALL_LOCK_PROPAGATED] = "propagated",
            [STALL_FORCE_READY] = "force-ready",
            [STALL_SYNC_WAKER] = "sync-waker",
            [STALL_BLOCK] = "block",
            [STALL_READY] = "ready",
            [STALL_SWITCH] = "switch",
            [STALL_REPLY_CLAIM] = "reply-claim",
            [STALL_REPLY_UNBLOCK] = "reply-unblock",
            [STALL_CLAIM_HELD] = "claim-held",
            [STALL_FORCE_CLAIMED] = "force-claimed",
            [STALL_CAP_PEEK] = "cap-peek",
            [STALL_SEND_PICK] = "send-pick",
            [STALL_STEAL] = "steal",
            [STALL_CANCEL] = "cancel",
            [STALL_REPRIO] = "reprio",
            [STALL_SCHED_SET_FREE] = "sched-set-free",
            /* Not a flag: sched-set-free-ack reads what it holds. */
            [INJECT_SITE_SCHED_SET_FREE_YIELD] = "sched-set-free-yield",
            [INJECT_SITE_UNBLOCK_FAILED] = "unblock-failed",
            [STALL_REPRIO_LOCK] = "reprio-lock",
            [STALL_READY_LINK] = "ready-link",
            [STALL_SCHED_SET] = "sched-set",
            [STALL_PRIO_SETTLE] = "prio-settle",
            [STALL_UNBLOCK_FORCE] = "unblock-force",
            [STALL_UNBLOCK_REPLY] = "unblock-reply",
            [STALL_KPAGE_ZERO] = "kpage-zero",
            [STALL_THREAD_CREATE] = "thread-create",
            [STALL_TIMER_FIRE] = "timer-fire",
            [STALL_IMTO_BOUNCE] = "imto-bounce",
            [STALL_BLOCK_RECHECK] = "block-recheck",
            [STALL_INJECT_SNAPSHOT] = "inject-snapshot",
            [STALL_TIMEOUT_START] = "timeout-start",
            [STALL_IRQ_DISPATCH] = "irq-dispatch",
            [STALL_TIMER_SETTIME] = "timer-settime",
            [STALL_NOTIFICATION_LEND] = "notification-lend",
            [STALL_STOP] = "stop",
            [STALL_SEND_HANDOFF] = "send-handoff",
            [STALL_BLOCK_RELEASE] = "block-release",
            [STALL_EXIT_HEIR] = "exit-heir",
            [STALL_EXIT_FLAG] = "exit-flag",
            [STALL_VECTOR_GROW] = "vector-grow",
            [INJECT_SITE_LOAN_MATCH_RELEASED] = "loan-match-released",
            [STALL_LOAN_MATCH] = "loan-match",
            [STALL_RUNMASK_MOVE] = "runmask-move",
            [STALL_SEND_LEND] = "send-lend",
            [STALL_COPIER] = "copier",
            [STALL_CHAN_DESTROY] = "chan-destroy",
            [STALL_FORCE_JOIN] = "force-join",
            [STALL_JOIN_KILL] = "join-kill",
            [STALL_KEXIT_KILL] = "kexit-kill",
            [STALL_FAULT_KILL] = "fault-kill",
            [STALL_IRQ_TARGET] = "irq-target",
            [STALL_IRQ_CLAIM] = "irq-claim",
            [STALL_THREAD_COUNTED] = "thread-counted",
            [STALL_IRQ_MARK] = "irq-mark",
            [STALL_REMOTE_PIN] = "remote-pin",
            [STALL_KEYDATA] = "keydata",
            [STALL_CAP_SWEEP] = "cap-sweep",
            [STALL_REMOTE_END] = "remote-end",
            [STALL_REMOTE_FORWARD] = "remote-forward",
            [STALL_ATTACH_PUBLISH] = "attach-publish",
            [STALL_EVENT_COPIED] = "event-copied",
            [STALL_DETACH] = "detach",
            [STALL_DETACH_PREEMPT] = "detach-preempt",
            [STALL_DETACH_WOKE] = "detach-woke",
            [STALL_PAGE_REFRESH] = "page-refresh",
            [STALL_XFER_STORE] = "xfer-store",
            [STALL_PI_WALK_OWNER] = "pi-walk-owner",
            [STALL_PI_CYCLE_CONFIRM] = "pi-cycle-confirm",
            [STALL_SYNC_KEYED] = "sync-keyed",
            [STALL_SYNC_PROBED] = "sync-probed",
            [STALL_ARM] = "arm",
            [STALL_NETCON_READY] = "netcon-ready",
            [INJECT_SITE_TURNSTILE] = "turnstile",
            [INJECT_SITE_REPLY_DETACHED] = "reply-detached",
            [INJECT_SITE_SNAPSHOT_RELEASED] = "snapshot-released",
            [INJECT_SITE_IMTO_RELEASED] = "imto-released",
            [INJECT_SITE_RECHECK_RELEASED] = "recheck-released",
            [INJECT_SITE_IRQ_DISPATCH_RELEASED] = "irq-dispatch-released",
            [INJECT_SITE_COPIER_CANCELLED] = "copier-cancelled",
            [INJECT_SITE_FORCE_JOIN_DEAD] = "force-join-dead",
            [INJECT_SITE_JOIN_KILL_TAKEN] = "join-kill-taken",
            [INJECT_SITE_KILL_ESCAPED] = "kill-escaped",
            [INJECT_SITE_KEXIT_KILL_TAKEN] = "kexit-kill-taken",
            [INJECT_SITE_IRQ_TARGET_MOVED] = "irq-target-moved",
            [INJECT_SITE_IRQ_CLAIM_MOVED] = "irq-claim-moved",
            [INJECT_SITE_IRQ_MARK_WAITED] = "irq-mark-waited",
            [INJECT_SITE_NETCON_PASSED] = "netcon-passed",
            [STALL_DEFERRED_FIRE] = "deferred-fire",
            [INJECT_SITE_DEFERRED_FIRE_PAST] = "deferred-fire-past",
            [STALL_IMTO_PENDING] = "imto-pending",
            [INJECT_SITE_IMTO_PENDING_SEEN] = "imto-pending-seen",
            [STALL_STOP_PARK] = "stop-park",
            [STALL_STOP_PARKED] = "stop-parked",
            [STALL_THREAD_CONT] = "thread-cont",
            [INJECT_SITE_STOP_PARK_WAITED] = "stop-park-waited",
            [INJECT_SITE_STOP_PARKED_WAITED] = "stop-parked-waited",
            [INJECT_SITE_THREAD_CONT_STOP] = "thread-cont-stop",
            [INJECT_SITE_KEYDATA_RELEASED] = "keydata-released",
            [STALL_NOTIFY_CLAIM] = "notify-claim",
            [INJECT_SITE_NOTIFY_CLAIM_WOKEN] = "notify-claim-woken",
            [STALL_SEEN_READY] = "seen-ready",
            [INJECT_SITE_SEEN_READY_DONE] = "seen-ready-done",
            [STALL_NOTIFY_STATUS] = "notify-status",
            [INJECT_SITE_NOTIFY_STATUS_RELEASED] = "notify-status-released",
            [STALL_SS_DROP] = "ss-drop",
            [INJECT_SITE_SS_DROP_DONE] = "ss-drop-done",
            [STALL_SS_RESTORE] = "ss-restore",
            [INJECT_SITE_SS_RESTORE_DONE] = "ss-restore-done",
        };
        bool disarm_watch =
            !strcmp(argv[1], "site-watch") && !strcmp(argv[2], "imto-disarm");
        unsigned site = 0;
        while (!disarm_watch && site < sizeof(names) / sizeof(names[0]) &&
               (!names[site] || strcmp(argv[2], names[site])))
            site++;
        if (disarm_watch)
            site = STALL_IMTO_BOUNCE;
        if (site == sizeof(names) / sizeof(names[0]))
            return 2;
        if (!strcmp(argv[1], "site-release"))
            return inject_call(INJECT_OP_SITE_RELEASE, site, 0) != 0;
        if (!strcmp(argv[1], "site-status") || !strcmp(argv[1], "site-ended")) {
            /* site-ended: whether the site's last hold ended on a release made
             * while it held, for a stall site only.
             */
            bool ended = !strcmp(argv[1], "site-ended");

            if (ended && site >= STALL_SITES)
                return 2;
            rc = inject_call(INJECT_OP_SITE_STATUS, site,
                             ended ? INJECT_STATUS_RELEASE_ENDED : 0);
            return rc < 0 ? 4 : rc == 1 ? 0 : rc == 0 ? 3 : 4;
        }
        bool spin = !strcmp(argv[1], "site-watch-spin");
        bool watch = spin || !strcmp(argv[1], "site-watch");
        if (watch && !watch_put('R'))
            return 1;
        if (spin) {
            /* Polled without sleeping, for a hold that may be on the hart that
             * expires timers: the clock is read, not waited on. The poll and
             * its time start on a byte from stdin; its end there skips it.
             */
            struct timespec t0, now;
            char go;
            ssize_t n;

            rc = 0;
            while ((n = read(STDIN_FILENO, &go, 1)) < 0 && errno == EINTR)
                ;
            if (n == 1) {
                (void) clock_gettime(CLOCK_MONOTONIC, &t0);
                do {
                    rc = inject_call(INJECT_OP_SITE_STATUS, site, 0);
                    if (rc)
                        break;
                    (void) sched_yield();
                    (void) clock_gettime(CLOCK_MONOTONIC, &now);
                } while ((now.tv_sec - t0.tv_sec) * 1000 +
                             (now.tv_nsec - t0.tv_nsec) / 1000000 <
                         INJECT_SPIN_MAX_MS);
                if (!rc) /* what the last yield may have let happen */
                    rc = inject_call(INJECT_OP_SITE_STATUS, site, 0);
            }
        } else {
            for (unsigned i = 0; i < INJECT_SPIN_MAX_MS; i++) {
                rc = inject_call(INJECT_OP_SITE_STATUS, site, 0);
                if (rc)
                    break;
                struct timespec ms = {.tv_nsec = 1000000};

                while (nanosleep(&ms, &ms) < 0 && errno == EINTR)
                    ; /* a whole millisecond per attempt */
            }
            if (!rc) /* what the last sleep may have let happen */
                rc = inject_call(INJECT_OP_SITE_STATUS, site, 0);
        }
        if (watch) {
            if (watch_put(rc == 1 ? 'Y' : 'N'))
                while (watch_command())
                    ;
            if (disarm_watch)
                (void) inject_call(INJECT_OP_DISARM_IMTO, 0, 0);
            else
                (void) inject_call(INJECT_OP_SITE_RELEASE, site, 0);
        }
        return rc == 1 ? 0 : 3;
    } else if (argc == 3 && !strcmp(argv[1], "fail-turnstile")) {
        rc = inject_call(INJECT_OP_FAIL_NEXT_TURNSTILE,
                         strtoul(argv[2], NULL, 0), 0);
    } else if ((argc == 3 || (argc == 4 && !strcmp(argv[3], "any"))) &&
               !strcmp(argv[1], "fail-unblock")) {
        rc = inject_call(INJECT_OP_FAIL_NEXT_UNBLOCK, strtoul(argv[2], NULL, 0),
                         argc == 4);
    } else if (argc == 4 && !strcmp(argv[1], "stall-lock")) {
        rc = inject_call(INJECT_OP_STALL_MUTEX_LOCK, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "stall-lock-early")) {
        rc = inject_call(INJECT_OP_STALL_MUTEX_EARLY, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "stall-lock-propagated")) {
        rc = inject_call(INJECT_OP_STALL_MUTEX_PROPAGATED,
                         strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
    } else if (argc == 3 && !strcmp(argv[1], "intr-before-switch")) {
        rc = inject_call(INJECT_OP_INTR_BEFORE_SWITCH,
                         strtoul(argv[2], NULL, 0), 0);
    } else if ((argc == 2 || argc == 3) &&
               !strcmp(argv[1], "intr-select-seen")) {
        rc = inject_call(INJECT_OP_INTR_SELECT_SEEN, 0, 0);
        printf("intr-select-seen=%d tid=%d\n", rc & 0xff, rc >> 8);
        if (rc < 0)
            return 3;

        /* 10 not taken, 11 no thread, 12 a thread, 13 the thread named. */
        if (argc == 3 && (rc & 0xff) == 2 && rc >> 8 == atoi(argv[2]))
            return 13;
        return (rc & 0xff) + 10;
    } else if (argc == 3 && !strcmp(argv[1], "intr-after-select")) {
        rc = inject_call(INJECT_OP_INTR_AFTER_SELECT, strtoul(argv[2], NULL, 0),
                         0);
    } else if (argc == 2 && !strcmp(argv[1], "sync-wake-claims")) {
        rc = inject_call(INJECT_OP_SYNC_WAKE_CLAIMS, 0, 0);
        printf("sync-wake-claims=%d\n", rc);
        return rc == 1 ? 0 : 3;
    } else if (argc == 4 && !strcmp(argv[1], "stall-sync-waker")) {
        rc = inject_call(INJECT_OP_STALL_SYNC_WAKER, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 2 && !strcmp(argv[1], "crash")) {
        rc = inject_call(INJECT_OP_CRASH, 0, 0);
    } else if (argc == 4 && !strcmp(argv[1], "stall-cap-peek")) {
        return inject_tid_arm(INJECT_OP_STALL_CAP_PEEK, argv[2], argv[3], NULL);
    } else if (argc == 5 && !strcmp(argv[1], "stall-cap-sweep")) {
        return inject_tid_arm(INJECT_OP_STALL_CAP_SWEEP, argv[2], argv[3],
                              argv[4]);
    } else if (argc == 4 && !strcmp(argv[1], "stall-send-pick")) {
        return inject_tid_arm(INJECT_OP_STALL_SEND_PICK, argv[2], argv[3],
                              NULL);
    } else if (argc == 3 && !strcmp(argv[1], "crash") &&
               !strcmp(argv[2], "shutdown")) {
        rc = inject_call(INJECT_OP_CRASH, INJECT_CRASH_SHUTDOWN, 0);
    } else if (argc == 5 && (!strcmp(argv[1], "stall-steal") ||
                             !strcmp(argv[1], "stall-reprio"))) {
        return inject_tid_arm(!strcmp(argv[1], "stall-steal")
                                  ? INJECT_OP_STALL_STEAL
                                  : INJECT_OP_STALL_REPRIO,
                              argv[2], argv[3], argv[4]);
    } else if (argc == 2 && !strcmp(argv[1], "switch-unblock-taken")) {
        rc = inject_call(INJECT_OP_SWITCH_UNBLOCK, 0, 0);
    } else if (argc == 5 && !strcmp(argv[1], "stall-reprio-lock")) {
        return inject_tid_arm(INJECT_OP_STALL_REPRIO_LOCK, argv[2], argv[3],
                              argv[4]);
    } else if (argc == 5 && !strcmp(argv[1], "stall-sched-set-free")) {
        return inject_tid_arm(INJECT_OP_STALL_SCHED_SET_FREE, argv[2], argv[3],
                              argv[4]);
    } else if (argc == 5 && !strcmp(argv[1], "stall-ready-link")) {
        return inject_tid_arm(INJECT_OP_STALL_READY_LINK, argv[2], argv[3],
                              argv[4]);
    } else if (argc == 5 && !strcmp(argv[1], "stall-sched-set")) {
        return inject_tid_arm(INJECT_OP_STALL_SCHED_SET, argv[2], argv[3],
                              argv[4]);
    } else if (argc == 5 && !strcmp(argv[1], "stall-prio-settle")) {
        return inject_tid_arm(INJECT_OP_STALL_PRIO_SETTLE, argv[2], argv[3],
                              argv[4]);
    } else if ((argc == 4 || argc == 5) && !strcmp(argv[1], "stall-block")) {
        return inject_tid_arm(INJECT_OP_STALL_BLOCK, argv[2], argv[3],
                              argc == 5 ? argv[4] : NULL);
    } else if (argc == 5 && !strcmp(argv[1], "stall-deferred-fire")) {
        return inject_tid_arm(INJECT_OP_STALL_DEFERRED_FIRE, argv[2], argv[3],
                              argv[4]);
    } else if (argc == 5 && !strcmp(argv[1], "stall-thread-cont")) {
        return inject_tid_arm(INJECT_OP_STALL_THREAD_CONT, argv[2], argv[3],
                              argv[4]);
    } else if (argc == 2 && !strcmp(argv[1], "deferred-fire-returned")) {
        rc = inject_call(INJECT_OP_DEFERRED_FIRE_RETURNED, 0, 0);
    } else if (argc == 5 && (!strcmp(argv[1], "stall-stop-park") ||
                             !strcmp(argv[1], "stall-stop-parked"))) {
        return inject_tid_arm(!strcmp(argv[1], "stall-stop-park")
                                  ? INJECT_OP_STALL_STOP_PARK
                                  : INJECT_OP_STALL_STOP_PARKED,
                              argv[2], argv[3], argv[4]);
    } else if (argc == 4 && !strcmp(argv[1], "debug-pins")) {
        uint64_t pid;
        bool give = !strcmp(argv[2], "give");

        if ((!give && strcmp(argv[2], "fill")) ||
            inject_parse_u64(argv[3], &pid) || !pid)
            return 2;
        return inject_call(INJECT_OP_DEBUG_PINS, pid,
                           give ? INJECT_PINS_GIVE : INJECT_PINS_FILL) == 0
                   ? 0
                   : 1;
    } else if (argc == 3 && !strcmp(argv[1], "stop-park-readies")) {
        uint64_t parked;

        if (inject_parse_u64(argv[2], &parked) != 0)
            return 2;
        /* Exit status: the count, capped at 254; 255 for an error. */
        rc = inject_call(INJECT_OP_STOP_PARK_READIES, parked, 0);
        return rc < 0 ? 255 : (rc > 254 ? 254 : rc);
    } else if (argc == 5 && !strcmp(argv[1], "stall-imto-pending")) {
        return inject_tid_arm(INJECT_OP_STALL_IMTO_PENDING, argv[2], argv[3],
                              argv[4]);
    } else if (argc == 5 && (!strcmp(argv[1], "stall-ready") ||
                             !strcmp(argv[1], "stall-switch") ||
                             !strcmp(argv[1], "stall-timer-fire"))) {
        return inject_tid_arm(
            !strcmp(argv[1], "stall-ready")    ? INJECT_OP_STALL_READY
            : !strcmp(argv[1], "stall-switch") ? INJECT_OP_STALL_SWITCH
                                               : INJECT_OP_STALL_TIMER_FIRE,
            argv[2], argv[3], argv[4]);
    } else if (argc == 4 && (!strcmp(argv[1], "stall-notify-claim") ||
                             !strcmp(argv[1], "stall-notify-status") ||
                             !strcmp(argv[1], "ss-watch") ||
                             !strcmp(argv[1], "switch-unblock") ||
                             !strcmp(argv[1], "stall-ss-drop") ||
                             !strcmp(argv[1], "stall-ss-restore"))) {
        /* A pid, and a time in ms or, for ss-watch and switch-unblock, a tid.
         */
        uint64_t pid, arg;

        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &arg))
            return 2;
        rc = inject_call(
            !strcmp(argv[1], "stall-notify-claim")
                ? INJECT_OP_STALL_NOTIFY_CLAIM
            : !strcmp(argv[1], "stall-notify-status")
                ? INJECT_OP_STALL_NOTIFY_STATUS
            : !strcmp(argv[1], "ss-watch")       ? INJECT_OP_SS_WATCH
            : !strcmp(argv[1], "switch-unblock") ? INJECT_OP_SWITCH_UNBLOCK
            : !strcmp(argv[1], "stall-ss-drop")  ? INJECT_OP_STALL_SS_DROP
                                                 : INJECT_OP_STALL_SS_RESTORE,
            pid, arg);
    } else if ((argc == 4 || argc == 5) &&
               !strcmp(argv[1], "stall-seen-ready")) {
        static const char *const untils[] = {
            [INJECT_SEEN_READY_PARKED] = "parked",
            [INJECT_SEEN_READY_COPY] = "copy",
            [INJECT_SEEN_READY_NOW] = "now",
            [INJECT_SEEN_READY_DEAD] = "dead",
        };
        uint64_t pid, ms, until = INJECT_SEEN_READY_PARKED;

        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &ms) ||
            ms > UINT32_MAX)
            return 2;
        if (argc == 5)
            while (strcmp(argv[4], untils[until]) != 0)
                if (++until == sizeof untils / sizeof untils[0])
                    return 2;
        rc = inject_call(INJECT_OP_STALL_SEEN_READY, pid, ms | until << 32);
    } else if (argc == 4 && (!strcmp(argv[1], "stall-claim-held") ||
                             !strcmp(argv[1], "stall-force-claimed"))) {
        rc = inject_call(argv[1][6] == 'c' ? INJECT_OP_STALL_CLAIM_HELD
                                           : INJECT_OP_STALL_FORCE_CLAIMED,
                         strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
    } else if (argc == 3 && !strcmp(argv[1], "abandon-exec")) {
        rc = inject_call(INJECT_OP_ABANDON_EXEC, strtoul(argv[2], NULL, 0), 0);
    } else if (argc == 4 && !strcmp(argv[1], "hold-exit-destroy")) {
        rc = inject_call(INJECT_OP_HOLD_EXIT_DESTROY, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 5 && !strcmp(argv[1], "hold-exit-thread")) {
        /* PID 0 disarms; MS 0 holds until then. */
        return inject_tid_arm(INJECT_OP_HOLD_EXIT_THREAD, argv[2], argv[3],
                              argv[4]);
    } else if (argc == 4 && !strcmp(argv[1], "slow-reap")) {
        rc = inject_call(INJECT_OP_SLOW_REAP, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 5 && !strcmp(argv[1], "poke")) {
        static const char *const actions[] = {
            [INJECT_POKE_READY] = "ready",
            [INJECT_POKE_STOP] = "stop",
            [INJECT_POKE_UNBLOCK] = "unblock",
            [INJECT_POKE_INTR] = "intr",
        };
        const unsigned nactions = sizeof actions / sizeof actions[0];
        unsigned action = 0;
        uint64_t pid, tid;

        while (action < nactions && strcmp(argv[4], actions[action]))
            action++;
        if (action == nactions || inject_parse_u64(argv[2], &pid) ||
            inject_parse_u64(argv[3], &tid) || tid > UINT32_MAX)
            return 2;
        rc = inject_call(INJECT_OP_POKE, pid, tid << 8 | action);
    } else if (argc == 2 && !strcmp(argv[1], "sched-stats")) {
        rc = inject_call(INJECT_OP_SCHED_STATS, 0, 0);
        if (rc >= 0)
            printf("empty-steal-locks=%d\n", rc);
        return rc >= 0 ? 0 : 1;
    } else if ((argc == 2 || argc == 3) && !strcmp(argv[1], "steal-stats")) {
        unsigned long cpus = 0;
        int idle;

        if (argc == 3) {
            char *end;

            errno = 0;
            cpus = strtoul(argv[2], &end, 0);
            if (end == argv[2] || *end || errno) {
                fprintf(stderr, "inject: steal-stats: bad CPU mask %s\n",
                        argv[2]);
                return 1;
            }
        }
        rc = inject_call(INJECT_OP_SCHED_STATS, 2, cpus);
        idle = rc >= 0 ? inject_call(INJECT_OP_SCHED_STATS, 3, cpus) : rc;
        if (idle >= 0)
            printf("futile-steal-locks=%d %d\n", rc, idle);
        return idle >= 0 ? 0 : 1;
    } else if (argc == 4 && !strcmp(argv[1], "sched-set-waits")) {
        uint64_t pid, tid;
        int last;

        if (inject_parse_u64(argv[2], &pid) || pid > UINT32_MAX ||
            inject_parse_u64(argv[3], &tid) || tid > UINT32_MAX)
            return 2;
        rc = inject_call(INJECT_OP_SCHED_STATS, INJECT_SCHED_SET_WAITS, 0);
        last = rc >= 0 ? inject_call(INJECT_OP_SCHED_STATS,
                                     INJECT_SCHED_SET_WAITED, pid << 32 | tid)
                       : rc;
        if (last >= 0)
            printf("sched-set-waits=%d last=%d\n", rc, last);
        return last >= 0 ? 0 : 1;
    } else if ((argc == 2 || (argc == 3 && !strcmp(argv[2], "reset"))) &&
               !strcmp(argv[1], "spent-wakes")) {
        /* Wakeups on a spent sporadic budget, reset after the read with reset.
         */
        return inject_sched_stat("spent-wakes", INJECT_SCHED_SPENT_WAKES,
                                 argc == 3);
    } else if ((argc == 2 || (argc == 3 && !strcmp(argv[2], "reset"))) &&
               !strcmp(argv[1], "handed-pin-waits")) {
        /* Reaps that waited in place for a pin of a handed change, reset after
         * the read with reset.
         */
        return inject_sched_stat("handed-pin-waits",
                                 INJECT_SCHED_HANDED_PIN_WAITS, argc == 3);
    } else if (argc == 2 && !strcmp(argv[1], "sched-set-free-ack")) {
        /* What the sched-set-free hold saw: exit 3 until it saw a thread queued
         * above the waiter on its hart and a reschedule posted.
         */
        rc = inject_call(INJECT_OP_SITE_STATUS,
                         INJECT_SITE_SCHED_SET_FREE_YIELD, 0);
        if (rc < 0)
            return 1;
        if (rc == 0)
            return 3;
        printf("sched-set-free-ack hart=%d waiter=%d\n", (rc & 0xff) - 1,
               rc >> 8);
        return 0;
    } else if (argc == 2 && !strcmp(argv[1], "as-lock-stats")) {
        rc = inject_call(INJECT_OP_SCHED_STATS, 1, 0);
        if (rc >= 0)
            printf("as-slock-takes=%d\n", rc);
        return rc >= 0 ? 0 : 1;
    } else if (argc == 2 && !strcmp(argv[1], "serve")) {
        /* One inject command per stdin line, answered with "0" or the exit
         * status, for tests that need injection while a hart is held and no new
         * process can be spawned.
         */
        char line[256];

        while (fgets(line, sizeof line, stdin)) {
            char *av[8] = {"inject"};
            int ac = 1;

            for (char *t = strtok(line, " \n"); t && ac < 7;
                 t = strtok(NULL, " \n"))
                av[ac++] = t;
            av[ac] = NULL;
            printf("%d\n", ac > 1 ? applet_inject(ac, av) : 2);
            fflush(stdout);
        }
        return 0;
    } else if (argc == 3 && !strcmp(argv[1], "xfer-trace")) {
        rc = inject_call(INJECT_OP_XFER_TRACE, strtoul(argv[2], NULL, 0), 0);
    } else if (argc == 3 && (!strcmp(argv[1], "ss-stats") ||
                             !strcmp(argv[1], "xfer-stats"))) {
        /* Exit status: the counter, capped at 200 (it is a small number). */
        rc = inject_call(!strcmp(argv[1], "ss-stats") ? INJECT_OP_SS_STATS
                                                      : INJECT_OP_XFER_STATS,
                         strtoul(argv[2], NULL, 0), 0);
        if (rc >= 0)
            printf("%s[%s]=%d\n", argv[1], argv[2], rc);
        return rc < 0 ? 255 : (rc > 200 ? 200 : rc);
    } else if (argc == 4 && !strcmp(argv[1], "timer-fire-hold")) {
        /* The last stall-timer-fire hold against time counter values FROM and
         * TO: 0 it began by FROM and ended after TO, 4 it ended by TO, 5 it
         * began after FROM, 3 none has ended since the arm, 1 refused.
         */
        uint64_t from, to;

        if (inject_parse_u64(argv[2], &from) || inject_parse_u64(argv[3], &to))
            return 2;
        rc = inject_call(INJECT_OP_TIMER_FIRE_HOLD, from, to);
        if (rc == -EAGAIN)
            return 3;
        if (rc < 0)
            return 1;
        return !(rc & 1) ? 5 : !(rc & 2) ? 4 : 0;
    } else if (argc == 2 && !strcmp(argv[1], "copier-hold-info")) {
        static const char *const how[INJECT_COPIER_HOLD_HOWS] = {
            "still on", "cancelled", "time up", "released"};
        int info = inject_call(INJECT_OP_COPIER_HOLD_INFO, 0, 0);

        if (info == INJECT_COPIER_HOLD_NONE) {
            printf("copier-hold: none taken\n");
            return 3;
        }
        if (info < 0)
            return 1; /* inject_call reported the refusal. */
        printf("copier-hold: lasted %d ms, ended: %s\n",
               info / INJECT_COPIER_HOLD_HOWS,
               how[info % INJECT_COPIER_HOLD_HOWS]);
        return 0;
    } else if (argc == 5 && !strcmp(argv[1], "pin")) {
        unsigned mode = !strcmp(argv[4], "saturate")  ? INJECT_PIN_SATURATE
                        : !strcmp(argv[4], "restore") ? INJECT_PIN_RESTORE
                        : !strcmp(argv[4], "idle")    ? INJECT_PIN_IDLE
                                                      : UINT_MAX;
        uint64_t pid, tid;

        /* 0 as expected, 3 no such thread, 4 another count, 1 refused. */
        if (mode == UINT_MAX || inject_parse_u64(argv[2], &pid) ||
            inject_parse_u64(argv[3], &tid) || tid > UINT32_MAX)
            return 2;
        rc = inject_call(INJECT_OP_PIN_COUNT, pid, tid << 32 | mode);
        return rc == EOK ? 0 : rc == ESRCH ? 3 : rc == EBUSY ? 4 : 1;
    } else if (argc == 5 && !strcmp(argv[1], "wake-claim")) {
        uint64_t kind = !strcmp(argv[4], "sleep")    ? INJECT_WAKE_SLEEP
                        : !strcmp(argv[4], "intr")   ? INJECT_WAKE_INTR
                        : !strcmp(argv[4], "copier") ? INJECT_WAKE_COPIER
                                                     : 0;
        uint64_t pid, tid;

        /* 0 claimed, 3 refused, 1 no such wait. */
        if (!kind || inject_parse_u64(argv[2], &pid) ||
            inject_parse_u64(argv[3], &tid) || tid > UINT32_MAX)
            return 2;
        rc = inject_call(INJECT_OP_WAKE_CLAIM, pid, tid << 32 | kind);
        return rc == EOK ? 0 : rc == EBUSY ? 3 : 1;
    } else if (argc == 4 && (!strcmp(argv[1], "fire-ist") ||
                             !strcmp(argv[1], "take-race"))) {
        uint64_t pid, arg;

        if (inject_parse_u64(argv[2], &pid) ||
            inject_parse_u64(argv[3], &arg) || !pid)
            return 2;
        rc = inject_call(!strcmp(argv[1], "fire-ist") ? INJECT_OP_FIRE_IST
                                                      : INJECT_OP_TAKE_RACE,
                         pid, arg);
        return rc == EOK ? 0 : 1;
    } else if (argc == 2 && !strcmp(argv[1], "take-race-status")) {
        rc = inject_call(INJECT_OP_TAKE_RACE, 0, 0);
        return rc == EOK ? 0 : rc == EBUSY ? 3 : 1;
    } else if (argc == 2 && !strcmp(argv[1], "disarm-imto")) {
        return inject_call(INJECT_OP_DISARM_IMTO, 0, 0) != 0;
    } else if ((argc == 3 && !strcmp(argv[1], "imto-arm-is")) ||
               (argc == 2 && !strcmp(argv[1], "imto-disarmed"))) {
        uint64_t pid = UINT64_MAX;
        struct kcall_args_debug_inject q = {.op = INJECT_OP_ARM_QUERY,
                                            .arg0 = STALL_IMTO_BOUNCE};
        if (argc == 3 && inject_parse_u64(argv[2], &pid))
            return 2;
        if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &q) != 0)
            return 1;
        if (q.arg0 != pid || q.ret != (argc == 2 ? 2 : 0))
            return 1;
        if (argc == 3) {
            for (unsigned i = 0; i < 2; i++) {
                struct kcall_args_debug_inject d = {
                    .op = INJECT_OP_DISARM_IMTO,
                    .arg0 = i == 0,
                    .arg1 = i == 1,
                };
                long rc = syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &d);
                if (rc != EINVAL && rc != -EINVAL)
                    return 1;
                q = (struct kcall_args_debug_inject) {
                    .op = INJECT_OP_ARM_QUERY,
                    .arg0 = STALL_IMTO_BOUNCE,
                };
                if (syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &q) != 0 ||
                    q.arg0 != pid || q.ret != 0)
                    return 1;
            }
        }
        return 0;
    } else if (argc == 4 && !strcmp(argv[1], "expect-invalid-reply-claim")) {
        char *end;
        unsigned long pid, ms;
        errno = 0;
        pid = strtoul(argv[2], &end, 0);
        if (errno || end == argv[2] || *end || argv[2][0] < '0' ||
            argv[2][0] > '9')
            return 2;
        errno = 0;
        ms = strtoul(argv[3], &end, 0);
        if (errno || end == argv[3] || *end || argv[3][0] < '0' ||
            argv[3][0] > '9')
            return 2;
        struct kcall_args_debug_inject args = {
            .op = INJECT_OP_STALL_REPLY_CLAIM,
            .arg0 = pid,
            .arg1 = ms,
        };
        long result = syscall_priv(__KSYS_PRIV_DEBUG_INJECT, &args);
        return result == EINVAL || result == -EINVAL ? 0 : 1;
    } else if (argc == 4 && !strcmp(argv[1], "stall-reply-claim")) {
        uint64_t pid, ms;
        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &ms))
            return 2;
        rc = inject_call(INJECT_OP_STALL_REPLY_CLAIM, pid, ms);
    } else if (argc == 4 && !strcmp(argv[1], "slow-kpage-zero")) {
        /* US/COUNT: the delay per page and how many pages it applies to. */
        char *end, *count_start;
        uint64_t pid, count;
        unsigned long long us;

        if (inject_parse_u64(argv[2], &pid) || argv[3][0] < '0' ||
            argv[3][0] > '9')
            return 2;
        errno = 0;
        us = strtoull(argv[3], &end, 0);
        if (errno || end == argv[3] || *end != '/' || us > UINT32_MAX)
            return 2;
        count_start = end + 1;
        if (inject_parse_u64(count_start, &count) || count > UINT32_MAX)
            return 2;
        rc = inject_call(INJECT_OP_SLOW_KPAGE_ZERO, pid,
                         (uint64_t) us << 32 | count);
    } else if ((argc == 3 || argc == 4) &&
               !strcmp(argv[1], "fail-kpage-zero")) {
        uint64_t pid, skip = 0;

        if (inject_parse_u64(argv[2], &pid) ||
            (argc == 4 && inject_parse_u64(argv[3], &skip)))
            return 2;
        rc = inject_call(INJECT_OP_FAIL_KPAGE_ZERO, pid, skip);
    } else if (argc == 2 && !strcmp(argv[1], "kpage-zero-failed")) {
        rc = inject_call(INJECT_OP_KPAGE_ZERO_STATUS, 0, 0);
        return rc == 1 ? 0 : 1;
    } else if (argc == 4 && !strcmp(argv[1], "stall-thread-create")) {
        rc = inject_call(INJECT_OP_STALL_THREAD_CREATE,
                         strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "stall-irq-target")) {
        rc = inject_call(INJECT_OP_STALL_IRQ_TARGET, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "stall-irq-mark")) {
        uint64_t pid, ms;

        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &ms))
            return 2;
        rc = inject_call(INJECT_OP_STALL_IRQ_MARK, pid, ms);
    } else if (argc == 3 && !strcmp(argv[1], "irq-heir-arm")) {
        uint64_t pid;

        if (inject_parse_u64(argv[2], &pid))
            return 2;
        rc = inject_call(INJECT_OP_IRQ_HEIR_PASSED, pid, 1);
    } else if (argc == 4 && !strcmp(argv[1], "irq-heir-passed")) {
        /* Exit 0 once the heir picks passed over at least MIN threads. */
        uint64_t pid, min;

        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &min))
            return 2;
        rc = inject_call(INJECT_OP_IRQ_HEIR_PASSED, pid, 0);
        if (rc >= 0)
            printf("irq-heir-passed=%d\n", rc);
        return rc < 0 ? 1 : (uint64_t) rc >= min ? 0 : 3;
    } else if ((argc == 4 ||
                (argc == 5 && (!strcmp(argv[4], "exit-held") ||
                               !strcmp(argv[4], "create-held")))) &&
               !strcmp(argv[1], "valid-thp")) {
        /* Exit 0 when PID's valid_thp is thread TID (any thread for TID 0), 3
         * when it is another or none; with exit-held, the one it was as the
         * last stall-exit-flag hold ended; with create-held, the one the last
         * hand-over within a stall-thread-create hold left.
         */
        uint64_t pid, tid;

        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &tid))
            return 2;
        rc = inject_call(INJECT_OP_VALID_THP, pid,
                         argc == 4 ? 0
                         : !strcmp(argv[4], "exit-held")
                             ? 1
                             : INJECT_VALID_THP_CREATE_HELD);
        printf("valid-thp=%d\n", rc);
        return rc < 0 ? 1 : (tid ? (uint64_t) rc == tid : rc > 0) ? 0 : 3;
    } else if (argc == 4 && (!strcmp(argv[1], "stall-irq-claim") ||
                             !strcmp(argv[1], "stall-irq-claim-swap"))) {
        uint64_t mode = !strcmp(argv[1], "stall-irq-claim-swap");
        unsigned long ms = strtoul(argv[3], NULL, 0);

        /* An ms past 32 bits would spill into the mode: send 0, refused. */
        rc = inject_call(INJECT_OP_STALL_IRQ_CLAIM, strtoul(argv[2], NULL, 0),
                         mode << 32 | (ms > UINT32_MAX ? 0 : ms));
    } else if (argc == 4 && !strcmp(argv[1], "stall-irq-dispatch")) {
        rc = inject_call(INJECT_OP_STALL_IRQ_DISPATCH,
                         strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "stall-timer-settime")) {
        rc = inject_call(INJECT_OP_STALL_TIMER_SETTIME,
                         strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "stall-runmask-move")) {
        rc = inject_call(INJECT_OP_STALL_RUNMASK_MOVE,
                         strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "stall-loan-match")) {
        rc = inject_call(INJECT_OP_STALL_LOAN_MATCH, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "stall-notification-lend")) {
        rc = inject_call(INJECT_OP_STALL_NOTIFICATION_LEND,
                         strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "stall-remote-end")) {
        rc = inject_call(INJECT_OP_STALL_REMOTE_END, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "stall-remote-forward")) {
        rc = inject_call(INJECT_OP_STALL_REMOTE_FORWARD,
                         strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "stall-netcon-ready")) {
        rc = inject_call(INJECT_OP_STALL_NETCON_READY,
                         strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "stall-send-handoff")) {
        rc = inject_call(INJECT_OP_STALL_SEND_HANDOFF,
                         strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "stall-chan-destroy")) {
        uint64_t pid, ms;

        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &ms))
            return 2;
        rc = inject_call(INJECT_OP_STALL_CHAN_DESTROY, pid, ms);
    } else if (argc == 4 && !strcmp(argv[1], "stall-exit-kill")) {
        uint64_t pid, ms;

        /* Both holds of one kill: the faulting hart's and its sibling's. */
        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &ms))
            return 2;
        rc = inject_call(INJECT_OP_STALL_FAULT_KILL, pid, ms);
        if (rc == 0) {
            rc = inject_call(INJECT_OP_STALL_KEXIT_KILL, pid, ms);
            /* Released, the fault's hold would end as it began. */
            if (rc != 0)
                (void) inject_call(INJECT_OP_SITE_RELEASE, STALL_FAULT_KILL, 0);
        }
    } else if (argc == 4 && (!strcmp(argv[1], "stall-force-join") ||
                             !strcmp(argv[1], "stall-join-kill"))) {
        uint64_t pid, ms;

        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &ms))
            return 2;
        rc = inject_call(!strcmp(argv[1], "stall-force-join")
                             ? INJECT_OP_STALL_FORCE_JOIN
                             : INJECT_OP_STALL_JOIN_KILL,
                         pid, ms);
    } else if (argc == 4 && !strcmp(argv[1], "stall-exit-heir")) {
        rc = inject_call(INJECT_OP_STALL_EXIT_HEIR, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 3 && !strcmp(argv[1], "exit-overlaps")) {
        /* Exit 0 once at least MIN exits overlapped the hold, 3 when fewer. */
        uint64_t min;

        if (inject_parse_u64(argv[2], &min))
            return 2;
        rc = inject_call(INJECT_OP_EXIT_OVERLAPS, 0, 0);
        if (rc >= 0)
            printf("exit-overlaps=%d\n", rc);
        return rc < 0 ? 1 : (uint64_t) rc >= min ? 0 : 3;
    } else if (argc == 4 && !strcmp(argv[1], "stall-thread-counted")) {
        rc = inject_call(INJECT_OP_STALL_THREAD_COUNTED,
                         strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
    } else if (argc == 5 && !strcmp(argv[1], "stall-exit-flag")) {
        uint64_t pid, flag_ms, grow_ms;

        /* Each delay has a 32-bit half of the argument: refuse one that would
         * spill into the other rather than run with different delays.
         */
        if (inject_parse_u64(argv[2], &pid) ||
            inject_parse_u64(argv[3], &flag_ms) ||
            inject_parse_u64(argv[4], &grow_ms) || flag_ms > UINT32_MAX ||
            grow_ms > UINT32_MAX)
            return 2;
        rc = inject_call(INJECT_OP_STALL_EXIT_FLAG, pid,
                         grow_ms << 32 | flag_ms);
    } else if (argc == 4 && !strcmp(argv[1], "stall-send-lend")) {
        rc = inject_call(INJECT_OP_STALL_SEND_LEND, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "stall-copier")) {
        rc = inject_call(INJECT_OP_STALL_COPIER, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "stall-stop")) {
        rc = inject_call(INJECT_OP_STALL_STOP, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 5 && (!strcmp(argv[1], "stall-imto-bounce") ||
                             !strcmp(argv[1], "stall-block-recheck") ||
                             !strcmp(argv[1], "stall-timeout-start") ||
                             !strcmp(argv[1], "stall-block-release"))) {
        return inject_tid_arm(!strcmp(argv[1], "stall-imto-bounce")
                                  ? INJECT_OP_STALL_IMTO_BOUNCE
                              : !strcmp(argv[1], "stall-block-recheck")
                                  ? INJECT_OP_STALL_BLOCK_RECHECK
                              : !strcmp(argv[1], "stall-block-release")
                                  ? INJECT_OP_STALL_BLOCK_RELEASE
                                  : INJECT_OP_STALL_TIMEOUT_START,
                              argv[2], argv[3], argv[4]);
    } else if (argc >= 2 && !strcmp(argv[1], "block-release-sender")) {
        /* Exit status: the answer (0 to 3), or 4 for an error, a usage error
         * included: 2 is an answer.
         */
        uint64_t pid, tid;

        if ((argc != 4 && (argc != 5 || strcmp(argv[4], "repair"))) ||
            inject_parse_u64(argv[2], &pid) ||
            inject_parse_u64(argv[3], &tid) || tid > UINT32_MAX)
            return 4;
        rc = inject_call(INJECT_OP_BLOCK_RELEASE_SENDER, pid,
                         tid << 32 | (argc == 5));
        return rc >= 0 && rc <= 3 ? rc : 4;
    } else if (argc == 4 && !strcmp(argv[1], "stall-unblock-race")) {
        rc = inject_call(INJECT_OP_STALL_UNBLOCK_RACE,
                         strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
    } else if (argc == 3 && !strcmp(argv[1], "preempt-reply-unblock")) {
        rc = inject_call(INJECT_OP_PREEMPT_REPLY_UNBLOCK,
                         strtoul(argv[2], NULL, 0), 0);
    } else if (argc == 4 && (!strcmp(argv[1], "stall-force-ready") ||
                             !strcmp(argv[1], "stall-cancel"))) {
        rc = inject_call(!strcmp(argv[1], "stall-cancel")
                             ? INJECT_OP_STALL_CANCEL
                             : INJECT_OP_STALL_FORCE_READY,
                         strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
    } else if (argc == 5 && !strcmp(argv[1], "busy-settle-arm")) {
        uint64_t pid, spinner, server;
        if (inject_parse_u64(argv[2], &pid) || !pid ||
            inject_parse_u64(argv[3], &spinner) || spinner > UINT32_MAX ||
            inject_parse_u64(argv[4], &server) || server > UINT32_MAX)
            return 2;
        rc = inject_call(INJECT_OP_BUSY_SETTLE, pid, spinner << 32 | server);
    } else if (argc == 2 && !strcmp(argv[1], "busy-settle-report")) {
        rc = inject_call(INJECT_OP_BUSY_SETTLE, 0, 0);
    } else if (argc == 3 && prio_settle_min_what(argv[1]) >= 0) {
        /* Exit 0 when at least MIN of the counted events happened since the
         * last reset (prio_settle_min_what).
         */
        rc = inject_call(INJECT_OP_PRIO_SETTLE_STATS,
                         (uint64_t) prio_settle_min_what(argv[1]), 0);
        if (rc >= 0)
            printf("%s=%d\n", argv[1], rc);
        return rc >= 0 && (unsigned long) rc >= strtoul(argv[2], NULL, 0) ? 0
                                                                          : 3;
    } else if (argc == 3 && !strcmp(argv[1], "prio-settle-departure")) {
        /* Exit 0 when at most MAX priority recomputations ran inside a client
         * departure (timer and event context) since the last reset.
         */
        rc = inject_call(INJECT_OP_PRIO_SETTLE_STATS, 1, 0);
        if (rc >= 0)
            printf("prio-settle-departure=%d\n", rc);
        return rc >= 0 && (unsigned long) rc <= strtoul(argv[2], NULL, 0) ? 0
                                                                          : 3;
    } else if (argc == 2 && !strcmp(argv[1], "prio-settle-reset")) {
        rc = inject_call(INJECT_OP_PRIO_SETTLE_STATS, 2, 0);
    } else if (argc == 3 && !strcmp(argv[1], "prio-settle-hold")) {
        /* The boot hart's idle loop, finding a deferred settle queued, next
         * dispatches nothing for MS.
         */
        rc = inject_call(INJECT_OP_PRIO_SETTLE_STATS, 4,
                         strtoul(argv[2], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "pte-superpage")) {
        rc = inject_call(INJECT_OP_PTE_SUPERPAGE, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "pte-clear-superpage")) {
        rc = inject_call(INJECT_OP_PTE_CLEAR_SUPERPAGE,
                         strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "grant-cap")) {
        static const struct {
            const char *name;
            uint64_t cap;
        } caps[] = {{"ipc", RTMUX_PRIV_CAP_IPC},
                    {"pa", RTMUX_PRIV_CAP_PA},
                    {"debug", RTMUX_PRIV_CAP_DEBUG},
                    {"process", RTMUX_PRIV_CAP_PROCESS},
                    {"sched", RTMUX_PRIV_CAP_SCHED}};
        uint64_t cap = 0; /* an unknown name passes none: the kernel refuses */

        for (size_t i = 0; i < sizeof caps / sizeof caps[0]; ++i)
            if (!strcmp(argv[3], caps[i].name))
                cap = caps[i].cap;
        rc = inject_call(INJECT_OP_GRANT_CAP, strtoul(argv[2], NULL, 0), cap);
    } else if (argc == 4 && !strcmp(argv[1], "net-vthread")) {
        rc = inject_call(INJECT_OP_NET_VTHREAD, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
    } else if ((argc == 3 || (argc == 4 && !strcmp(argv[3], "reset"))) &&
               !strcmp(argv[1], "remote-reach")) {
        /* Exit 0 when every remote IPC site in MASK was reached. */
        unsigned long want = strtoul(argv[2], NULL, 0);

        rc = inject_call(INJECT_OP_REMOTE_REACH, argc == 4, 0);
        if (rc >= 0)
            printf("remote-reach=%#x\n", (unsigned) rc);
        return rc >= 0 && ((unsigned long) rc & want) == want ? 0 : 3;
    } else if (argc == 4 && !strcmp(argv[1], "net-cred")) {
        rc = inject_call(INJECT_OP_NET_CRED, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 4 && !strcmp(argv[1], "pte-probe")) {
        /* Exit 0 when PID's page table has no leaf at VA, 3 when it has one. */
        rc = inject_call(INJECT_OP_PTE_PROBE, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
        if (rc >= 0)
            printf("pte-mapped=%d\n", rc);
        return rc < 0 ? 1 : (rc ? 3 : 0);
    } else if ((argc == 3 || argc == 4) && !strcmp(argv[1], "fail-pte-table")) {
        /* With "bad", fail a BAD that needs a table, not an UNMAP. */
        rc = inject_call(INJECT_OP_FAIL_PTE_TABLE, strtoul(argv[2], NULL, 0),
                         argc == 4 && !strcmp(argv[3], "bad"));
    } else if (argc == 4 && !strcmp(argv[1], "fail-pte-map")) {
        rc = inject_call(INJECT_OP_FAIL_PTE_MAP, strtoul(argv[2], NULL, 0),
                         strtoul(argv[3], NULL, 0));
    } else if (argc == 3 && (!strcmp(argv[1], "fail-msync") ||
                             !strcmp(argv[1], "msync-failed"))) {
        bool query = argv[1][0] == 'm';

        return inject_msync(argv[2], query);
    } else if (argc == 3 && !strcmp(argv[1], "manip-partial")) {
        /* Exit 0 when the last failed MAP had done at least MIN pages. */
        rc = inject_call(INJECT_OP_MANIP_PARTIAL, 0, 0);
        if (rc >= 0)
            printf("manip-partial=%d\n", rc);
        return rc >= 0 && (unsigned long) rc >= strtoul(argv[2], NULL, 0) ? 0
                                                                          : 3;
    } else if (argc == 3 && !strcmp(argv[1], "poison-process")) {
        uint64_t pid;

        if (inject_parse_u64(argv[2], &pid))
            return 2;
        rc = inject_call(INJECT_OP_POISON_PROCESS, pid, INJECT_POISON_ARM);
    } else if (argc == 2 && (!strcmp(argv[1], "poison-status") ||
                             !strcmp(argv[1], "poison-release"))) {
        /* Exit 0 when a poisoned process soul is held (checked unwritten), 3
         * when none is; poison-release then gives it back.
         */
        rc = inject_call(INJECT_OP_POISON_PROCESS, 0,
                         !strcmp(argv[1], "poison-status")
                             ? INJECT_POISON_STATUS
                             : INJECT_POISON_RELEASE);
        if (rc >= 0) /* stderr: serve answers on stdout */
            fprintf(stderr, "poison-held=%d\n", rc);
        return rc < 0 ? 1 : rc == 1 ? 0 : 3;

    } else if (argc == 4 && !strcmp(argv[1], "stall-remote-pin")) {
        uint64_t pid, ms;

        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &ms) ||
            pid == 0)
            return 2;
        rc = inject_call(INJECT_OP_STALL_REMOTE_PIN, pid, ms);
    } else if (argc == 2 && !strcmp(argv[1], "remote-pin-seen")) {
        /* Exit with what the last hold found: 0 none ended, 1 the service
         * process was allocated as it ended, 2 it was freed by then.
         */
        rc = inject_call(INJECT_OP_STALL_REMOTE_PIN, 0, 0);
        if (rc >= 0)
            fprintf(stderr, "remote-pin-seen=%d\n", rc);
        return rc < 0 ? 255 : rc;
    } else if (argc == 4 && !strcmp(argv[1], "stall-attach-publish")) {
        uint64_t pid, ms;

        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &ms) ||
            pid == 0)
            return 2;
        rc = inject_call(INJECT_OP_STALL_ATTACH_PUBLISH, pid, ms);
    } else if (argc == 4 && !strcmp(argv[1], "stall-event-copied")) {
        uint64_t pid, ms;

        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &ms) ||
            pid == 0)
            return 2;
        rc = inject_call(INJECT_OP_STALL_EVENT_COPIED, pid, ms);
    } else if (argc == 4 && !strncmp(argv[1], "stall-detach", 12)) {
        const char *at = argv[1] + 12;
        uint64_t pid, ms;

        if ((*at && strcmp(at, "-preempt") && strcmp(at, "-woke")) ||
            inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &ms) ||
            pid == 0)
            return 2;
        rc =
            inject_call(!*at                   ? INJECT_OP_STALL_DETACH
                        : !strcmp(at, "-woke") ? INJECT_OP_STALL_DETACH_WOKE
                                               : INJECT_OP_STALL_DETACH_PREEMPT,
                        pid, ms);
    } else if (argc == 4 && !strcmp(argv[1], "stall-page-refresh")) {
        uint64_t pid, ms;

        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &ms) ||
            pid == 0)
            return 2;
        rc = inject_call(INJECT_OP_STALL_PAGE_REFRESH, pid, ms);
    } else if (argc == 4 && !strcmp(argv[1], "stall-xfer-store")) {
        uint64_t pid, ms;

        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &ms) ||
            pid == 0)
            return 2;
        rc = inject_call(INJECT_OP_STALL_XFER_STORE, pid, ms);
    } else if (argc == 4 && !strncmp(argv[1], "stall-pi-", 9)) {
        const char *at = argv[1] + 9;
        uint64_t pid, ms;

        if ((strcmp(at, "walk-owner") && strcmp(at, "cycle-confirm")) ||
            inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &ms) ||
            pid == 0)
            return 2;
        rc = inject_call(!strcmp(at, "walk-owner")
                             ? INJECT_OP_STALL_PI_WALK_OWNER
                             : INJECT_OP_STALL_PI_CYCLE_CONFIRM,
                         pid, ms);
    } else if (argc == 3 && !strcmp(argv[1], "drop-death-notice")) {
        uint64_t pid;

        if (inject_parse_u64(argv[2], &pid))
            return 2;
        rc = inject_call(INJECT_OP_DROP_DEATH_NOTICE, pid, 0);
    } else if (argc == 4 && !strcmp(argv[1], "hold-reap")) {
        uint64_t pid, ms;

        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &ms) ||
            pid == 0)
            return 2;
        rc = inject_call(INJECT_OP_HOLD_REAP, pid, ms);
    } else if (argc == 4 && (!strcmp(argv[1], "stall-sync-keyed") ||
                             !strcmp(argv[1], "stall-sync-probed"))) {
        uint64_t pid, ms;

        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &ms) ||
            pid == 0)
            return 2;
        rc = inject_call(!strcmp(argv[1], "stall-sync-keyed")
                             ? INJECT_OP_STALL_SYNC_KEYED
                             : INJECT_OP_STALL_SYNC_PROBED,
                         pid, ms);
    } else if (argc == 4 && !strcmp(argv[1], "stall-keydata")) {
        uint64_t pid, ms;

        if (inject_parse_u64(argv[2], &pid) || inject_parse_u64(argv[3], &ms) ||
            pid == 0)
            return 2;
        rc = inject_call(INJECT_OP_STALL_KEYDATA, pid, ms);
    } else if (argc == 3 && !strcmp(argv[1], "fail-cred-alloc")) {
        uint64_t pid;

        if (inject_parse_u64(argv[2], &pid))
            return 2;
        rc = inject_call(INJECT_OP_FAIL_NEXT_CRED_ALLOC, pid, 0);
    } else if (argc == 4 && !strcmp(argv[1], "soul-grow")) {
        unsigned id;
        uint64_t pid;

        for (id = 0; id < KSTAT_SOUL_COUNT; id++)
            if (!strcmp(argv[2], pools[id]))
                break;
        if (id == KSTAT_SOUL_COUNT || inject_parse_u64(argv[3], &pid)) {
            fprintf(stderr, "inject: bad pool or pid\n");
            return 2;
        }
        rc = inject_call(INJECT_OP_SOUL_GROW_CHECK, id, pid);
    } else if (argc == 2 && !strcmp(argv[1], "soul-grow-status")) {
        /* Exit 0 once the armed grow ran with no kspinlock held, 3 before it
         * ran, 4 when it ran under one, 5 when it found no memory.
         */
        rc = inject_call(INJECT_OP_SOUL_GROW_CHECK, KSTAT_SOUL_COUNT, 0);
        if (rc >= 0)
            printf("soul-grow=%d\n", rc);
        return rc < 0                   ? 1
               : rc == 1                ? 0
               : rc == 0                ? 3
               : rc == SOUL_GROW_FAILED ? 5
                                        : 4;
    } else if (argc == 2 && !strcmp(argv[1], "defer-exit")) {
        struct timespec start, now, delay = {.tv_nsec = 1000000L};

        /* Exit only after the system thread has retired. A timeout is a fixture
         * failure, distinct from an exit that fails to reach the second pass.
         */
        if (clock_gettime(CLOCK_MONOTONIC, &start) != 0)
            return 1;
        do {
            rc = inject_call(INJECT_OP_DEFER_EXIT, 0, 0);
            if (rc == -ENOTSUP)
                return 77;
            if (rc == -EBUSY) {
                fprintf(stderr,
                        "inject: an earlier exit hold is still outstanding\n");
                return 79;
            }
            if (rc < 0)
                return 1;
            if (rc == 1)
                return 0;
            (void) nanosleep(&delay, NULL);
            if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
                return 1;
        } while ((now.tv_sec - start.tv_sec) * 1000L +
                     (now.tv_nsec - start.tv_nsec) / 1000000L <
                 5000);
        fprintf(stderr, "inject: system thread retirement timed out\n");
        return 78;
    } else if (argc == 3 && !strcmp(argv[1], "exit-status")) {
        uint64_t pid;

        if (inject_parse_u64(argv[2], &pid) || !pid || pid > INT32_MAX)
            return 3;
        rc = inject_call(INJECT_OP_EXIT_STATUS, pid, 0);
        if (rc < 0)
            return 3;
        return rc == 1 ? 0 : rc == 2 ? 2 : 1;
    } else if ((argc == 2 || argc == 3) && !strcmp(argv[1], "alloc-status")) {
        /* With "consumed", also exit nonzero until an armed injection fired. */
        rc = inject_call(INJECT_OP_ALLOC_STATUS, 0, 0);
        if (rc >= 0)
            printf("alloc-consumed=%d\n", rc);
        if (argc == 3)
            return rc == 1 && !strcmp(argv[2], "consumed") ? 0 : 3;
        return rc < 0 ? 1 : 0;
    } else {
        fprintf(stderr, "usage: %s\n", find_applet("inject")->usage);
        return 2;
    }
    return rc == 0 ? 0 : 1;
}

static int applet_tail(int argc, char **argv)
{
    long lines = 10;
    int arg = 1;
    int rc = 0;

    if (argc > 2 && !strcmp(argv[1], "-n")) {
        if (parse_positive(argv[2], &lines) != 0) {
            fprintf(stderr, "tail: invalid line count '%s'\n", argv[2]);
            return 1;
        }
        arg = 3;
    }
    if (arg == argc)
        argv[--arg] = "-";

    for (int i = arg; i < argc; i++) {
        FILE *fp;
        char **ring;
        size_t *caps;
        long pos = 0;
        long seen = 0;
        size_t slots = (size_t) (lines == 0 ? 1 : lines);

        /* Each slot keeps its buffer for the line read lines lines later. */
        ring = calloc(slots, sizeof(*ring));
        caps = calloc(slots, sizeof(*caps));
        if (!ring || !caps) {
            fprintf(stderr, "tail: no memory\n");
            free(ring);
            free(caps);
            return 1;
        }

        fp = open_input("tail", argv[i]);
        if (!fp) {
            free(ring);
            free(caps);
            rc = 1;
            continue;
        }
        long got = -1;
        char *spare = NULL;
        size_t spare_cap = 0;

        /* Read into a spare buffer and swap it in only for a whole line: the
         * read that meets end of input must not touch the oldest line kept.
         */
        while (lines > 0 && (got = read_line(fp, &spare, &spare_cap)) >= 0) {
            char *old = ring[pos];
            size_t old_cap = caps[pos];

            ring[pos] = spare;
            caps[pos] = spare_cap;
            spare = old;
            spare_cap = old_cap;
            pos = (pos + 1) % lines;
            seen++;
        }
        free(spare);
        if (got == -2) {
            fprintf(stderr, "tail: no memory\n");
            rc = 1;
        }
        if (lines > 0) {
            long out = seen < lines ? seen : lines;
            long start = seen < lines ? 0 : pos;
            for (long j = 0; j < out; j++) {
                char *s = ring[(start + j) % lines];
                if (s)
                    fputs(s, stdout);
            }
        }
        for (size_t j = 0; j < slots; j++)
            free(ring[j]);
        free(ring);
        free(caps);
        close_input(fp);
    }
    return rc;
}

static int applet_tee(int argc, char **argv)
{
    FILE **fps;
    int append = 0;
    int arg = 1;
    int files;
    int rc = 0;
    char buf[COPY_BUFSZ];
    size_t n;

    if (argc > 1 && !strcmp(argv[1], "-a")) {
        append = 1;
        arg = 2;
    }
    files = argc - arg;
    fps = calloc((size_t) (files > 0 ? files : 1), sizeof(*fps));
    if (!fps)
        return 1;
    for (int i = 0; i < files; i++) {
        /* ipc-send: utils ->
         * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
         */
        fps[i] = fopen(argv[arg + i], append ? "a" : "w");
        if (!fps[i]) {
            fprintf(stderr, "tee: %s: %s\n", argv[arg + i], strerror(errno));
            rc = 1;
        }
    }
    while ((n = fread(buf, 1, sizeof(buf), stdin)) > 0) {
        if (fwrite(buf, 1, n, stdout) != n)
            rc = 1;
        for (int i = 0; i < files; i++) {
            if (fps[i] && fwrite(buf, 1, n, fps[i]) != n)
                rc = 1;
        }
    }
    if (ferror(stdin))
        rc = 1;
    for (int i = 0; i < files; i++) {
        if (fps[i] && fclose(fps[i]) != 0)
            rc = 1;
    }
    free(fps);
    return rc;
}

struct top_input_state {
    int active;
    int fd_flags;
    struct termios termios;
};

static void top_input_enter(struct top_input_state *state)
{
    struct termios raw;

    memset(state, 0, sizeof(*state));
    if (!isatty(STDIN_FILENO))
        return;
    state->fd_flags = fcntl(STDIN_FILENO, F_GETFL);
    if (state->fd_flags < 0)
        return;
    if (tcgetattr(STDIN_FILENO, &state->termios) != 0)
        return;
    raw = state->termios;
    raw.c_lflag &= (tcflag_t) ~(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0)
        return;
    if (fcntl(STDIN_FILENO, F_SETFL, state->fd_flags | O_NONBLOCK) != 0) {
        tcsetattr(STDIN_FILENO, TCSANOW, &state->termios);
        return;
    }
    state->active = 1;
}

static void top_input_leave(struct top_input_state *state)
{
    if (!state->active)
        return;
    tcsetattr(STDIN_FILENO, TCSANOW, &state->termios);
    fcntl(STDIN_FILENO, F_SETFL, state->fd_flags);
    state->active = 0;
}

static int top_wait_or_quit(long delay_sec)
{
    long ticks = delay_sec > 0 ? delay_sec * 10 : 1;
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 100000000};

    for (long i = 0; i < ticks; i++) {
        char c;

        while (read(STDIN_FILENO, &c, 1) == 1) {
            if (c == 'q' || c == 'Q')
                return 1;
        }
        nanosleep(&ts, NULL);
    }
    return 0;
}

static int applet_top(int argc, char **argv)
{
    long count = -1;
    long delay_sec = 1;
    struct top_input_state input;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-n") && i + 1 < argc) {
            if (parse_positive(argv[++i], &count) != 0 || count == 0) {
                fprintf(stderr, "top: invalid count\n");
                return 1;
            }
        } else if (!strcmp(argv[i], "-d") && i + 1 < argc) {
            if (parse_positive(argv[++i], &delay_sec) != 0) {
                fprintf(stderr, "top: invalid delay\n");
                return 1;
            }
        } else {
            fprintf(stderr, "usage: top [-n COUNT] [-d SECONDS]\n");
            return 1;
        }
    }

    top_input_enter(&input);
    for (long iter = 0; count < 0 || iter < count; iter++) {
        struct proc_row *rows = NULL;
        size_t n = 0;

        if (collect_procs(&rows, &n) != 0) {
            top_input_leave(&input);
            fprintf(stderr, "top: %s\n", strerror(errno));
            return 1;
        }
        qsort(rows, n, sizeof(*rows), cmp_proc_cpu);
        printf("\033[H\033[J");
        printf("top: processes=%u delay=%lds", (unsigned) n, delay_sec);
        if (count > 0)
            printf(" iteration=%ld/%ld", iter + 1, count);
        putchar('\n');
        print_ps_rows(rows, n);
        fflush(stdout);
        free(rows);
        if ((count < 0 || iter + 1 < count) && top_wait_or_quit(delay_sec))
            break;
    }
    top_input_leave(&input);
    return 0;
}

static int applet_touch(int argc, char **argv)
{
    int rc = 0;

    if (argc < 2) {
        fprintf(stderr, "usage: touch FILE ...\n");
        return 1;
    }
    for (int i = 1; i < argc; i++) {
        /* ipc-send: utils ->
         * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
         */
        int fd = open(argv[i], O_WRONLY | O_CREAT, 0666);
        if (fd < 0) {
            fprintf(stderr, "touch: %s: %s\n", argv[i], strerror(errno));
            rc = 1;
            continue;
        }
        close(fd);
    }
    return rc;
}

static int applet_true(int argc, char **argv)
{
    (void) argc;
    (void) argv;
    return 0;
}

/* show: which counts to print, bit 0 lines, bit 1 words, bit 2 bytes. */
static int wc_one(FILE *fp, const char *name, int print_name, int show)
{
    unsigned long lines = 0;
    unsigned long words = 0;
    unsigned long bytes = 0;
    int in_word = 0;
    int c;

    while ((c = fgetc(fp)) != EOF) {
        bytes++;
        if (c == '\n')
            lines++;
        if (isspace((unsigned char) c)) {
            in_word = 0;
        } else if (!in_word) {
            words++;
            in_word = 1;
        }
    }
    {
        unsigned long v[3] = {lines, words, bytes};
        const char *sep = "";

        for (int k = 0; k < 3; k++) {
            if (show & (1 << k)) {
                /* A lone count is unpadded, so "$(wc -l <f)" = 3 holds. */
                printf("%s%*lu", sep, (show & (show - 1)) ? 8 : 0, v[k]);
                sep = " ";
            }
        }
    }
    if (print_name)
        printf(" %s", name);
    putchar('\n');
    return 0;
}

static int applet_wc(int argc, char **argv)
{
    int rc = 0;
    static const char opts[] = "lwc";
    int show = 0;
    int i = 1;

    for (; i < argc && argv[i][0] == '-' && argv[i][1] != '\0'; i++) {
        for (const char *f = argv[i] + 1; *f != '\0'; f++) {
            const char *opt = strchr(opts, *f);

            if (!opt) {
                fprintf(stderr, "usage: wc [-lwc] [FILE ...]\n");
                return 1;
            }
            show |= 1 << (opt - opts);
        }
    }
    if (!show)
        show = 7;
    if (i == argc)
        return wc_one(stdin, "-", 0, show);
    for (; i < argc; i++) {
        /* ipc-send: utils ->
         * roottask-fsio,roottask-core,romfs,lkl-fsd,lkl-netd,dev-nvme,dev-serial,pipe,logger-ring
         */
        FILE *fp = fopen(argv[i], "r");
        if (!fp) {
            fprintf(stderr, "wc: %s: %s\n", argv[i], strerror(errno));
            rc = 1;
            continue;
        }
        wc_one(fp, argv[i], 1, show);
        fclose(fp);
    }
    return rc;
}

static int which_one(const char *name)
{
    char *path;
    char *save;
    char *dir;

    if (strchr(name, '/')) {
        if (access(name, X_OK) == 0) {
            puts(name);
            return 0;
        }
        return 1;
    }
    {
        const char *env_path = getenv("PATH");

        path = strdup(env_path ? env_path : "/bin:/sbin");
    }
    if (!path)
        return 1;
    for (dir = strtok_r(path, ":", &save); dir;
         dir = strtok_r(NULL, ":", &save)) {
        char full[PATH_MAX];

        snprintf(full, sizeof(full), "%s/%s", *dir ? dir : ".", name);
        if (access(full, X_OK) == 0) {
            puts(full);
            free(path);
            return 0;
        }
    }
    free(path);
    return 1;
}

static int applet_which(int argc, char **argv)
{
    int rc = 0;

    if (argc < 2) {
        fprintf(stderr, "usage: which COMMAND ...\n");
        return 1;
    }
    for (int i = 1; i < argc; i++) {
        if (which_one(argv[i]) != 0)
            rc = 1;
    }
    return rc;
}

static int applet_whoami(int argc, char **argv)
{
    struct passwd *pw;

    (void) argv;
    if (argc != 1) {
        fprintf(stderr, "usage: whoami\n");
        return 1;
    }
    pw = getpwuid(geteuid());
    if (!pw) {
        fprintf(stderr, "whoami: unknown uid %u\n", (unsigned) geteuid());
        return 1;
    }
    puts(pw->pw_name);
    return 0;
}

static int applet_yes(int argc, char **argv)
{
    const char *s = argc > 1 ? argv[1] : "y";

    while (1) {
        for (int i = 1; i < argc; i++)
            printf("%s%s", i == 1 ? "" : " ", argv[i]);
        if (argc == 1)
            fputs(s, stdout);
        /* Nobody reading any more is the end of yes, not a spin. */
        if (putchar('\n') == EOF || ferror(stdout))
            return 1;
    }
}

/* Fixed-string match with ^/$ anchors, not full BRE. Covers the common shell
 * cases; wire in a regex engine if scripts need char classes.
 */
static int grep_cmp(const char *a, const char *b, size_t n, bool ci)
{
    return ci ? strncasecmp(a, b, n) : strncmp(a, b, n);
}

static bool grep_line(const char *line,
                      const char *pat,
                      size_t patlen,
                      bool ci,
                      bool as,
                      bool ae)
{
    size_t linelen = strlen(line);

    if (as && ae)
        return linelen == patlen && grep_cmp(line, pat, patlen, ci) == 0;
    if (as)
        return linelen >= patlen && grep_cmp(line, pat, patlen, ci) == 0;
    if (ae)
        return linelen >= patlen &&
               grep_cmp(line + (linelen - patlen), pat, patlen, ci) == 0;
    if (patlen == 0)
        return true;
    for (size_t i = 0; i + patlen <= linelen; i++) {
        if (grep_cmp(line + i, pat, patlen, ci) == 0)
            return true;
    }
    return false;
}

static int applet_grep(int argc, char **argv)
{
    bool ci = false, inv = false, count = false, listf = false, quiet = false,
         num = false;
    bool as = false, ae = false, matched = false;
    int arg = 1, err = 0, nfiles;
    char *buf = NULL;
    size_t cap = 0;
    const char *pat;
    size_t patlen;

    for (; arg < argc && argv[arg][0] == '-' && argv[arg][1]; arg++) {
        for (const char *p = argv[arg] + 1; *p; p++) {
            switch (*p) {
            case 'i':
                ci = true;
                break;
            case 'v':
                inv = true;
                break;
            case 'c':
                count = true;
                break;
            case 'l':
                listf = true;
                break;
            case 'q':
                quiet = true;
                break;
            case 'n':
                num = true;
                break;
            default:
                fprintf(stderr, "usage: grep [-cilnqv] PATTERN [FILE ...]\n");
                return 2;
            }
        }
    }
    if (arg >= argc) {
        fprintf(stderr, "usage: grep [-cilnqv] PATTERN [FILE ...]\n");
        return 2;
    }
    pat = argv[arg++];
    if (pat[0] == '^') {
        as = true;
        pat++;
    }
    patlen = strlen(pat);
    if (patlen > 0 && pat[patlen - 1] == '$') {
        ae = true;
        patlen--;
    }
    if (arg == argc)
        argv[--arg] = "-";
    nfiles = argc - arg;

    for (int i = arg; i < argc; i++) {
        FILE *fp = open_input("grep", argv[i]);
        long nmatch = 0, lineno = 0, len;

        if (!fp) {
            err = 1;
            continue;
        }
        while ((len = read_line(fp, &buf, &cap)) >= 0) {
            bool hit;

            lineno++;
            chop_line(buf, len);
            hit = grep_line(buf, pat, patlen, ci, as, ae);
            if (hit == inv)
                continue;
            matched = true;
            nmatch++;
            if (quiet) {
                close_input(fp);
                free(buf);
                return 0;
            }
            if (listf)
                break;
            if (!count) {
                if (nfiles > 1)
                    printf("%s:", argv[i]);
                if (num)
                    printf("%ld:", lineno);
                puts(buf);
            }
        }
        close_input(fp);
        if (len == -2) {
            fprintf(stderr, "grep: no memory\n");
            err = 1;
        }
        if (listf) {
            if (nmatch)
                puts(argv[i]);
        } else if (count) {
            if (nfiles > 1)
                printf("%s:", argv[i]);
            printf("%ld\n", nmatch);
        }
    }
    free(buf);
    return err ? 2 : (matched ? 0 : 1);
}

/* Supports ranges (a-z) and \n \t \r \\ escapes; no [:class:] or equiv sets. */
static size_t tr_set(const char *s, unsigned char *out, size_t outsz)
{
    unsigned char raw[256];
    size_t rn = 0, n = 0;

    for (const char *p = s; *p && rn < sizeof(raw);) {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n':
                raw[rn++] = '\n';
                break;
            case 't':
                raw[rn++] = '\t';
                break;
            case 'r':
                raw[rn++] = '\r';
                break;
            default:
                raw[rn++] = (unsigned char) *p;
                break;
            }
            p++;
        } else {
            raw[rn++] = (unsigned char) *p++;
        }
    }
    for (size_t i = 0; i < rn && n < outsz;) {
        if (i + 2 < rn && raw[i + 1] == '-' && raw[i + 2] >= raw[i]) {
            for (int c = raw[i]; c <= (int) raw[i + 2] && n < outsz; c++)
                out[n++] = (unsigned char) c;
            i += 3;
        } else {
            out[n++] = raw[i++];
        }
    }
    return n;
}

static int applet_tr(int argc, char **argv)
{
    bool del = false, squeeze = false;
    int arg = 1, c, last = -1;
    unsigned char s1[256], s2[256];
    size_t n1, n2;

    for (; arg < argc && argv[arg][0] == '-' && argv[arg][1]; arg++) {
        for (const char *p = argv[arg] + 1; *p; p++) {
            if (*p == 'd')
                del = true;
            else if (*p == 's')
                squeeze = true;
            else {
                fprintf(stderr, "usage: tr [-ds] SET1 [SET2]\n");
                return 1;
            }
        }
    }
    if (arg >= argc) {
        fprintf(stderr, "usage: tr [-ds] SET1 [SET2]\n");
        return 1;
    }
    n1 = tr_set(argv[arg++], s1, sizeof(s1));
    n2 = (arg < argc) ? tr_set(argv[arg++], s2, sizeof(s2)) : 0;

    while ((c = getchar()) != EOF) {
        unsigned char uc = (unsigned char) c;
        bool in1 = false;
        size_t idx;

        for (idx = 0; idx < n1; idx++) {
            if (s1[idx] == uc) {
                in1 = true;
                break;
            }
        }
        if (del) {
            if (in1)
                continue;
        } else if (in1 && n2 > 0) {
            uc = s2[idx < n2 ? idx : n2 - 1];
        }
        if (squeeze) {
            const unsigned char *sq = n2 ? s2 : s1;
            size_t sn = n2 ? n2 : n1;
            bool insq = false;

            for (size_t k = 0; k < sn; k++) {
                if (sq[k] == uc) {
                    insq = true;
                    break;
                }
            }
            if (insq && (int) uc == last)
                continue;
        }
        putchar(uc);
        last = (int) uc;
    }
    return 0;
}

/* cut */
static bool cut_in_list(const char *list, long n)
{
    const char *p = list;

    while (*p) {
        long a = 1, b;
        char *end;

        if (isdigit((unsigned char) *p)) {
            a = strtol(p, &end, 10);
            p = end;
        }
        if (*p == '-') {
            p++;
            if (isdigit((unsigned char) *p)) {
                b = strtol(p, &end, 10);
                p = end;
            } else {
                b = LONG_MAX;
            }
        } else {
            b = a;
        }
        if (n >= a && n <= b)
            return true;
        while (*p && *p != ',')
            p++;
        if (*p == ',')
            p++;
    }
    return false;
}

static int applet_cut(int argc, char **argv)
{
    char delim = '\t';
    const char *list = NULL;
    bool chars = false;
    int arg = 1, rc = 0;
    char *buf = NULL;
    size_t cap = 0;

    for (; arg < argc && argv[arg][0] == '-' && argv[arg][1]; arg++) {
        const char *o = argv[arg];

        if (!strcmp(o, "-d")) {
            if (++arg >= argc)
                goto usage;
            delim = argv[arg][0];
        } else if (!strncmp(o, "-d", 2)) {
            delim = o[2];
        } else if (!strcmp(o, "-f") || !strcmp(o, "-c")) {
            chars = o[1] == 'c';
            if (++arg >= argc)
                goto usage;
            list = argv[arg];
        } else if (!strncmp(o, "-f", 2) || !strncmp(o, "-c", 2)) {
            chars = o[1] == 'c';
            list = o + 2;
        } else {
            goto usage;
        }
    }
    if (!list)
        goto usage;
    if (arg == argc)
        argv[--arg] = "-";

    for (int i = arg; i < argc; i++) {
        FILE *fp = open_input("cut", argv[i]);
        long got;

        if (!fp) {
            rc = 1;
            continue;
        }
        while ((got = read_line(fp, &buf, &cap)) >= 0) {
            size_t len = chop_line(buf, got);

            if (chars) {
                for (size_t k = 0; k < len; k++) {
                    if (cut_in_list(list, (long) k + 1))
                        putchar(buf[k]);
                }
            } else if (!strchr(buf, delim)) {
                fputs(buf, stdout);
            } else {
                const char *start = buf;
                long field = 1;
                bool first = true;

                for (char *q = buf;; q++) {
                    if (*q == delim || *q == '\0') {
                        if (cut_in_list(list, field)) {
                            if (!first)
                                putchar(delim);
                            fwrite(start, 1, (size_t) (q - start), stdout);
                            first = false;
                        }
                        field++;
                        start = q + 1;
                        if (*q == '\0')
                            break;
                    }
                }
            }
            putchar('\n');
        }
        close_input(fp);
        if (got == -2) {
            fprintf(stderr, "cut: no memory\n");
            rc = 1;
        }
    }
    free(buf);
    return rc;
usage:
    fprintf(stderr, "usage: cut -d DELIM -f LIST | -c LIST [FILE ...]\n");
    return 1;
}

/* sort */
static bool sort_numeric, sort_fold, sort_ignb;

static int sort_cmp(const void *pa, const void *pb)
{
    const char *a = *(const char *const *) pa;
    const char *b = *(const char *const *) pb;

    if (sort_ignb) {
        while (isspace((unsigned char) *a))
            a++;
        while (isspace((unsigned char) *b))
            b++;
    }
    if (sort_numeric) {
        long x = strtol(a, NULL, 10), y = strtol(b, NULL, 10);

        return x < y ? -1 : (x > y ? 1 : 0);
    }
    return sort_fold ? strcasecmp(a, b) : strcmp(a, b);
}

static int applet_sort(int argc, char **argv)
{
    bool rev = false, uniq = false;
    int arg = 1, rc = 0;
    char **lines = NULL;
    size_t nlines = 0, cap = 0;
    char *buf = NULL;
    size_t bufcap = 0;
    long len = -1;

    sort_numeric = sort_fold = sort_ignb = false;
    for (; arg < argc && argv[arg][0] == '-' && argv[arg][1]; arg++) {
        for (const char *p = argv[arg] + 1; *p; p++) {
            switch (*p) {
            case 'n':
                sort_numeric = true;
                break;
            case 'r':
                rev = true;
                break;
            case 'u':
                uniq = true;
                break;
            case 'f':
                sort_fold = true;
                break;
            case 'b':
                sort_ignb = true;
                break;
            default:
                fprintf(stderr, "usage: sort [-bfnru] [FILE ...]\n");
                return 1;
            }
        }
    }
    if (arg == argc)
        argv[--arg] = "-";
    for (int i = arg; i < argc; i++) {
        FILE *fp = open_input("sort", argv[i]);

        if (!fp) {
            rc = 1;
            continue;
        }
        while ((len = read_line(fp, &buf, &bufcap)) >= 0) {
            chop_line(buf, len);
            if (nlines == cap) {
                size_t ncap = cap ? cap * 2 : 64;
                char **tmp = realloc(lines, ncap * sizeof(*lines));

                if (!tmp)
                    break;
                lines = tmp;
                cap = ncap;
            }
            if (!(lines[nlines] = strdup(buf)))
                break;
            nlines++;
        }
        if (len != -1) {
            fprintf(stderr, "sort: out of memory\n");
            rc = 1;
            close_input(fp);
            goto done;
        }
        close_input(fp);
    }
    qsort(lines, nlines, sizeof(*lines), sort_cmp);
    for (size_t i = 0; i < nlines; i++) {
        size_t j = rev ? (nlines - 1 - i) : i;

        if (uniq && i > 0) {
            size_t pj = rev ? (nlines - i) : (i - 1);

            if (sort_cmp(&lines[j], &lines[pj]) == 0)
                continue;
        }
        puts(lines[j]);
    }
done:
    for (size_t i = 0; i < nlines; i++)
        free(lines[i]);
    free(lines);
    free(buf);
    return rc;
}

/* uniq */
static void uniq_emit(const char *line, long count, bool c, bool d, bool u)
{
    if (d && count < 2)
        return;
    if (u && count > 1)
        return;
    if (c)
        printf("%7ld %s\n", count, line);
    else
        puts(line);
}

static int applet_uniq(int argc, char **argv)
{
    bool c = false, d = false, u = false, have_prev = false;
    int arg = 1;
    long count = 0, len;
    FILE *fp;
    char *cur = NULL, *prev = NULL;
    size_t cur_cap = 0, prev_cap = 0;

    for (; arg < argc && argv[arg][0] == '-' && argv[arg][1]; arg++) {
        for (const char *p = argv[arg] + 1; *p; p++) {
            switch (*p) {
            case 'c':
                c = true;
                break;
            case 'd':
                d = true;
                break;
            case 'u':
                u = true;
                break;
            default:
                fprintf(stderr, "usage: uniq [-cdu] [FILE]\n");
                return 1;
            }
        }
    }

    fp = open_input("uniq", arg < argc ? argv[arg] : "-");
    if (!fp)
        return 1;
    while ((len = read_line(fp, &cur, &cur_cap)) >= 0) {
        chop_line(cur, len);
        if (have_prev && !strcmp(cur, prev)) {
            count++;
            continue;
        }
        if (have_prev)
            uniq_emit(prev, count, c, d, u);

        /* The line just read is the one the next is compared with. */
        char *swap = prev;
        size_t swap_cap = prev_cap;

        prev = cur;
        prev_cap = cur_cap;
        cur = swap;
        cur_cap = swap_cap;
        count = 1;
        have_prev = true;
    }
    if (have_prev)
        uniq_emit(prev, count, c, d, u);
    close_input(fp);
    free(cur);
    free(prev);
    return len == -2;
}

/* kill */
static int kill_signo(const char *name)
{
    static const struct {
        const char *n;
        int s;
    } sigs[] = {
        /* Every named signal of <signal.h>. */
        {"HUP", SIGHUP},   {"INT", SIGINT},       {"QUIT", SIGQUIT},
        {"ILL", SIGILL},   {"TRAP", SIGTRAP},     {"ABRT", SIGABRT},
        {"FPE", SIGFPE},   {"KILL", SIGKILL},     {"BUS", SIGBUS},
        {"SEGV", SIGSEGV}, {"SYS", SIGSYS},       {"PIPE", SIGPIPE},
        {"ALRM", SIGALRM}, {"TERM", SIGTERM},     {"USR1", SIGUSR1},
        {"USR2", SIGUSR2}, {"CHLD", SIGCHLD},     {"WINCH", SIGWINCH},
        {"URG", SIGURG},   {"POLL", SIGPOLL},     {"STOP", SIGSTOP},
        {"TSTP", SIGTSTP}, {"CONT", SIGCONT},     {"TTIN", SIGTTIN},
        {"TTOU", SIGTTOU}, {"VTALRM", SIGVTALRM}, {"PROF", SIGPROF},
        {"XCPU", SIGXCPU}, {"XFSZ", SIGXFSZ},     {NULL, 0},
    };

    if (isdigit((unsigned char) name[0]))
        return atoi(name);
    if (!strncasecmp(name, "SIG", 3))
        name += 3;
    for (int i = 0; sigs[i].n; i++) {
        if (!strcasecmp(name, sigs[i].n))
            return sigs[i].s;
    }
    return -1;
}

static int applet_kill(int argc, char **argv)
{
    int sig = SIGTERM, arg = 1, rc = 0;

    if (arg < argc && argv[arg][0] == '-' && argv[arg][1]) {
        sig = kill_signo(argv[arg] + 1);
        if (sig < 0) {
            fprintf(stderr, "kill: unknown signal '%s'\n", argv[arg] + 1);
            return 1;
        }
        arg++;
    }
    if (arg >= argc) {
        fprintf(stderr, "usage: kill [-SIG] PID ...\n");
        return 1;
    }
    for (; arg < argc; arg++) {
        char *end;
        long pid;

        errno = 0;
        pid = strtol(argv[arg], &end, 10);
        if (end == argv[arg] || *end != '\0' || errno != 0 || pid < INT_MIN ||
            pid > INT_MAX) {
            fprintf(stderr, "kill: invalid pid '%s'\n", argv[arg]);
            rc = 1;
            continue;
        }
        if (kill((pid_t) pid, sig) != 0) {
            fprintf(stderr, "kill: (%ld): %s\n", pid, strerror(errno));
            rc = 1;
        }
    }
    return rc;
}

/* xargs */
static int xargs_run(char **av)
{
    pid_t pid;
    int status;
    int err = posix_spawnp(&pid, av[0], NULL, NULL, av, environ);

    if (err != 0) {
        fprintf(stderr, "xargs: %s: %s\n", av[0], strerror(err));
        return 1;
    }
    if (waitpid(pid, &status, 0) < 0)
        return 1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static void xargs_free_pending(char **av, int base, int n)
{
    for (int k = base; k < n; k++)
        free(av[k]);
}

static int xargs_flush(char **av, int base, int *np)
{
    int n = *np;
    int rc = 0;

    if (n == base)
        return 0;

    av[n] = NULL;
    if (xargs_run(av) != 0)
        rc = 1;
    xargs_free_pending(av, base, n);
    *np = base;
    return rc;
}

static int applet_xargs(int argc, char **argv)
{
    enum { XARGS_ARGV_CAP = 250 };
    long maxn = 0;
    int arg = 1, rc = 0, base = 0, n;
    char *cmd_argv[256];
    char tok[TOOLBOX_LINE_MAX];
    size_t tl = 0;
    bool eof = false;
    bool fatal = false;
    bool saw_token = false;

    for (; arg < argc && argv[arg][0] == '-' && argv[arg][1]; arg++) {
        if (!strcmp(argv[arg], "-n")) {
            if (++arg >= argc || parse_positive(argv[arg], &maxn) != 0 ||
                maxn == 0) {
                fprintf(stderr, "xargs: bad -n count\n");
                return 1;
            }
        } else {
            fprintf(stderr, "usage: xargs [-n MAX] [COMMAND [ARG ...]]\n");
            return 1;
        }
    }
    if (arg < argc) {
        for (; arg < argc && base < 200; arg++)
            cmd_argv[base++] = argv[arg];
        if (arg < argc) {
            fprintf(stderr, "xargs: too many command arguments\n");
            return 1;
        }
    } else {
        cmd_argv[base++] = (char *) "echo";
    }

    n = base;
    while (!eof) {
        int c = getchar();

        if (c == EOF)
            eof = true;
        if (c == EOF || c == ' ' || c == '\t' || c == '\n') {
            bool full;

            if (tl == 0)
                continue;
            if (n >= XARGS_ARGV_CAP) {
                if (xargs_flush(cmd_argv, base, &n) != 0)
                    rc = 1;
            }

            tok[tl] = '\0';
            cmd_argv[n] = strdup(tok);
            if (!cmd_argv[n]) {
                xargs_free_pending(cmd_argv, base, n);
                n = base;
                rc = 1;
                fatal = true;
                break;
            }
            n++;
            saw_token = true;
            tl = 0;
            full = (maxn && (long) (n - base) >= maxn) || n >= XARGS_ARGV_CAP;
            if (full || (eof && n > base)) {
                if (xargs_flush(cmd_argv, base, &n) != 0)
                    rc = 1;
            }
        } else if (tl + 1 < sizeof(tok)) {
            tok[tl++] = (char) c;
        } else {
            xargs_free_pending(cmd_argv, base, n);
            n = base;
            fprintf(stderr, "xargs: argument too long\n");
            rc = 1;
            fatal = true;
            break;
        }
    }
    if (!fatal) {
        if (n > base && xargs_flush(cmd_argv, base, &n) != 0)
            rc = 1;
        else if (!saw_token) {
            cmd_argv[base] = NULL; /* the command once, with no input */
            if (xargs_run(cmd_argv) != 0)
                rc = 1;
        }
    }
    return rc;
}

/* expr Recursive-descent over argv tokens: | & (= != < <= > >=) (+ -) (* / %)
 * (). No string ops (length/substr/index) or `:` regex match. Intermediate
 * result strings are never freed — the applet exits right after evaluating. Cap
 * on '(' nesting in `expr`. Tuning bound (see SH_ARITH_MAX_DEPTH): far above
 * any real expression, small worst-case stack. Revisit if a real expr needs
 * deeper nesting.
 */
#define EXPR_MAX_DEPTH 64

struct expr_ctx {
    char **tok;
    int n;
    int pos;
    bool err;
    int depth; /* current '(' nesting, capped at EXPR_MAX_DEPTH */
};

static char *expr_num(long v)
{
    char b[32];

    snprintf(b, sizeof(b), "%ld", v);
    return strdup(b);
}

static long expr_toint(const char *s, bool *ok)
{
    char *end;
    long v;

    if (!s) { /* an upstream strdup failed (OOM); treat as non-numeric */
        *ok = false;
        return 0;
    }
    errno = 0;
    v = strtol(s, &end, 10);
    *ok = (*s != '\0' && *end == '\0' && errno == 0);
    return v;
}

static bool expr_truthy(const char *s)
{
    bool ok;
    long v;

    if (!s || *s == '\0')
        return false;
    v = expr_toint(s, &ok);
    return ok ? v != 0 : true;
}

static char *expr_cur(struct expr_ctx *c)
{
    return c->pos < c->n ? c->tok[c->pos] : NULL;
}

static bool expr_is(struct expr_ctx *c, const char *op)
{
    char *t = expr_cur(c);

    return t && !strcmp(t, op);
}

static char *expr_or(struct expr_ctx *c);

static char *expr_prim(struct expr_ctx *c)
{
    if (expr_is(c, "(")) {
        char *v;

        c->pos++;
        if (c->depth >= EXPR_MAX_DEPTH) {
            c->err = true; /* refuse to recurse deeper */
            return strdup("");
        }
        c->depth++;
        v = expr_or(c);
        c->depth--;
        if (expr_is(c, ")"))
            c->pos++;
        else
            c->err = true;
        return v;
    }
    if (c->pos < c->n)
        return strdup(c->tok[c->pos++]);
    c->err = true;
    return strdup("");
}

static char *expr_mul(struct expr_ctx *c)
{
    char *l = expr_prim(c);

    while (expr_is(c, "*") || expr_is(c, "/") || expr_is(c, "%")) {
        char op = c->tok[c->pos][0];
        char *r;
        bool ok1, ok2;
        long a, b;

        c->pos++;
        r = expr_prim(c);
        a = expr_toint(l, &ok1);
        b = expr_toint(r, &ok2);
        if (!ok1 || !ok2) {
            c->err = true;
            return expr_num(0);
        }
        if (op != '*' && b == 0) {
            fprintf(stderr, "expr: division by zero\n");
            c->err = true;
            return expr_num(0);
        }
        {
            long res;

            if (op == '*') {
                if (__builtin_mul_overflow(a, b, &res)) {
                    fprintf(stderr, "expr: integer overflow\n");
                    c->err = true;
                    return expr_num(0);
                }
            } else if (a == LONG_MIN && b == -1) {
                /* a / -1 overflows; a %% -1 is 0 — compute neither (UB). */
                if (op == '/') {
                    fprintf(stderr, "expr: integer overflow\n");
                    c->err = true;
                    return expr_num(0);
                }
                res = 0;
            } else {
                res = op == '/' ? a / b : a % b;
            }
            l = expr_num(res);
        }
    }
    return l;
}

static char *expr_add(struct expr_ctx *c)
{
    char *l = expr_mul(c);

    while (expr_is(c, "+") || expr_is(c, "-")) {
        char op = c->tok[c->pos][0];
        char *r;
        bool ok1, ok2;
        long a, b;

        c->pos++;
        r = expr_mul(c);
        a = expr_toint(l, &ok1);
        b = expr_toint(r, &ok2);
        if (!ok1 || !ok2) {
            c->err = true;
            return expr_num(0);
        }
        {
            long res;

            if (op == '+' ? __builtin_add_overflow(a, b, &res)
                          : __builtin_sub_overflow(a, b, &res)) {
                fprintf(stderr, "expr: integer overflow\n");
                c->err = true;
                return expr_num(0);
            }
            l = expr_num(res);
        }
    }
    return l;
}

static char *expr_relop(struct expr_ctx *c)
{
    char *l = expr_add(c);

    while (expr_is(c, "=") || expr_is(c, "!=") || expr_is(c, "<") ||
           expr_is(c, "<=") || expr_is(c, ">") || expr_is(c, ">=")) {
        char op[3];
        char *r;
        bool ok1, ok2, res;
        long a, b;
        int cmp;

        snprintf(op, sizeof(op), "%s", c->tok[c->pos]);
        c->pos++;
        r = expr_add(c);
        a = expr_toint(l, &ok1);
        b = expr_toint(r, &ok2);
        if (ok1 && ok2)
            cmp = a < b ? -1 : (a > b ? 1 : 0);
        else if (!l || !r) { /* an upstream strdup failed (OOM) */
            c->err = true;
            cmp = 0;
        } else {
            int s = strcmp(l, r);

            cmp = s < 0 ? -1 : (s > 0 ? 1 : 0);
        }
        if (!strcmp(op, "="))
            res = cmp == 0;
        else if (!strcmp(op, "!="))
            res = cmp != 0;
        else if (!strcmp(op, "<"))
            res = cmp < 0;
        else if (!strcmp(op, "<="))
            res = cmp <= 0;
        else if (!strcmp(op, ">"))
            res = cmp > 0;
        else
            res = cmp >= 0;
        l = expr_num(res ? 1 : 0);
    }
    return l;
}

static char *expr_and(struct expr_ctx *c)
{
    char *l = expr_relop(c);

    while (expr_is(c, "&")) {
        char *r;

        c->pos++;
        r = expr_relop(c);
        if (!expr_truthy(l) || !expr_truthy(r))
            l = expr_num(0);
    }
    return l;
}

static char *expr_or(struct expr_ctx *c)
{
    char *l = expr_and(c);

    while (expr_is(c, "|")) {
        char *r;

        c->pos++;
        r = expr_and(c);
        if (!expr_truthy(l))
            l = r;
    }
    return l;
}

static int applet_expr(int argc, char **argv)
{
    struct expr_ctx c = {argv + 1, argc - 1, 0, false, 0};
    char *r;

    if (argc < 2) {
        fprintf(stderr, "usage: expr EXPRESSION\n");
        return 2;
    }
    r = expr_or(&c);
    if (c.err || c.pos != c.n) {
        fprintf(stderr, "expr: syntax error\n");
        return 2;
    }
    puts(r);
    return expr_truthy(r) ? 0 : 1;
}

/* printf */
static int applet_printf(int argc, char **argv)
{
    const char *fmt;
    int argi;

    if (argc < 2) {
        fprintf(stderr, "usage: printf FORMAT [ARG ...]\n");
        return 1;
    }
    fmt = argv[1];
    argi = 2;

    do {
        for (const char *p = fmt; *p; p++) {
            if (*p == '\\') {
                p++;
                switch (*p) {
                case 'n':
                    putchar('\n');
                    break;
                case 't':
                    putchar('\t');
                    break;
                case 'r':
                    putchar('\r');
                    break;
                case '\\':
                    putchar('\\');
                    break;
                case 'a':
                    putchar('\a');
                    break;
                case 'b':
                    putchar('\b');
                    break;
                case 'f':
                    putchar('\f');
                    break;
                case 'v':
                    putchar('\v');
                    break;
                case '\0':
                    putchar('\\');
                    p--;
                    break;
                default:
                    putchar('\\');
                    putchar(*p);
                    break;
                }
            } else if (*p == '%') {
                char spec[32];
                size_t sl = 0;
                char conv;
                const char *a;

                spec[sl++] = '%';
                p++;
                if (*p == '%') {
                    putchar('%');
                    continue;
                }
                while (*p && strchr("-+ #0", *p) && sl < sizeof(spec) - 3)
                    spec[sl++] = *p++;
                while (isdigit((unsigned char) *p) && sl < sizeof(spec) - 3)
                    spec[sl++] = *p++;
                if (*p == '.') {
                    if (sl < sizeof(spec) - 3)
                        spec[sl++] = '.';
                    p++;
                    while (isdigit((unsigned char) *p)) {
                        if (sl < sizeof(spec) - 3)
                            spec[sl++] = *p;
                        p++;
                    }
                }
                conv = *p;

                /* Only fetch an argument for conversions that consume one, so
                 * an unsupported or bare specifier does not desync the stream.
                 */
                switch (conv) {
                case 'd':
                case 'i':
                    spec[sl++] = 'l';
                    spec[sl++] = 'd';
                    spec[sl] = '\0';
                    printf(spec,
                           strtol(argi < argc ? argv[argi++] : "0", NULL, 0));
                    break;
                case 'u':
                case 'x':
                case 'X':
                case 'o':
                    spec[sl++] = 'l';
                    spec[sl++] = conv;
                    spec[sl] = '\0';
                    printf(spec,
                           strtoul(argi < argc ? argv[argi++] : "0", NULL, 0));
                    break;
                case 'c':
                    a = (argi < argc) ? argv[argi++] : "";

                    /* A missing or empty %c argument prints nothing rather than
                     * a stray NUL byte, matching BusyBox/GNU printf.
                     */
                    if (a[0] != '\0') {
                        spec[sl++] = 'c';
                        spec[sl] = '\0';
                        printf(spec, a[0]);
                    }
                    break;
                case 's':
                    spec[sl++] = 's';
                    spec[sl] = '\0';
                    printf(spec, argi < argc ? argv[argi++] : "");
                    break;
                case '\0':
                    putchar('%');
                    p--;
                    break;
                default:
                    putchar('%');
                    putchar(conv);
                    break;
                }
            } else {
                putchar(*p);
            }
        }
    } while (argi < argc && argi > 2);
    return 0;
}

/* readlink */
static int applet_readlink(int argc, char **argv)
{
    int arg = 1, rc = 0;

    /* -f is accepted for script compatibility but not canonicalized — the libc
     * has no realpath() and the flat FS has essentially no symlinks.
     */
    if (arg < argc && !strcmp(argv[arg], "-f"))
        arg++;
    if (arg >= argc) {
        fprintf(stderr, "usage: readlink [-f] FILE ...\n");
        return 1;
    }
    for (; arg < argc; arg++) {
        char buf[PATH_MAX];
        ssize_t n = readlink(argv[arg], buf, sizeof(buf) - 1);

        if (n < 0) {
            fprintf(stderr, "readlink: %s: %s\n", argv[arg], strerror(errno));
            rc = 1;
            continue;
        }
        buf[n] = '\0';
        puts(buf);
    }
    return rc;
}

int main(int argc, char **argv)
{
    const char *name;
    const struct toolbox_applet *ap;

    if (argc < 1 || !argv[0]) {
        usage_all(stderr);
        return 1;
    }

    name = applet_name(progname(argv[0]));
    if (!strcmp(name, "toolbox")) {
        if (argc < 2) {
            usage_all(stderr);
            return 1;
        }
        name = applet_name(argv[1]);
        argc--;
        argv++;
    }

    ap = find_applet(name);
    if (!ap) {
        fprintf(stderr, "toolbox: unknown applet '%s'\n", name);
        usage_all(stderr);
        return 1;
    }
    optind = 1;
    return ap->main(argc, argv);
}
