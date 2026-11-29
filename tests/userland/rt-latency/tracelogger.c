/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * tracelogger — drain the kernel instrumentation ring buffers.
 *
 * First increment of the §17 CTF exporter: prove the kernel trace data reaches
 * a userland consumer. The kernel/trace framework (CONFIG_INSTRUMENTATION)
 * records IPC/scheduling/timer events into per-CPU ring buffers with
 * cycle-accurate timestamps; the buffers are physically contiguous and
 * RTMUX_TRACE_ALLOCBUFFER hands back their physical address, so a root consumer
 * maps them with MAP_PHYS and reads the events directly (the QNX tracelogger
 * pattern).
 *
 * Flow: allocate the ring, map it, enable all classes, start tracing, then
 * drain by POLLING: RTMUX_TRACE_FLUSHBUFFER marks the current buffer
 * _TRACE_FLAGS_FLUSH and advances the ring, and naturally-filled buffers get
 * the same flag, so we scan the mapped ring for FLUSH'd buffers, count their
 * events, copy them out, and clear FLUSH to release them. Polling (rather than
 * waiting on the RTMUX_HOOK_TRACE notification) keeps this first increment
 * independent of the pseudo-interrupt attach path; a notification-driven drain
 * is a later optimization. A bounded loop keeps this a terminating self-test
 * rather than a resident logger. CTF/TSDL encoding for Trace Compass is a later
 * increment; here we only prove events flow.
 *
 * Draining and printing are separate. A buffer is copied out and released
 * before any of it is printed, and the records to print queue in a store that
 * is printed a chunk at a time with a drain between chunks. Printing a record
 * goes to the console over IPC, which is slow and itself traced: printing a
 * buffer in place held it, and every buffer behind it, for as long as the
 * printing took, so the kernel lapped the ring and dropped undrained buffers
 * (_TRACE_CLR_BUFF), the one being printed among them. A windowed capture then
 * lost the measure markers it keys on and, with them, its windows.
 */

#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/rtmux-core.h>
#include <sys/trace.h>

#define NBUF 16
#define MAX_WAITS 12
#define DUMP_EVENTS 1024 /* raw records to print per flushed buffer */
#define PRE_EVENTS 32

/* Records queued for printing: four rings' worth. A kcall capture, the densest,
 * peaks near two rings' worth when the final drain queues what the polls had
 * not printed yet.
 */
#define STORE_EVENTS (4 * NBUF * _TRACELEMENTS)
#define PRINT_CHUNK 64    /* records printed between two drains */
#define PRINT_BUDGET 1024 /* records printed per poll */
#define TERM_DRAIN_S 60   /* bound on the drain after SIGTERM */

struct raw_event {
    int buf;
    unsigned ev;
    uint32_t header;
    uint32_t data[3];
};

static int trace_class(unsigned header)
{
    return (int) (header & (0x1fU << 10));
}

static unsigned trace_user_event(unsigned header)
{
    return header & RTMUX_TRACE_USERLAST;
}

static int trace_is_lkl_measure(unsigned header)
{
    unsigned event;

    if (trace_class(header) != _TRACE_USER_C)
        return 0;
    event = trace_user_event(header);
    return event == RTMUX_TRACE_USER_LKL_MEASURE_BEGIN ||
           event == RTMUX_TRACE_USER_LKL_MEASURE_END ||
           event == RTMUX_TRACE_USER_LKL_MEASURE_WAKE;
}

/* Priority-inheritance boost events are sparse, so windowed capture keeps them
 * unconditionally rather than dropping them with the rest of the non-measure
 * stream; rt-trace-sched pairs each boost with its restore into a span.
 */
static int trace_is_pi_boost(unsigned header)
{
    if (trace_class(header) != _TRACE_SYSTEM_C)
        return 0;
    return (header & RTMUX_TRACE_USERLAST) == RTMUX_TRACE_SYS_PI_BOOST;
}

static void print_raw_event(const struct raw_event *ev)
{
    printf("tracelogger: buf %d ev %u header=%#x d=%#x,%#x,%#x\n", ev->buf,
           ev->ev, ev->header, ev->data[0], ev->data[1], ev->data[2]);
}

/* Issue a single-opcode trace control command. */
static int trace_cmd(unsigned opcode)
{
    unsigned cmd = opcode;
    return trace_event(&cmd);
}

/* Enable one trace class. */
static int trace_add_class(unsigned class)
{
    unsigned cmd[2] = {RTMUX_TRACE_ADDCLASS, class};
    return trace_event(cmd);
}

/* Set by SIGTERM: the workload being traced is done, so end the polling loop
 * early, drain what is left, and print the closing lines.
 */
static volatile sig_atomic_t stop_requested;
static sem_t term_sem; /* posted by SIGTERM to start the drain bound */

static void on_term(int sig)
{
    (void) sig;
    stop_requested = 1;
    (void) sem_post(&term_sem);
}

/* Bound the drain SIGTERM starts: a drain that has not finished TERM_DRAIN_S
 * seconds after the signal fails the capture instead of holding up the mode
 * that stopped it. The thread blocks until the signal, so it adds nothing to
 * the trace before then.
 */
static void *term_watchdog(void *arg)
{
    static const char msg[] =
        "\ntracelogger: FAIL drain did not finish within the SIGTERM bound\n";
    struct timespec bound = {.tv_sec = TERM_DRAIN_S, .tv_nsec = 0};

    (void) arg;
    while (sem_wait(&term_sem) == -1 && errno == EINTR)
        ;
    while (nanosleep(&bound, &bound) == -1 && errno == EINTR)
        ;
    (void) write(STDOUT_FILENO, msg, sizeof msg - 1);
    _exit(1);
}

static int pin_to_cpu0(void)
{
    struct {
        struct _thread_runmask hdr;
        unsigned mask[2];
    } runmask = {
        .hdr = {.size = 1U},
    };

    RMSK_SET(0, runmask.mask);
    RMSK_SET(0, runmask.mask + 1);
    return thread_ctl(RTMUX_TCTL_RUNMASK_GET_AND_SET_INHERIT, &runmask);
}

/* Drain state: what has been read of each ring slot, the windowed filter, and
 * the store of records waiting to be printed.
 */
struct drain {
    volatile tracebuf_t *ring;
    int windowed;
    int in_measure;
    unsigned long total_events;
    uint32_t seen_seq[NBUF];
    unsigned seen_events[NBUF];
    uint32_t min_seq;
    uint32_t max_seq;
    unsigned long fills; /* distinct buffer fills read */
    struct raw_event pre[PRE_EVENTS];
    unsigned pre_head;
    unsigned pre_count;
    struct raw_event *store;
    size_t store_head; /* next record to print */
    size_t store_count;
    unsigned long store_lost;
};

static void store_push(struct drain *d, const struct raw_event *raw)
{
    if (d->store_count == STORE_EVENTS) {
        d->store_lost++;
        return;
    }
    d->store[(d->store_head + d->store_count) % STORE_EVENTS] = *raw;
    d->store_count++;
}

static void pre_push(struct drain *d, const struct raw_event *raw)
{
    d->pre[d->pre_head] = *raw;
    d->pre_head = (d->pre_head + 1) % PRE_EVENTS;
    if (d->pre_count < PRE_EVENTS)
        d->pre_count++;
}

/* Queue one record for printing if the capture wants it. */
static void filter_event(struct drain *d, const struct raw_event *raw)
{
    int print = !d->windowed || trace_is_lkl_measure(raw->header) ||
                trace_is_pi_boost(raw->header) || d->in_measure;

    if (d->windowed && trace_is_lkl_measure(raw->header)) {
        unsigned event = trace_user_event(raw->header);

        if (event == RTMUX_TRACE_USER_LKL_MEASURE_BEGIN) {
            unsigned first = d->pre_head + PRE_EVENTS - d->pre_count;

            for (unsigned i = 0; i < d->pre_count; i++)
                store_push(d, &d->pre[(first + i) % PRE_EVENTS]);
            d->in_measure++;
        } else if (event == RTMUX_TRACE_USER_LKL_MEASURE_END &&
                   d->in_measure > 0) {
            d->in_measure--;
        }
    }
    if (print)
        store_push(d, raw);
    if (d->windowed)
        pre_push(d, raw);
}

/* Filter every FLUSH'd buffer straight from the ring into the store and release
 * it. Filtering only copies records into memory, so a buffer goes back to the
 * kernel as soon as it has been read, however long printing from the store
 * takes afterwards.
 *
 * The buffers are filtered in fill order (seq_buff_num), not slot order: the
 * ring wraps, and the writer skips a slot it finds still flagged, so a window
 * that begins in a late slot can end in an earlier one. The windowed filter
 * pairs each BEGIN with the END after it, and seeing the END first would leave
 * the window open past its end and pair the next END with the wrong BEGIN. A
 * flagged buffer is the consumer's until its flag is cleared, so its header and
 * events hold still while the drain sorts and reads them.
 */
static void drain_ring(struct drain *d)
{
    int order[NBUF];
    int nf = 0;

    for (int b = 0; b < NBUF; b++) {
        uint32_t seq = d->ring[b].h.seq_buff_num;
        int i;

        if (!(d->ring[b].h.flags & _TRACE_FLAGS_FLUSH))
            continue;
        i = nf++;
        while (i > 0 &&
               (int32_t) (d->ring[order[i - 1]].h.seq_buff_num - seq) > 0) {
            order[i] = order[i - 1];
            i--;
        }
        order[i] = b;
    }

    for (int i = 0; i < nf; i++) {
        int b = order[i];
        volatile tracebuf_t *tb = &d->ring[b];
        uint32_t seq = tb->h.seq_buff_num;
        unsigned n = tb->h.num_events;
        unsigned start = seq == d->seen_seq[b] ? d->seen_events[b] : 0;

        if (n > _TRACELEMENTS)
            n = _TRACELEMENTS;
        if (start < n && seq != d->seen_seq[b]) {
            if (d->fills == 0 || seq < d->min_seq)
                d->min_seq = seq;
            if (d->fills == 0 || seq > d->max_seq)
                d->max_seq = seq;
            d->fills++;
        }
        if (start < n)
            d->total_events += n - start;
        for (unsigned e = start; e < n && (d->windowed || e < DUMP_EVENTS);
             e++) {
            volatile traceevent_t *ev = &tb->data[e];
            struct raw_event raw = {
                .buf = b,
                .ev = e,
                .header = ev->header,
                .data = {ev->data[0], ev->data[1], ev->data[2]},
            };

            filter_event(d, &raw);
        }
        if (start < n) {
            d->seen_seq[b] = seq;
            d->seen_events[b] = n;
        }
        tb->h.flags &= ~(uint32_t) _TRACE_FLAGS_FLUSH; /* release */
    }
}

/* Print up to budget queued records. With drain set, the ring is drained
 * between chunks so the console output never holds a buffer the kernel needs
 * back.
 */
static void print_store(struct drain *d, size_t budget, int drain)
{
    while (d->store_count > 0 && budget > 0) {
        size_t chunk = budget < PRINT_CHUNK ? budget : PRINT_CHUNK;

        for (; chunk > 0 && d->store_count > 0; chunk--, budget--) {
            print_raw_event(&d->store[d->store_head]);
            d->store_head = (d->store_head + 1) % STORE_EVENTS;
            d->store_count--;
        }
        if (drain)
            drain_ring(d);
    }
}

int main(int argc, char **argv)
{
    uint64_t paddr = 0;
    unsigned alloc_cmd[4];
    size_t maplen = (size_t) NBUF * _TRACEBUFSIZE;
    unsigned long min_events = 32;
    unsigned long max_waits = MAX_WAITS;
    int kcall_only = 0;
    unsigned long lost_buffers = 0;
    struct drain *d;
    struct timespec nap = {.tv_sec = 0,
                           .tv_nsec = 20 * 1000 * 1000}; /* 20 ms */

    d = calloc(1, sizeof(*d));
    if (d)
        d->store = malloc(STORE_EVENTS * sizeof(*d->store));
    if (!d || !d->store) {
        puts("tracelogger: FAIL no memory for the drain store");
        return 1;
    }
    if (argc > 1) {
        min_events = strtoul(argv[1], NULL, 0);
    }
    if (argc > 2) {
        max_waits = strtoul(argv[2], NULL, 0);
        if (max_waits == 0)
            max_waits = MAX_WAITS;
    }
    if (argc > 3 && !strcmp(argv[3], "windowed"))
        d->windowed = 1;

    /* "kcall" enables only the kernel-call exit class, so no other class emits
     * a ring event inside the window the trap dispatcher measures. Every other
     * mode uses ADDALLCLASSES, where the message handlers emit COMM and
     * thread-state events mid-call and the per-call cost rows would be
     * measuring the ring as much as the handler.
     */
    if (argc > 3 && !strcmp(argv[3], "kcall"))
        kcall_only = 1;
    if (argc > 4) {
        unsigned long poll_ns = strtoul(argv[4], NULL, 0);

        if (poll_ns > 0 && poll_ns < 1000000000UL)
            nap.tv_nsec = (long) poll_ns;
    }
    {
        struct sigaction sa;
        pthread_t dog;

        if (sem_init(&term_sem, 0, 0) == -1 ||
            (errno = pthread_create(&dog, NULL, term_watchdog, NULL)) != 0) {
            printf("tracelogger: FAIL drain watchdog: %s\n", strerror(errno));
            return 1;
        }
        (void) pthread_detach(dog);
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_term;
        sa.sa_flags = SA_RESTART;
        (void) sigemptyset(&sa.sa_mask);
        if (sigaction(SIGTERM, &sa, NULL) == -1) {
            printf("tracelogger: FAIL sigaction: %s\n", strerror(errno));
            return 1;
        }
    }
    if (pin_to_cpu0() == -1) {
        printf("tracelogger: FAIL pin cpu0: %s\n", strerror(errno));
        return 1;
    }

    /* 1. Allocate the kernel trace ring; the kernel writes its physical address
     * into paddr. The pointer &paddr occupies alloc_cmd[2..3] on LP64.
     */
    alloc_cmd[0] = RTMUX_TRACE_ALLOCBUFFER;
    alloc_cmd[1] = NBUF;
    *(uint64_t **) &alloc_cmd[2] = &paddr;
    if (trace_event(alloc_cmd) == -1) {
        printf("tracelogger: FAIL ALLOCBUFFER: %s\n", strerror(errno));
        return 1;
    }
    if (paddr == 0) {
        puts("tracelogger: FAIL ALLOCBUFFER returned no physical address");
        return 1;
    }

    /* 3. Map the ring's physical pages into our address space. */
    d->ring = mmap(NULL, maplen, PROT_READ | PROT_WRITE | PROT_NOCACHE,
                   MAP_PHYS | MAP_SHARED, NOFD, (off_t) paddr);
    if (d->ring == MAP_FAILED) {
        printf("tracelogger: FAIL mmap ring @%#lx: %s\n", (unsigned long) paddr,
               strerror(errno));
        return 1;
    }

    /* 3. Enable the trace classes and start recording. */
    if ((kcall_only ? trace_add_class(RTMUX_TRACE_KCALLEXIT)
                    : trace_cmd(RTMUX_TRACE_ADDALLCLASSES)) == -1 ||
        trace_cmd(RTMUX_TRACE_START) == -1) {
        printf("tracelogger: FAIL start tracing: %s\n", strerror(errno));
        return 1;
    }

    /* 4. Drain by polling: force the current buffer out, nap to let the boot
     * workload generate IPC, then copy out the FLUSH'd buffers and print what
     * the capture queued, a bounded amount per poll. The poll count bounds the
     * capture; SIGTERM ends it as soon as the traced workload is done.
     */
    for (unsigned long w = 0; w < max_waits && !stop_requested &&
                              (min_events == 0 || d->total_events < min_events);
         w++) {
        /* Force any partially-filled buffer out so the self-test does not
         * depend on ~1000 events accumulating to fill a whole 16 KiB buffer.
         */
        (void) trace_cmd(RTMUX_TRACE_FLUSHBUFFER);
        (void) nanosleep(&nap, NULL);
        drain_ring(d);
        print_store(d, PRINT_BUDGET, 1);
    }

    /* Take what the current buffer holds, stop, then print the rest without
     * draining: with tracing off the output adds nothing to the ring.
     */
    (void) trace_cmd(RTMUX_TRACE_FLUSHBUFFER);
    drain_ring(d);
    (void) trace_cmd(RTMUX_TRACE_STOP);
    print_store(d, (size_t) -1, 0);
    (void) trace_cmd(RTMUX_TRACE_DEALLOCBUFFER);

    if (d->total_events == 0) {
        puts("tracelogger: FAIL no events captured");
        return 1;
    }

    /* A capture that lost records fails: a buffer the kernel dropped before it
     * was drained leaves a hole in the fill sequence numbers, and a full store
     * dropped records before they were printed. Either way the windows and rows
     * built from the log would be missing data without a word.
     */
    printf("tracelogger: captured %lu events\n", d->total_events);
    if (d->fills > 0 && d->max_seq - d->min_seq + 1U > d->fills)
        lost_buffers =
            (unsigned long) (d->max_seq - d->min_seq + 1U) - d->fills;
    if (lost_buffers || d->store_lost) {
        printf(
            "tracelogger: FAIL lost %lu buffers before they were drained, "
            "%lu records to a full store\n",
            lost_buffers, d->store_lost);
        return 1;
    }
    puts("tracelogger: PASS");
    return 0;
}
