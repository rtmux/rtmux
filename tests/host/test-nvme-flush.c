/* SPDX-License-Identifier: Apache-2.0 */

/* dev-nvme's answer to a sync request against the software controller: the
 * driver brings it up, writes, and is asked to make the writes durable. Then
 * the controller stops answering, or answers late, wrongly or without an
 * interrupt, and every wait has to end.
 */

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nvme-model.h"

#define NSID 7u

static struct nvme_model model;
static nvme_ctrl_t ctrl;

static void bringup(uint8_t vwc)
{
    static nvme_id_ctrl_t id;

    nvme_model_attach(&model, &ctrl);
    model.vwc = vwc;
    assert(nvme_reset(&ctrl) == 0);
    assert(nvme_setup_admin_queues(&ctrl) == 0);
    assert(nvme_enable(&ctrl) == 0);
    assert(nvme_identify_controller(&ctrl, &id) == 0);
    nvme_note_write_cache(&ctrl, &id);
    assert(nvme_create_io_queues(&ctrl) == 0);
    model.nlog = 0;
}

static void two_writes(void)
{
    void *buf = aligned_alloc(4096, 4096);

    assert(buf);
    assert(nvme_cmd_write(&ctrl, NSID, 0, 8, buf) == 0);
    assert(nvme_cmd_write(&ctrl, NSID, 8, 8, buf) == 0);
    free(buf);
}

#define LIMIT_MS 100u    /* the driver's limit for one command here */
#define RESET_MS 500u    /* the model's CAP.TO */
#define SLACK_MS 5000u   /* for a loaded host */

static uint64_t now_ms(void)
{
    struct timespec t;

    assert(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    return (uint64_t) t.tv_sec * 1000u + (uint64_t) t.tv_nsec / 1000000u;
}

static uint32_t reg(uint32_t off)
{
    return nvme_rd32(&ctrl, off);
}

/* A FLUSH that must fail the controller no sooner than the limit and no later
 * than the limit and one reset.
 */
static void flush_times_out(void)
{
    uint64_t start = now_ms(), took;

    assert(nvme_sync_cache(&ctrl, NSID) == EIO);
    took = now_ms() - start;
    assert(took >= LIMIT_MS && took < LIMIT_MS + RESET_MS + SLACK_MS);
    assert(ctrl.failed);
}

/* Nothing reaches a failed controller: no doorbell of either kind, no command
 * and no write to a buffer it may still use, even if it answers late.
 */
static void stays_failed(void)
{
    static nvme_id_ctrl_t id;
    const unsigned nlog = model.nlog;
    const uint32_t sq = reg(nvme_sq_dbl(&ctrl, NVME_IO_QID));
    const uint32_t cq = reg(nvme_cq_dbl(&ctrl, NVME_IO_QID));
    const uint32_t admin_sq = reg(nvme_sq_dbl(&ctrl, 0));
    const uint32_t tail = ctrl.iosq_tail, admin_tail = ctrl.asq_tail;
    void *buf = aligned_alloc(4096, 4096);

    assert(buf);
    model.hang = 0;
    nvme_model_run();

    /* A reset controller drops the command; a deaf one completes it now. */
    assert(model.nlog == nlog + (ctrl.live ? 1u : 0u));
    /* The gates exist once the interrupt is attached; before, nothing drains. */
    assert(!ctrl.ist_ready || nvme_drain_cq(&ctrl, NVME_IO_QID) == 0);
    assert(nvme_cmd_read(&ctrl, NSID, 0, 8, buf) == -1);
    assert(nvme_cmd_write(&ctrl, NSID, 0, 8, buf) == -1);
    assert(nvme_sync_cache(&ctrl, NSID) == EIO);
    assert(nvme_identify_controller(&ctrl, &id) == -1);
    assert(ctrl.iosq_tail == tail && ctrl.asq_tail == admin_tail);
    assert(reg(nvme_sq_dbl(&ctrl, NVME_IO_QID)) == sq);
    assert(reg(nvme_cq_dbl(&ctrl, NVME_IO_QID)) == cq);
    assert(reg(nvme_sq_dbl(&ctrl, 0)) == admin_sq);
    assert(reg(NVME_REG_INTMS) == ~0u);
    assert((reg(NVME_REG_CC) & NVME_CC_EN) == 0);
    free(buf);
}

/* The interrupt service thread: the controller raises its interrupt for what it
 * completed, unless that is lost.
 */
static atomic_int ist_stop, ist_lost;

static void *ist(void *arg)
{
    (void) arg;
    while (!atomic_load(&ist_stop)) {
        nvme_model_run();
        if (!atomic_load(&ist_lost)) {
            (void) nvme_drain_cq(&ctrl, 0);
            (void) nvme_drain_cq(&ctrl, NVME_IO_QID);
        }
        sched_yield();
    }
    return NULL;
}

static pthread_t ist_begin(void)
{
    pthread_t t;

    bringup(0x07);
    assert(nvme_gate_init(&ctrl) == 0);
    atomic_store(&ist_stop, 0);
    atomic_store(&ist_lost, 0);
    assert(pthread_create(&t, NULL, ist, NULL) == 0);
    ctrl.ist_ready = 1;
    assert(nvme_sync_cache(&ctrl, NSID) == EOK);
    ctrl.cmd_timeout_ms = LIMIT_MS;
    return t;
}

static void ist_end(pthread_t t)
{
    atomic_store(&ist_stop, 1);
    assert(pthread_join(t, NULL) == 0);
}

static void silent_controller(void)
{
    static nvme_id_ctrl_t id;
    uint64_t start;
    pthread_t t;

    /* Polling, as before the interrupt is attached. */
    for (int deaf = 0; deaf < 2; deaf++) {
        bringup(0x07);
        ctrl.cmd_timeout_ms = LIMIT_MS;
        model.hang = 1;
        model.deaf = deaf;
        flush_times_out();
        assert(model.held && ctrl.live == deaf);
        stays_failed();
    }

    /* Stopped by the driver, with no command out. */
    bringup(0x07);
    assert(ctrl.live && !ctrl.failed);
    assert(nvme_stop(&ctrl) == 0 && !ctrl.live);
    stays_failed();

    /* An admin command. */
    bringup(0x07);
    ctrl.cmd_timeout_ms = LIMIT_MS;
    model.hang = 1;
    start = now_ms();
    assert(nvme_identify_controller(&ctrl, &id) == -1);
    assert(now_ms() - start < LIMIT_MS + RESET_MS + SLACK_MS);
    assert(ctrl.failed && !ctrl.live);

    /* The completion of a command that was not sent. */
    bringup(0x07);
    model.wrong_cid = 1;
    assert(nvme_sync_cache(&ctrl, NSID) == EIO);
    assert(ctrl.failed && !ctrl.live);

    /* On interrupts: no completion at all. */
    for (int deaf = 0; deaf < 2; deaf++) {
        t = ist_begin();
        model.deaf = deaf;
        model.hang = 1;
        flush_times_out();
        ist_end(t);
        assert(model.held && ctrl.live == deaf);
        stays_failed();
    }

    /* A completion whose interrupt was lost is found at the limit, and the
     * controller goes on.
     */
    t = ist_begin();
    atomic_store(&ist_lost, 1);
    start = now_ms();
    assert(nvme_sync_cache(&ctrl, NSID) == EOK);
    assert(now_ms() - start >= LIMIT_MS);
    atomic_store(&ist_lost, 0);
    ctrl.cmd_timeout_ms = NVME_CMD_TIMEOUT_MS;
    assert(nvme_sync_cache(&ctrl, NSID) == EOK);
    assert(!ctrl.failed);
    ist_end(t);
}

int main(void)
{
    /* Without a volatile write cache there is nothing to send. The other bits
     * of the byte do not report one.
     */
    bringup(0x06);
    two_writes();
    assert(nvme_sync_cache(&ctrl, NSID) == EOK);
    assert(model.nlog == 2);
    assert(ctrl.flushes == 0 && ctrl.flush_errors == 0);

    /* With one: a single FLUSH of the namespace, after the writes. */
    bringup(0x07);
    two_writes();
    assert(nvme_sync_cache(&ctrl, NSID) == EOK);
    assert(model.nlog == 3);
    assert(model.log[0].opc == NVME_NVM_OP_WRITE);
    assert(model.log[1].opc == NVME_NVM_OP_WRITE);
    assert(model.log[2].qid == NVME_IO_QID);
    assert(model.log[2].opc == NVME_NVM_OP_FLUSH);
    assert(model.log[2].nsid == NSID);
    assert(ctrl.flushes == 1 && ctrl.flush_errors == 0);

    /* A FLUSH the controller fails is the caller's EIO. */
    model.flush_status = 0x6; /* internal error */
    assert(nvme_sync_cache(&ctrl, NSID) == EIO);
    assert(model.nlog == 4 && model.log[3].opc == NVME_NVM_OP_FLUSH);
    assert(ctrl.flushes == 2 && ctrl.flush_errors == 1);

    silent_controller();

    puts("nvme-flush-test: ok");
    return 0;
}
