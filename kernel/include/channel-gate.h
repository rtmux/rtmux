/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Gated global channel holder record and gating-cap context, shared by
 * objects.h, kernel/ipc/channel-gate.c and its host test.
 */
#ifndef _KERNEL_CHANNEL_GATE_H
#define _KERNEL_CHANNEL_GATE_H

#include <stdint.h>

/* Holder pids a gated global channel records before destroy falls back to
 * revoking in every process table (still correct, only slower; counted in
 * /sys/kstats channel.gate_overflows).
 */
#define GLOBAL_CHANNEL_GATE_HOLDERS 8

/* Gating-cap context: bit 63 set, bits 16..62 clear, the low bits the
 * global_channel_vector index (checked against the vector before use). A coid
 * context is a sign-extended 32-bit value, so with bit 63 set its bits 32..62
 * are set too and it never matches.
 */
#define RTMUX_CAP_CONTEXT_CHANNEL_GATE (1ULL << 63)
#define RTMUX_CAP_CONTEXT_CHANNEL_GATE_CHID 0xffffULL

static inline int rtmux_cap_context_is_channel_gate(uint64_t context)
{
    return (context & ~RTMUX_CAP_CONTEXT_CHANNEL_GATE_CHID) ==
           RTMUX_CAP_CONTEXT_CHANNEL_GATE;
}

#endif
