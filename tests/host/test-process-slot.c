/* Exercise generation reuse before the old process's finalizer runs.
 * SPDX-License-Identifier: Apache-2.0
 */
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>

/* Supply the slot's external dependencies while exercising its production
 * ownership and locking code. Two slots suffice to force a generation reuse.
 */
#define _ROOTTASK_EXTERNS_H
#define _ROOTTASK_ROOT_PROCESS_H
#define ROOT_PROCESS_MAX 2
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
#define ROOT_PINDEX(pid) ((unsigned) (pid) % ROOT_PROCESS_MAX)
#define root_proc(pid) (&root_process[ROOT_PINDEX(pid)])
#define atomic_add_value(p, n) __atomic_fetch_add(p, n, __ATOMIC_RELAXED)
extern unsigned root_slot_top;
static void proc_slot_tag(root_process_t *p, pid_t pid)
{
    /* A walk must be able to reach a slot before it can be seen. */
    assert(ROOT_PINDEX(pid) < root_slot_top);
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

int main(void)
{
    session_t old = {.links = 1}, next = {.links = 1};
    root_process_init(2, 1);
    assert(root_slot_top == ROOT_PINDEX(2) + 1);
    root_proc(2)->session = &old;
    root_proc(2)->lock = &old;
    root_proc(2)->debug_name = malloc(8);
    root_proc(2)->rwlock_lock = 5;
    root_proc(2)->fault_owner = 6;
    unsigned gen = root_proc(2)->exec_gen;
    root_process_init(4, 3);
    assert(root_proc(4)->rwlock_lock == 5 && root_proc(4)->fault_owner == 6);
    assert(root_proc(4)->exec_gen == gen + 1);
    assert(old.links == 0 && reaps == 1 && frees == 1);
    assert(root_proc(4)->lock == &old && !root_proc(4)->session);
    root_proc(4)->session = &next;
    assert(!root_process_fini(2));
    assert(root_proc(4)->pid == 4 && root_proc(4)->parent_pid == 3);
    assert(next.links == 1);
    /* The caller drops the session, once, after it has let go of the slot. */
    assert(root_process_fini(4) == &next && next.links == 1);
    proc_session_unref(&next);
    assert(!root_process_fini(4));
    /* The mark keeps to the highest slot claimed, and never falls. */
    root_process_init(3, 1);
    assert(root_slot_top == 2);
    assert(!root_process_fini(3));
    root_process_init(2, 1);
    assert(!root_process_fini(2) && root_slot_top == 2);
    assert(next.links == 0 && reaps == 4 && frees == 4);
    puts("process-slot-test: PASS");
    return 0;
}
