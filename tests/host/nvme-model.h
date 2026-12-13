/* SPDX-License-Identifier: Apache-2.0 */

/* A software NVMe controller for dev-nvme's queue code on the host: registers,
 * doorbells, one admin and one I/O queue pair. It runs when the driver sleeps
 * between two looks at a register or a completion queue, so build the driver
 * with -Dnanosleep=nvme_model_nanosleep.
 */
#ifndef NVME_MODEL_H
#define NVME_MODEL_H

#include <stdatomic.h>
#include <stdint.h>
#include <time.h>

#include "nvme.h"

#define NVME_MODEL_LOG 64

/* A command the controller took from a submission queue. */
struct nvme_model_cmd {
    uint8_t qid;
    uint8_t opc;
    uint32_t nsid;
};

struct nvme_model {
    _Alignas(8) uint8_t bar0[NVME_CTRL_REG_SIZE];
    uint8_t vwc;           /* the VWC byte of Identify Controller */
    uint16_t flush_status; /* the status every FLUSH completes with */
    atomic_int hang;       /* commands wait in their queue, not completed */
    int held;              /* one did */
    atomic_int deaf;       /* CC.EN = 0 does not stop it */
    int wrong_cid;         /* completions name another command */
    struct {
        const nvme_sqe_t *sq;
        nvme_cqe_t *cq;
        uint32_t depth;
        uint32_t sq_head;
        uint32_t cq_tail;
        uint8_t phase;
    } q[2];
    struct nvme_model_cmd log[NVME_MODEL_LOG];
    unsigned nlog;
};

/* Put m in its power-on state and point c's BAR at it. */
void nvme_model_attach(struct nvme_model *m, nvme_ctrl_t *c);

/* Let the controller work for a moment. */
void nvme_model_run(void);

int nvme_model_nanosleep(const struct timespec *req, struct timespec *rem);

#endif /* NVME_MODEL_H */
