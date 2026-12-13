/* SPDX-License-Identifier: Apache-2.0 */

#include <assert.h>
#include <pthread.h>
#include <string.h>

#include "nvme-model.h"

static struct nvme_model *model;
static pthread_mutex_t model_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t reg32(uint32_t off)
{
    return *(volatile uint32_t *) (model->bar0 + off);
}

static void set_reg32(uint32_t off, uint32_t v)
{
    *(volatile uint32_t *) (model->bar0 + off) = v;
}

static void *host_ptr(uint64_t addr)
{
    return (void *) (uintptr_t) addr;
}

static void start_queue(unsigned qid, uint32_t depth)
{
    model->q[qid].depth = depth;
    model->q[qid].sq_head = 0;
    model->q[qid].cq_tail = 0;
    model->q[qid].phase = 1;
}

static uint16_t admin_command(const nvme_sqe_t *cmd)
{
    switch (cmd->opc) {
    case NVME_ADMIN_OP_IDENTIFY: {
        nvme_id_ctrl_t *id = host_ptr(cmd->prp1);

        assert(cmd->cdw10 == NVME_IDENT_CNS_CONTROLLER);
        memset(id, 0, sizeof *id);
        ((uint8_t *) id)[525] = model->vwc;
        return 0;
    }
    case NVME_ADMIN_OP_CREATE_IO_CQ:
        start_queue(1, (cmd->cdw10 >> 16) + 1);
        model->q[1].cq = host_ptr(cmd->prp1);
        return 0;
    case NVME_ADMIN_OP_CREATE_IO_SQ:
        assert(model->q[1].cq);
        model->q[1].sq = host_ptr(cmd->prp1);
        return 0;
    default:
        return 0x1; /* invalid command opcode */
    }
}

static uint16_t io_command(const nvme_sqe_t *cmd)
{
    switch (cmd->opc) {
    case NVME_NVM_OP_FLUSH:
        return model->flush_status;
    case NVME_NVM_OP_WRITE:
    case NVME_NVM_OP_READ:
        return 0;
    default:
        return 0x1;
    }
}

static void run_queue(unsigned qid)
{
    uint32_t tail = reg32(NVME_REG_DBS_BASE + 2u * qid * 4u);

    if (model->hang) {
        if (model->q[qid].sq && model->q[qid].sq_head != tail)
            model->held = 1;
        return;
    }
    while (model->q[qid].sq && model->q[qid].sq_head != tail) {
        const nvme_sqe_t *cmd = &model->q[qid].sq[model->q[qid].sq_head];
        nvme_cqe_t *cqe = &model->q[qid].cq[model->q[qid].cq_tail];
        uint16_t status;

        assert(model->nlog < NVME_MODEL_LOG);
        model->log[model->nlog++] =
            (struct nvme_model_cmd) {(uint8_t) qid, cmd->opc, cmd->nsid};
        status = qid == 0 ? admin_command(cmd) : io_command(cmd);
        model->q[qid].sq_head =
            (model->q[qid].sq_head + 1) % model->q[qid].depth;
        cqe->cid = (uint16_t) (cmd->cid + (model->wrong_cid ? 1 : 0));
        cqe->sq_id = (uint16_t) qid;
        cqe->sq_head = (uint16_t) model->q[qid].sq_head;
        cqe->status = (uint16_t) ((status << 1) | model->q[qid].phase);
        model->q[qid].cq_tail =
            (model->q[qid].cq_tail + 1) % model->q[qid].depth;
        if (model->q[qid].cq_tail == 0)
            model->q[qid].phase ^= 1;
    }
}

static void run(void)
{
    int enabled = (reg32(NVME_REG_CC) & NVME_CC_EN) || model->deaf;

    set_reg32(NVME_REG_CSTS, enabled ? NVME_CSTS_RDY : 0);
    if (!enabled)
        return;
    if (!model->q[0].sq) {
        start_queue(0, (reg32(NVME_REG_AQA) & 0xfff) + 1);
        model->q[0].sq = host_ptr(reg32(NVME_REG_ASQ) |
                                  (uint64_t) reg32(NVME_REG_ASQ + 4) << 32);
        model->q[0].cq = host_ptr(reg32(NVME_REG_ACQ) |
                                  (uint64_t) reg32(NVME_REG_ACQ + 4) << 32);
    }
    run_queue(0);
    run_queue(1);
}

void nvme_model_run(void)
{
    pthread_mutex_lock(&model_lock);
    run();
    pthread_mutex_unlock(&model_lock);
}

int nvme_model_nanosleep(const struct timespec *req, struct timespec *rem)
{
    (void) req;
    (void) rem;
    nvme_model_run();
    return 0;
}

void nvme_model_attach(struct nvme_model *m, nvme_ctrl_t *c)
{
    memset(m, 0, sizeof *m);
    model = m;
    /* CAP: 64-entry queues, a 500 ms ready timeout, 4-byte doorbell stride. */
    set_reg32(NVME_REG_CAP, 63u | 1u << 24);
    memset(c, 0, sizeof *c);
    c->bar0 = m->bar0;
    c->bar0_size = sizeof m->bar0;
    c->doorbell_stride = 4;
    c->cmd_timeout_ms = NVME_CMD_TIMEOUT_MS;
}
