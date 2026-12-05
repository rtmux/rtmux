/* SPDX-License-Identifier: Apache-2.0 */

/* dev-nvme's answer to a sync request against the software controller: the
 * driver brings it up, writes, and is asked to make the writes durable.
 */

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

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

    puts("nvme-flush-test: ok");
    return 0;
}
