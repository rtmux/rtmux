/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The table of process slots and its lock-free lookups. Included by
 * root-process.h, which defines root_process_t.
 *
 * A slot is found by the pid's index, through a directory of chunks. The first
 * chunk is static: roottask's own slot is in use before anything can be
 * allocated. Another is mapped the first time a process gets an index in it
 * (root_process_init), before its slot is tagged, and is never given back, so a
 * slot once found stays where it is.
 */
#ifndef _ROOTTASK_ROOT_TABLE_H
#define _ROOTTASK_ROOT_TABLE_H

/* 4096 = PID_MASK+1, matching kernel/include/core/macros.h's PINDEX(). Bumping
 * this requires a coordinated bump of PID_MASK on the kernel side.
 */
#define ROOT_PROCESS_MAX 4096
#define ROOT_PINDEX(pid) ((unsigned) (pid) & 0xfff)

#define ROOT_CHUNK_SLOTS 64
#define ROOT_CHUNKS (ROOT_PROCESS_MAX / ROOT_CHUNK_SLOTS)

/* The directory: NULL where no process has had a slot yet. A chunk is stored
 * with release order once it is zeroed, and loaded with acquire order.
 */
extern root_process_t *root_process_chunk[ROOT_CHUNKS];

/* What a pid whose chunk is missing resolves to: a slot no process owns, as a
 * dead pid's is (tag 0). Nobody may keep anything in it. Look a slot up after
 * taking root_proc_lock(pid) to change it: looked up before, it can be this one
 * although the process came into being, and was locked, just after.
 */
extern root_process_t root_process_absent;

/* Slot i of the table, or root_process_absent. */
static inline root_process_t *root_slot(unsigned i)
{
    root_process_t *chunk = __atomic_load_n(
        &root_process_chunk[i / ROOT_CHUNK_SLOTS], __ATOMIC_ACQUIRE);

    return chunk ? &chunk[i % ROOT_CHUNK_SLOTS] : &root_process_absent;
}

/* Resolve a pid to its root_process_t slot.
 *
 * Never returns NULL; the slot may belong to a different generation, or to
 * nobody, if the caller is racing process creation or death.
 */
static inline root_process_t *root_proc(pid_t pid)
{
    return root_slot(ROOT_PINDEX(pid));
}

/* One past the highest slot a process has ever claimed: a walk of the table
 * ends there. It only grows, and it grows before the slot is tagged, so a walk
 * that asks again at each step meets every process a walk of all slots would.
 * The kernel gives a new process the lowest free index, so this is about the
 * most processes there have been at once.
 */
extern unsigned root_slot_top;

static inline unsigned root_slot_limit(void)
{
    return __atomic_load_n(&root_slot_top, __ATOMIC_ACQUIRE);
}

/* The pid that slot i is tagged with, or 0, read without a lock, for a walk of
 * the table: only a hint, which root_proc_lock(pid) confirms.
 */
static inline pid_t root_slot_pid(unsigned i)
{
    return __atomic_load_n(&root_slot(i)->pid, __ATOMIC_RELAXED);
}

#endif
