/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * setup.
 *
 * The sequence is lifted almost verbatim from NVMe base spec §7.6.1,
 * "Initialization". We pick minimum-viable parameters: one 64-entry admin queue
 * pair, NVM command set, memory page size = MPSMIN reported by the controller.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/rtmux-core.h>

#include "nvme.h"

/* The CLOCK_MONOTONIC time ms milliseconds from now. */
static struct timespec deadline_in(uint32_t ms)
{
    struct timespec t;

    (void) clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += (time_t) (ms / 1000u);
    t.tv_nsec += (long) (ms % 1000u) * 1000000L;
    if (t.tv_nsec >= 1000000000L) {
        t.tv_sec++;
        t.tv_nsec -= 1000000000L;
    }
    return t;
}

static int deadline_passed(const struct timespec *t)
{
    struct timespec now;

    (void) clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec > t->tv_sec ||
           (now.tv_sec == t->tv_sec && now.tv_nsec >= t->tv_nsec);
}

/* Spin until (nvme_rd32(off) & mask) == want, or until CAP.TO expires (timeout
 * units are 500 ms per the spec). A fatal status ends the wait for a controller
 * to come up, but not the wait for it to stop, which is how one is cleared.
 *
 * Returns 0 on success, -1 on timeout.
 */
static int wait_csts_bit(nvme_ctrl_t *c,
                         uint32_t mask,
                         uint32_t want,
                         unsigned timeout_units)
{
    struct timespec sleep_ts = {.tv_sec = 0, .tv_nsec = 1000000 /* 1 ms */};
    const struct timespec deadline = deadline_in(timeout_units * 500u);

    for (;;) {
        /* Look at the clock first: the status is read once after the limit. */
        int late = deadline_passed(&deadline);
        uint32_t csts = nvme_rd32(c, NVME_REG_CSTS);

        if ((csts & mask) == want)
            return 0;
        if (late)
            break;
        if (want != 0 && (csts & NVME_CSTS_CFS)) {
            fprintf(stderr, "nvme: controller fatal status (CSTS=0x%x)\n",
                    csts);
            return -1;
        }
        nanosleep(&sleep_ts, NULL);
    }
    fprintf(stderr, "nvme: timeout waiting for CSTS mask=0x%x want=0x%x\n",
            mask, want);
    return -1;
}

/* Disable the controller and wait for it to report not-ready.
 *
 * Clears CC.EN and spins on CSTS.RDY going to 0 within CAP.TO. Parameters:
 *   c : controller instance
 * Return value: 0 on success, -1 on timeout.
 */
int nvme_reset(nvme_ctrl_t *c)
{
    uint64_t cap = nvme_rd64(c, NVME_REG_CAP);
    uint32_t cc = nvme_rd32(c, NVME_REG_CC);
    unsigned to = NVME_CAP_TO(cap);
    if (to == 0)
        to = 1; /* avoid a zero-length wait if CAP.TO reports 0 */

    /* If already disabled, still wait for RDY to observe 0. */
    nvme_wr32(c, NVME_REG_CC, cc & ~NVME_CC_EN);
    if (wait_csts_bit(c, NVME_CSTS_RDY, 0, to) != 0)
        return -1;
    c->live = 0;
    return 0;
}

/* Allocate the admin submission/completion queues and program the controller's
 * AQA/ASQ/ACQ registers to point at them.
 *
 * Parameters:
 *   c : controller instance (queue VAs/PAs and indices are filled in)
 * Return value: 0 on success, -1 on allocation or mapping failure.
 */
int nvme_setup_admin_queues(nvme_ctrl_t *c)
{
    off_t pa;

    /* Each queue gets a full 4 KiB page even though 64 × 16 = 1 KiB would be
     * enough for the CQ. MAP_ANON on a single page is guaranteed physically
     * contiguous under RTMux's no-lazy-alloc policy, and a page is the natural
     * unit to hand to the controller via ASQ/ACQ.
     */
    c->asq = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_NOCACHE,
                  MAP_ANON | MAP_SHARED, NOFD, 0);
    if (c->asq == MAP_FAILED) {
        fprintf(stderr, "nvme: mmap ASQ: %s\n", strerror(errno));
        return -1;
    }
    if (mem_offset(c->asq, NOFD, 4096, &pa, NULL) == -1) {
        fprintf(stderr, "nvme: mem_offset ASQ: %s\n", strerror(errno));
        return -1;
    }
    c->asq_phys = (uint64_t) pa;

    c->acq = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_NOCACHE,
                  MAP_ANON | MAP_SHARED, NOFD, 0);
    if (c->acq == MAP_FAILED) {
        fprintf(stderr, "nvme: mmap ACQ: %s\n", strerror(errno));
        return -1;
    }
    if (mem_offset(c->acq, NOFD, 4096, &pa, NULL) == -1) {
        fprintf(stderr, "nvme: mem_offset ACQ: %s\n", strerror(errno));
        return -1;
    }
    c->acq_phys = (uint64_t) pa;

    /* Zero both queues — CQ entries' Phase Tag starts at 0, so the first
     * completion (written as phase=1) is distinguishable.
     */
    memset(c->asq, 0, 4096);
    memset(c->acq, 0, 4096);

    c->asq_tail = 0;
    c->acq_head = 0;
    c->acq_phase = 1;
    c->next_cid = 0;

    /* Program AQA: both queue sizes are (QDEPTH - 1). */
    uint32_t aqa =
        ((NVME_ADMIN_QDEPTH - 1u) << 16) | ((NVME_ADMIN_QDEPTH - 1u) << 0);
    nvme_wr32(c, NVME_REG_AQA, aqa);
    nvme_wr64(c, NVME_REG_ASQ, c->asq_phys);
    nvme_wr64(c, NVME_REG_ACQ, c->acq_phys);

    /* The admin completion queue is host-read-only for its whole operational
     * life: the driver only reads CQEs and rings the CQ-head doorbell in BAR0
     * MMIO, while the controller DMA-writes completions. Drop host write
     * permission now, after the one-time zero above, so a stray CPU write into
     * the completion ring faults instead of silently corrupting completion
     * state. Keep PROT_NOCACHE so the mapping's cache attribute is unchanged.
     * Device DMA bypasses the CPU page table, so this guards against host bugs,
     * not the controller. The admin submission queue stays writable because the
     * driver writes command entries into it. If a future reset path re-zeroes
     * this page in place it must first mprotect it writable again or
     * reallocate. Failure is fatal: the isolation is the point, so a controller
     * that cannot lock its completion queue does not come up. The queues go
     * with the process.
     */
    if (mprotect(c->acq, 4096, PROT_READ | PROT_NOCACHE) == -1) {
        fprintf(stderr, "nvme: mprotect ACQ read-only: %s\n", strerror(errno));
        return -1;
    }

    return 0;
}

int nvme_gate_init(nvme_ctrl_t *c)
{
    pthread_condattr_t attr;
    int rc = pthread_condattr_init(&attr);
    unsigned made = 0;

    if (rc != 0)
        return -1;
    rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);

    for (; rc == 0 && made < 2; made++) {
        c->gate[made].done = 0;
        rc = pthread_mutex_init(&c->gate[made].mtx, NULL);
        if (rc != 0)
            break;
        rc = pthread_cond_init(&c->gate[made].cv, &attr);
        if (rc != 0) {
            (void) pthread_mutex_destroy(&c->gate[made].mtx);
            break;
        }
    }
    /* On a failure, undo the gates made whole before it. */
    while (rc != 0 && made-- > 0) {
        (void) pthread_cond_destroy(&c->gate[made].cv);
        (void) pthread_mutex_destroy(&c->gate[made].mtx);
    }
    (void) pthread_condattr_destroy(&attr);
    return rc == 0 ? 0 : -1;
}

/* Take the completion at the head of queue qid. The gate of the queue is held,
 * unless the IST does not run yet.
 *
 * The controller may be stopped, or stopping, once it has failed, so what it
 * still posts stays where it is: no doorbell is rung for it.
 *
 * Returns 1 with *cid and *status set, or 0 if there is none.
 */
static unsigned take_cqe(nvme_ctrl_t *c,
                         uint32_t qid,
                         uint16_t *cid,
                         uint16_t *status)
{
    nvme_cqe_t *cq = qid == 0 ? c->acq : c->iocq;
    uint32_t *head = qid == 0 ? &c->acq_head : &c->iocq_head;
    uint8_t *phase = qid == 0 ? &c->acq_phase : &c->iocq_phase;
    uint32_t qdepth = qid == 0 ? NVME_ADMIN_QDEPTH : NVME_IO_QDEPTH;
    volatile nvme_cqe_t *cqe = &cq[*head];
    uint16_t sf = cqe->status;

    if (atomic_load(&c->failed) || (sf & 1u) != *phase)
        return 0;

    /* Full hardware fence between the phase-bit check and the CQE-tail /
     * payload reads: volatile alone does not order them on RISC-V.
     */
    nvme_completion_fence();
    *cid = cqe->cid;
    *status = (uint16_t) (sf >> 1);

    *head = (*head + 1u) % qdepth;
    if (*head == 0)
        *phase ^= 1u;
    nvme_wr32(c, nvme_cq_dbl(c, qid), *head);
    return 1;
}

static unsigned drain_locked(nvme_ctrl_t *c, uint32_t qid)
{
    if (!take_cqe(c, qid, &c->gate[qid].cid, &c->gate[qid].status))
        return 0;
    c->gate[qid].done = 1;
    pthread_cond_signal(&c->gate[qid].cv);
    return 1;
}

unsigned nvme_drain_cq(nvme_ctrl_t *c, uint32_t qid)
{
    unsigned n;

    pthread_mutex_lock(&c->gate[qid].mtx);
    n = drain_locked(c, qid);
    pthread_mutex_unlock(&c->gate[qid].mtx);
    return n;
}

int nvme_stop(nvme_ctrl_t *c)
{
    atomic_store(&c->failed, 1);
    if (c->live) {
        nvme_wr32(c, NVME_REG_INTMS, ~0u);
        (void) nvme_reset(c);
    }
    return c->live ? -1 : 0;
}

/* Wait for the IST to report the completion of the command just sent on queue
 * qid, until deadline. Then look at the queue once: the completion may be there
 * and only its interrupt lost.
 *
 * Returns 1 with *cid and *status set, or 0 with c->failed set.
 */
static unsigned wait_gate(nvme_ctrl_t *c,
                          uint32_t qid,
                          const struct timespec *deadline,
                          uint16_t *cid,
                          uint16_t *status)
{
    unsigned done;
    int rc = 0;

    pthread_mutex_lock(&c->gate[qid].mtx);
    while (!c->gate[qid].done && rc == 0)
        rc = pthread_cond_timedwait(&c->gate[qid].cv, &c->gate[qid].mtx,
                                    deadline);
    if (!c->gate[qid].done && drain_locked(c, qid))
        fprintf(stderr, "nvme: qid=%u completion without an interrupt\n", qid);
    done = c->gate[qid].done != 0;
    *cid = c->gate[qid].cid;
    *status = c->gate[qid].status;
    if (!done)
        atomic_store(&c->failed, 1);
    pthread_mutex_unlock(&c->gate[qid].mtx);
    return done;
}

/* As wait_gate(), by polling: used during bringup before nvme_ist_start(). */
static unsigned wait_poll(nvme_ctrl_t *c,
                          uint32_t qid,
                          const struct timespec *deadline,
                          uint16_t *cid,
                          uint16_t *status)
{
    const struct timespec sleep_ts = {.tv_sec = 0, .tv_nsec = 1000 /* 1 us */};

    for (bool late = false;; late = deadline_passed(deadline)) {
        if (take_cqe(c, qid, cid, status))
            return 1;
        if (late)
            return 0;
        nanosleep(&sleep_ts, NULL);
    }
}

/* Submit one command on the given queue and wait for its completion.
 *
 * Assigns a CID, places the SQE, rings the doorbell, then either waits on the
 * per-queue gate (interrupt-driven, once the IST is up) or polls the CQ (during
 * bringup). At most one command is outstanding at a time.
 *
 * A command that does not complete in c->cmd_timeout_ms fails the controller,
 * and so does the completion of another one, since the one sent is then still
 * out. The caller must not touch the buffer of a command that returned -1.
 * Parameters:
 *   c   : controller instance
 *   qid : queue id (0 = admin, NVME_IO_QID = I/O)
 *   cmd : command to submit (cid is overwritten)
 * Return value: NVMe status field (>= 0) on completion, -1 if the controller
 *   has failed, by this command or an earlier one.
 */
int nvme_exec_cmd(nvme_ctrl_t *c, uint32_t qid, nvme_sqe_t *cmd)
{
    nvme_sqe_t *sq = qid == 0 ? c->asq : c->iosq;
    uint32_t *tail = qid == 0 ? &c->asq_tail : &c->iosq_tail;
    uint32_t qdepth = qid == 0 ? NVME_ADMIN_QDEPTH : NVME_IO_QDEPTH;
    uint16_t done_cid = 0, sf = 0;
    uint16_t cid;

    if (atomic_load(&c->failed))
        return -1;
    cid = c->next_cid++;

    /* Arm the gate BEFORE the doorbell so the IST can't signal completion into
     * a stale "done" state.
     */
    if (c->ist_ready) {
        pthread_mutex_lock(&c->gate[qid].mtx);
        c->gate[qid].done = 0;
        pthread_mutex_unlock(&c->gate[qid].mtx);
    }

    cmd->cid = cid;
    sq[*tail] = *cmd;
    *tail = (*tail + 1u) % qdepth;

    const struct timespec deadline = deadline_in(c->cmd_timeout_ms);

    nvme_doorbell_fence();
    nvme_wr32(c, nvme_sq_dbl(c, qid), *tail);

    if (!(c->ist_ready ? wait_gate : wait_poll)(c, qid, &deadline, &done_cid,
                                                &sf)) {
        fprintf(stderr, "nvme: qid=%u command cid=%u timed out\n", qid, cid);
    } else if (done_cid != cid) {
        fprintf(stderr, "nvme: qid=%u cqe cid mismatch (got %u want %u)\n", qid,
                done_cid, cid);
        atomic_store(&c->failed, 1);
    } else {
        return (int) sf;
    }
    fprintf(stderr, "nvme: controller marked failed, %s\n",
            nvme_stop(c) == 0 ? "stopped" : "and it does not stop");
    return -1;
}

/* Program CC and wait for the controller to report ready.
 *
 * Parameters:
 *   c : controller instance
 * Return value: 0 on success, -1 on timeout or fatal status.
 */
int nvme_enable(nvme_ctrl_t *c)
{
    uint64_t cap = nvme_rd64(c, NVME_REG_CAP);
    unsigned to = NVME_CAP_TO(cap);
    uint8_t mpsmin = NVME_CAP_MPSMIN(cap);
    if (to == 0)
        to = 1;

    /* Program CC:
     *   CSS   = NVM command set (0)
     *   MPS   = MPSMIN (host page size = 2^(12+MPSMIN)); on our
     *           targets MPSMIN is 0 (4 KiB), matching our allocations.
     *   AMS   = round-robin
     *   IOSQES/IOCQES = native entry sizes (6, 4)
     *   EN    = 1
     */
    uint32_t cc = NVME_CC_EN | NVME_CC_CSS_NVM |
                  ((uint32_t) mpsmin << NVME_CC_MPS_SHIFT) | NVME_CC_AMS_RR |
                  NVME_CC_IOSQES_64 | NVME_CC_IOCQES_16;
    c->live = 1;
    nvme_wr32(c, NVME_REG_CC, cc);

    return wait_csts_bit(c, NVME_CSTS_RDY, NVME_CSTS_RDY, to);
}
