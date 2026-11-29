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

/* Distinct holder pids a gated global channel records before its destroy falls
 * back to revoking in every process table (global_channel_t.gate_holders). The
 * gated channels in the tree have their creator and one or two clients as
 * holders; eight covers a server with a handful of delegated clients for 32
 * bytes in each global_channel_t. Past it destroy is still correct, only a walk
 * of every table, and /sys/kstats channel.gate_overflows counts each record
 * that overflowed.
 */
#define GLOBAL_CHANNEL_GATE_HOLDERS 8

/* Context of a gating cap minted over a global channel: the tag bit plus the
 * channel's global_channel_vector index, which fits the chid field (VECTOR_MAX,
 * asserted in kernel/ipc/channel-gate.c). A transfer recognizes a gating cap by
 * it and finds the channel in O(1) by the index, then checks the vector still
 * holds that object before touching it. The shape is bit 63 set and bits 16 to
 * 62 clear. An endpoint cap over a connection has a coid context, a 32-bit
 * value sign-extended at worst, and never has it: with bit 63 set, bits 32 to
 * 62 are set too.
 */
#define RTMUX_CAP_CONTEXT_CHANNEL_GATE (1ULL << 63)
#define RTMUX_CAP_CONTEXT_CHANNEL_GATE_CHID 0xffffULL

static inline int rtmux_cap_context_is_channel_gate(uint64_t context)
{
    return (context & ~RTMUX_CAP_CONTEXT_CHANNEL_GATE_CHID) ==
           RTMUX_CAP_CONTEXT_CHANNEL_GATE;
}

#endif
