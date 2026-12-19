/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* memcap_contend: two requests at different priorities on one process's
 * memory-handle table.
 *
 * Roottask keeps a process's memory handles in a capability table that two of
 * its pool threads can work on at once: a mapping by handle into a peer runs
 * under the peer's address-space lock, while a handle create or close runs
 * under the caller's. A low-priority thread here maps a handle into a child
 * over and over while a high-priority thread creates and closes handles, both
 * pinned to one hart. The high-priority thread sleeps a little between rounds,
 * so that it wakes while the low-priority one is somewhere in its request.
 * Each pool thread serving them runs at its client's priority, so when the
 * table was guarded by a bare spin lock, the high-priority one could spin on
 * one hart while the low-priority holder was preempted, and the case never
 * finished.
 *
 * A CONFIG_DEBUG_INJECT roottask can also hold the table for a while
 * (PGRP_WINDOW_MEMCAP): the low-priority mapping is held inside it, and the
 * high-priority create must wait for it and then succeed. Without the window
 * that part is skipped.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/memmsg.h>
#include <sys/mman.h>
#include <sys/procmsg.h>
#include <sys/rtmux-core.h>

#include "outcome.h"
#include "test.h"

#define MC_NAME "/rtmux-memcap-contend"
#define MC_PAGE 4096
#define MC_ROUNDS 300
#define MC_PRIO_LOW 10
#define MC_PRIO_HIGH 30
#define MC_HOLD_MS 400

/* A message aimed at another process's address space. */
struct mc_peer_map {
    struct _mem_peer peer;
    struct _mem_map map;
};

struct mc_peer_ctrl {
    struct _mem_peer peer;
    struct _mem_ctrl ctrl;
};

struct mc_state {
    int fd;
    pid_t child;
    uint64_t handle;
    int rounds;         /* the high-priority thread's */
    atomic_int stop;    /* the low-priority thread stops once this is set */
    int low_rounds;     /* how many mappings the low-priority thread made */
    int low_err, high_err;
    long high_wait_ms;
    int high_blocked; /* seen waiting in roottask while the table was held */
};

static void mc_peer_init(struct _mem_peer *peer, pid_t pid)
{
    peer->type = _MEM_PEER;
    peer->peer_msg_len = sizeof *peer;
    peer->pid = (uint32_t) pid;
}

/* Map handle into pid's address space; returns the address, or 0. */
static uint64_t mc_peer_map(pid_t pid, uint64_t handle)
{
    struct mc_peer_map msg;
    struct _mem_map_reply reply;

    memset(&msg, 0, sizeof msg);
    mc_peer_init(&msg.peer, pid);
    msg.map.type = _MEM_MAP;
    msg.map.len = MC_PAGE;
    msg.map.prot = PROT_READ | PROT_WRITE;
    msg.map.flags = MAP_SHARED;
    msg.map.fd = NOFD;
    msg.map.mem_handle = handle;
    memset(&reply, 0, sizeof reply);
    if (msg_sendnc(VM_COID, &msg, sizeof msg, &reply, sizeof reply) == -1)
        return 0;
    return reply.addr;
}

static int mc_peer_unmap(pid_t pid, uint64_t addr)
{
    struct mc_peer_ctrl msg;

    memset(&msg, 0, sizeof msg);
    mc_peer_init(&msg.peer, pid);
    msg.ctrl.type = _MEM_CTRL;
    msg.ctrl.subtype = _MEM_CTRL_UNMAP;
    msg.ctrl.addr = addr;
    msg.ctrl.len = MC_PAGE;
    return msg_sendnc(VM_COID, &msg, sizeof msg, 0, 0);
}

/* Low priority: map the shared handle into the child and take it out again,
 * until told to stop, at least once.
 */
static void *mc_low(void *raw)
{
    struct mc_state *s = raw;

    do {
        uint64_t addr;

        errno = 0;
        addr = mc_peer_map(s->child, s->handle);

        if (!addr)
            s->low_err = errno ? errno : EINVAL;
        else if (mc_peer_unmap(s->child, addr) == -1)
            s->low_err = errno;
        s->low_rounds++;
    } while (!s->low_err && !atomic_load(&s->stop));
    return NULL;
}

/* High priority: create a handle of this process's own and close it, with a
 * short sleep before each round that lets the low-priority thread in.
 */
static void *mc_high(void *raw)
{
    struct mc_state *s = raw;
    struct timespec start;

    (void) clock_gettime(CLOCK_MONOTONIC, &start);

    for (int i = 0; i < s->rounds && !s->high_err; i++) {
        uint64_t h;

        if (s->rounds > 1)
            sleep_ms(1);
        h = memobj_handle_from_fd(s->fd, RTMUX_CAP_MEM_MAP_READ);
        if (!h)
            s->high_err = errno ? errno : EINVAL;
        else if (memobj_handle_close(h) != EOK)
            s->high_err = errno ? errno : EINVAL;
    }
    s->high_wait_ms = ms_since(&start);
    atomic_store(&s->stop, 1);
    return NULL;
}

/* Run both threads; nonzero when both were created and joined. With held not
 * NULL, start the high-priority thread only once the low-priority mapping
 * holds the table, and report in *held whether it did; s->high_blocked then
 * says whether the high-priority request was seen blocked in roottask while
 * the table was still held.
 */
static int mc_run(struct mc_state *s, int *held)
{
    pthread_t lo, hi;

    atomic_store(&s->stop, held != NULL);
    s->low_rounds = s->low_err = s->high_err = s->high_blocked = 0;
    if (!condloan_create(&lo, MC_PRIO_LOW, mc_low, s))
        return 0;
    if (held) {
        *held = 0;
        for (int i = 0; i < 400 && !*held; i++) {
            *held = test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_MEMCAP);
            if (!*held)
                sleep_ms(5);
        }
    }
    if (!condloan_create(&hi, MC_PRIO_HIGH, mc_high, s)) {
        atomic_store(&s->stop, 1);
        (void) pthread_join(lo, NULL);
        return 0;
    }
    if (held && *held)
        s->high_blocked = test_thread_blocked(hi, STATE_REPLY) &&
                          test_window_arm(PGRP_WINDOW_ACTIVE, PGRP_WINDOW_MEMCAP);
    (void) pthread_join(hi, NULL);
    (void) pthread_join(lo, NULL);
    return 1;
}

void test_memcap_contend(void)
{
    struct mc_state s;
    char page[MC_PAGE];
    char detail[128];
    int hold = -1;
    int held = 0;
    int arm;

    memset(&s, 0, sizeof s);
    s.child = (pid_t) -1;
    (void) shm_unlink(MC_NAME);
    s.fd = shm_open(MC_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
    memset(page, 0, sizeof page);
    if (s.fd == -1 || pwrite(s.fd, page, MC_PAGE, 0) != MC_PAGE) {
        snprintf(detail, sizeof detail, "shm fixture errno %d", errno);
        test_fail("memcap_contend fixture", detail);
        goto out;
    }
    s.handle = memobj_handle_from_fd(
        s.fd, RTMUX_CAP_MEM_MAP_READ | RTMUX_CAP_MEM_MAP_WRITE);
    if (!s.handle) {
        snprintf(detail, sizeof detail, "handle create errno %d", errno);
        test_fail("memcap_contend fixture", detail);
        goto out;
    }
    s.child = test_hold_spawn("--getsid-hold", &hold);
    if (s.child == (pid_t) -1) {
        test_fail("memcap_contend fixture", "spawn the peer child");
        goto out;
    }
    if (test_pin_mask(1U) == -1) {
        test_fail("memcap_contend fixture", "pin to hart 0");
        goto out;
    }

    /* Both at once, many times over. */
    s.rounds = MC_ROUNDS;
    check(mc_run(&s, NULL), "memcap_contend threads run",
          "a contending thread could not be created");
    snprintf(detail, sizeof detail,
             "peer map errno %d after %d maps, own handle errno %d", s.low_err,
             s.low_rounds, s.high_err);
    check(!s.low_err && !s.high_err && s.low_rounds > 1,
          "memcap_contend both priorities finish", detail);

    /* The low-priority mapping holds the table; the high-priority create
     * waits for it rather than failing or spinning.
     */
    arm = test_jobctl_debug(PGRP_WINDOW_MEMCAP, MC_HOLD_MS);
    if (arm == ENOSYS) {
        test_skip("memcap_contend held table",
                  "no memcap window in this roottask");
    } else if (arm != EOK) {
        snprintf(detail, sizeof detail, "arming the window failed: %d", arm);
        test_fail("memcap_contend held table", detail);
    } else {
        s.rounds = 1;
        check(mc_run(&s, &held), "memcap_contend held threads run",
              "a contending thread could not be created");
        check(held, "memcap_contend the mapping held the table",
              "the window never opened");
        snprintf(detail, sizeof detail,
                 "peer map errno %d, own handle errno %d, waited %ld ms",
                 s.low_err, s.high_err, s.high_wait_ms);
        check(!s.low_err && !s.high_err, "memcap_contend held both succeed",
              detail);
        if (held) {
            check(s.high_blocked, "memcap_contend the create blocks while the table is held",
                  "the request was not seen waiting in roottask inside the window");
            check(s.high_wait_ms >= MC_HOLD_MS / 4,
                  "memcap_contend the create waits for the holder", detail);
        }
    }

out:
    test_hold_release(s.child, hold);
    if (s.handle)
        (void) memobj_handle_close(s.handle);
    if (s.fd != -1)
        (void) close(s.fd);
    (void) shm_unlink(MC_NAME);
}
