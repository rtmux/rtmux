/*
 * lkl-netd-close-test - closing an lkl-netd TCP socket keeps the stream's tail.
 *
 * A close of the data file after write() reported every byte sent must deliver
 * those bytes and then a FIN, not a reset that drops what was still queued. The
 * peer is the lkl-netd-poll host helper at 10.0.2.2:
 *
 *   8011 count   reads the stream's ID line, then the stream to its end, and
 *                records the bytes after the ID and how it ended ("fin",
 *                "reset" or "timeout")
 *   8012 report  reads an ID and sends that stream's record, waiting up to
 *                30 s for it
 *
 * Case: RUNS times, write an ID line and 1 MiB to a new connection and close it
 * at once; each record must read "<id> 1048576 fin". A SIGALRM bounds each step,
 * and a parked read or write it interrupts ends with EINTR.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../outcome.h"

#define PORT_COUNT 8011
#define PORT_REPORT 8012
#define STREAM (1024 * 1024)
#define RUNS 10
#define STEP_S 40 /* the alarm bounding one stream or one report; past the host's 30 s */

static struct test_counts counts;
static char payload[64 * 1024];
static int short_writes; /* blocking writes that returned other than asked */

struct sock {
    int ctl;
    int data;
};

/* A new slot, connected to the peer's port, with its data file open. */
static int sock_open(struct sock *s, int port)
{
    char id[16], path[48], cmd[64];
    ssize_t n;
    int fd;

    s->ctl = s->data = -1;
    fd = open("/net/tcp/clone", O_RDONLY);
    if (fd < 0)
        return -1;
    n = read(fd, id, sizeof id - 1);
    close(fd);
    if (n <= 0)
        return -1;
    id[n] = '\0';
    id[strcspn(id, "\r\n")] = '\0';
    snprintf(path, sizeof path, "/net/tcp/%s/ctl", id);
    s->ctl = open(path, O_WRONLY);
    snprintf(cmd, sizeof cmd, "connect 10.0.2.2 %d\n", port);
    if (s->ctl < 0 || write(s->ctl, cmd, strlen(cmd)) < 0)
        goto fail;
    snprintf(path, sizeof path, "/net/tcp/%s/data", id);
    s->data = open(path, O_RDWR);
    if (s->data >= 0)
        return 0;
fail:
    if (s->ctl >= 0) {
        int err = errno;

        (void) write(s->ctl, "close\n", 6); /* free the slot */
        close(s->ctl);
        errno = err;
    }
    s->ctl = -1;
    return -1;
}

static void sock_close(struct sock *s)
{
    if (s->data >= 0)
        close(s->data);
    if (s->ctl >= 0)
        close(s->ctl);
    s->data = s->ctl = -1;
}

static pthread_t main_tid;
static long step_deadline; /* CLOCK_MONOTONIC seconds, 0 when off */
/* Guards step_deadline, so the watchdog's test, clear and signal are one step
 * that a rearm for the next step cannot fall between.
 */
static pthread_mutex_t alarm_lock = PTHREAD_MUTEX_INITIALIZER;

static void on_alarm(int sig)
{
    (void) sig;
}

static long now_s(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long) ts.tv_sec;
}

/* Arm (seconds > 0) or disarm the SIGALRM that bounds one step. The watchdog
 * thread sends it: this libc has no signal-delivering timers yet.
 */
static void step_alarm(int seconds)
{
    pthread_mutex_lock(&alarm_lock);
    step_deadline = seconds > 0 ? now_s() + seconds : 0;
    pthread_mutex_unlock(&alarm_lock);
}

static void *watchdog(void *arg)
{
    (void) arg;
    for (;;) {
        pthread_mutex_lock(&alarm_lock);
        if (step_deadline && now_s() >= step_deadline) {
            step_deadline = 0;
            pthread_kill(main_tid, SIGALRM);
        }
        pthread_mutex_unlock(&alarm_lock);
        sleep(1);
    }
    return NULL;
}

static int write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t got = write(fd, buf, len);

        if (got <= 0)
            return -1;
        buf += got;
        len -= (size_t) got;
    }
    return 0;
}

/* Write the ID line and STREAM bytes, and close the data file at once. Returns
 * the stream bytes write() reported sent.
 */
static long send_and_close(const char *idline)
{
    struct sock s;
    long sent = 0;

    step_alarm(STEP_S);
    if (sock_open(&s, PORT_COUNT) != 0) {
        step_alarm(0);
        return -1;
    }
    if (write_all(s.data, idline, strlen(idline)) != 0)
        sent = -1;
    while (sent >= 0 && sent < STREAM) {
        size_t n = sizeof payload;
        ssize_t got;

        if (n > (size_t) (STREAM - sent))
            n = (size_t) (STREAM - sent);
        got = write(s.data, payload, n);
        if (got < 0 || (size_t) got != n)
            short_writes++;
        if (got <= 0)
            break;
        sent += got;
    }
    sock_close(&s);
    step_alarm(0);
    return sent;
}

/* The host's record of the stream idline names, into line. */
static int report(const char *idline, char *line, size_t size)
{
    struct sock s;
    size_t len = 0;
    ssize_t got;

    step_alarm(STEP_S);
    if (sock_open(&s, PORT_REPORT) != 0 ||
        write_all(s.data, idline, strlen(idline)) != 0)
        size = 1; /* read nothing: no record */
    while (len + 1 < size &&
           (got = read(s.data, line + len, size - 1 - len)) > 0) {
        len += (size_t) got;
        if (memchr(line, '\n', len))
            break;
    }
    line[len] = '\0';
    line[strcspn(line, "\r\n")] = '\0';
    sock_close(&s);
    step_alarm(0);
    return len > 0 ? 0 : -1;
}

int main(void)
{
    struct sigaction sa = {.sa_handler = on_alarm}; /* no SA_RESTART */
    pthread_t wd;
    char idline[32], want[48], line[64], name[48];
    int clean = 0;

    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, NULL);
    main_tid = pthread_self();
    if (pthread_create(&wd, NULL, watchdog, NULL) != 0) {
        tc_fail(&counts, "watchdog", "pthread_create failed");
        tc_summary(&counts);
        printf("lkl-netd-close-test: FAIL\n");
        return 1;
    }
    for (size_t i = 0; i < sizeof payload; i++)
        payload[i] = (char) (i * 7 + 3);
    for (int run = 0; run < RUNS; run++) {
        long sent;

        /* The pid keeps a record from an earlier boot of the same peer apart. */
        snprintf(idline, sizeof idline, "%d-%d\n", (int) getpid(), run + 1);
        snprintf(want, sizeof want, "%.*s %d fin", (int) strlen(idline) - 1,
                 idline, STREAM);
        sent = send_and_close(idline);

        snprintf(name, sizeof name, "close-keeps-tail-%d", run + 1);
        if (sent != STREAM) {
            char detail[64];

            snprintf(detail, sizeof detail, "wrote %ld of %d, errno %d", sent,
                     STREAM, errno);
            tc_fail(&counts, name, detail);
            break; /* a hung or broken slot would only repeat the failure */
        }
        if (report(idline, line, sizeof line) != 0) {
            tc_fail(&counts, name, "no record from the host");
            break;
        }
        printf("  INFO %s: host got \"%s\"\n", name, line);
        if (strcmp(line, want) == 0) {
            tc_ok(&counts, name);
            clean++;
        } else {
            tc_fail(&counts, name, line);
        }
    }
    printf("  INFO %d of %d streams arrived whole with a FIN\n", clean, RUNS);
    if (short_writes == 0) {
        tc_ok(&counts, "blocking-write-whole");
    } else {
        snprintf(line, sizeof line, "%d writes of 64 KiB failed or returned short",
                 short_writes);
        tc_fail(&counts, "blocking-write-whole", line);
    }
    tc_summary(&counts);
    if (tc_status(&counts, 1)) {
        printf("lkl-netd-close-test: FAIL\n");
        return 1;
    }
    printf("lkl-netd-close-test: PASS\n");
    return 0;
}
