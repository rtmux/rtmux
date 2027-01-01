/* Exercise generation reuse before the old process's finalizer runs.
 * SPDX-License-Identifier: Apache-2.0
 */
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

/* Supply the slot's external dependencies while exercising its production
 * ownership and locking code, and its table of slots. A pid GEN higher is the
 * next generation in the same slot.
 */
#define _ROOTTASK_EXTERNS_H
#define _ROOTTASK_ROOT_PROCESS_H
#define GEN 4096
#define ROOTTASK_PID 1
#define EOK 0
#define crash() abort()
typedef struct {
    unsigned links;
    pid_t leader, pgrp;
    int fd;
} session_t;
typedef struct {
    pid_t pid;
    void *lock;
    unsigned rwlock_lock;
    unsigned exec_gen;
    unsigned long fault_owner;
    pid_t parent_pid;
    char *debug_name;
    session_t *session;
    pid_t pgrp;
    siginfo_t siginfo;
} root_process_t;
typedef struct {
    pid_t pgrp, sess_leader, sess_pgrp;
    int sess_fd;
    siginfo_t siginfo;
} root_proc_info_t;
#include "../../servers/roottask/include/root-table.h"
#define atomic_add_value(p, n) __atomic_fetch_add(p, n, __ATOMIC_RELAXED)
static void proc_slot_tag(root_process_t *p, pid_t pid)
{
    /* A walk must be able to reach a slot before it can be seen. */
    assert(pid == 0 || ROOT_PINDEX(pid) < root_slot_limit());
    assert(p != &root_process_absent);
    p->pid = pid;
    if (pid)
        p->exec_gen++;
}
static unsigned reaps, frees;
static void proc_pgrp_reap(pid_t pid)
{
    assert(pid > 0);
    ++reaps;
}
static void memcap_process_fini(root_process_t *p)
{
    assert(p->pid);
    ++frees;
}
static void proc_wait_free_slot(root_process_t *p)
{
    assert(p->pid);
}
static void proc_wait_boot(void)
{
}
static int proc_pgrp_boot(pid_t pid)
{
    (void) pid;
    return EOK;
}
static bool map_fails;
static int roottask_mmap_anon_user(size_t size, int prot, uintptr_t *va)
{
    void *p;

    (void) prot;
    if (map_fails)
        return ENOMEM;
    p = malloc(size);
    assert(p);
    memset(p, 0xa5, size); /* the kernel does not promise zeros */
    *va = (uintptr_t) p;
    return EOK;
}
static void root_mutex_init_pi(pthread_mutex_t *mutex)
{
    (void) mutex;
}
static void proc_session_unref(session_t *sep);
#include "../../servers/roottask/sys/root-process.c"

static void proc_session_unref(session_t *sep)
{
    assert(pthread_mutex_trylock(&slot_lock) == 0);
    assert(sep->links > 0);
    --sep->links;
    pthread_mutex_unlock(&slot_lock);
}

/* A slot in a chunk nobody has used: dead until claimed, and as before when its
 * memory cannot be had.
 */
static void missing_chunk(void)
{
    pid_t pid = ROOT_CHUNK_SLOTS * 3 + 5, sid = -1, pgrp = -1;
    unsigned top = root_slot_limit();

    assert(root_proc(pid) == &root_process_absent);
    assert(root_slot_pid(ROOT_PINDEX(pid)) == 0);
    assert(!root_process_fini(pid) && root_process_parent(pid) == 0);
    map_fails = true;
    assert(root_process_init(pid, 1) == ENOMEM);
    assert(root_proc(pid) == &root_process_absent && root_slot_limit() == top);
    assert(!root_process_fini(pid));
    root_process_ids(pid, &sid, &pgrp);
    assert(sid == -1 && pgrp == -1);

    map_fails = false;
    assert(root_process_init(pid, 1) == EOK);
    assert(root_slot_pid(ROOT_PINDEX(pid)) == pid);
    assert(root_slot_limit() == ROOT_PINDEX(pid) + 1);
    /* The chunks between are still missing, and the rest of this one is free. */
    for (unsigned i = ROOT_CHUNK_SLOTS; i < root_slot_limit() - 1; i++)
        assert(root_slot_pid(i) == 0);
    assert(!root_proc(pid)->lock && !root_proc(pid)->debug_name);

    /* A chunk stays once it is there. */
    map_fails = true;
    assert(!root_process_fini(pid));
    assert(root_process_init(pid + GEN, 1) == EOK);
    assert(!root_process_fini(pid + GEN));
    assert(root_process_absent.pid == 0);
}

int main(void)
{
    session_t old = {.links = 1}, next = {.links = 1};
    root_process_init(2, 1);
    assert(root_slot_limit() == 3);
    root_proc(2)->session = &old;
    root_proc(2)->lock = &old;
    root_proc(2)->debug_name = malloc(8);
    root_proc(2)->rwlock_lock = 5;
    root_proc(2)->fault_owner = 6;
    unsigned gen = root_proc(2)->exec_gen;
    root_process_init(2 + GEN, 3);
    assert(root_proc(2 + GEN)->rwlock_lock == 5 && root_proc(2 + GEN)->fault_owner == 6);
    assert(root_proc(2 + GEN)->exec_gen == gen + 1);
    assert(old.links == 0 && reaps == 1 && frees == 1);
    assert(root_proc(2 + GEN)->lock == &old && !root_proc(2 + GEN)->session);
    root_proc(2 + GEN)->session = &next;
    assert(!root_process_fini(2));
    assert(root_proc(2 + GEN)->pid == 2 + GEN && root_proc(2 + GEN)->parent_pid == 3);
    assert(next.links == 1);
    /* The caller drops the session, once, after it has let go of the slot. */
    assert(root_process_fini(2 + GEN) == &next && next.links == 1);
    proc_session_unref(&next);
    assert(!root_process_fini(2 + GEN));
    /* The mark keeps to the highest slot claimed, and never falls. */
    root_process_init(9, 1);
    assert(root_slot_limit() == 10);
    assert(!root_process_fini(9));
    root_process_init(2, 1);
    assert(!root_process_fini(2) && root_slot_limit() == 10);
    assert(next.links == 0 && reaps == 4 && frees == 4);
    missing_chunk();
    puts("process-slot-test: PASS");
    return 0;
}
