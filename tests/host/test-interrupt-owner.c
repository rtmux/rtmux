/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The per-process interrupt list (kernel/irq/owner.c) over stubbed kernel
 * types: link and unlink, a detach by id, a thread teardown's release and
 * hand-over of process-wide entries, and a detach racing a teardown, where each
 * entry must be released exactly once and the loser must see ESRCH.
 */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define INTERRUPT_OWNER_HOST_TEST
#define rdecl
#define EOK 0
#define RTMUX_INTR_FLAGS_PROCESS 0x04U /* internal/include/sys/rtmux-core.h */
#define NENT 16

typedef struct {
    pthread_mutex_t m;
    _Atomic(int) holder; /* tag of the holding thread, 0 when free */
} kspinlock_t;
typedef struct thread {
    int tid;
} thread_t;
typedef struct interrupt_entry {
    int id;
    thread_t *thread;
    unsigned flags;
    int kind;
} interrupt_t;
typedef struct process {
    kspinlock_t vec_slock;
    interrupt_t *interrupts;
    unsigned num_active_threads;
    thread_t *valid_thp;
} process_t;
typedef struct interrupt_soul {
    interrupt_t entry;
    interrupt_t *proc_next;
    interrupt_t **proc_pprev;
} interrupt_soul_t;
#define INTR_SOUL(itp) ((interrupt_soul_t *) (void *) (itp))

static _Thread_local int self_tag;

static void kspinlock_lock(kspinlock_t *l)
{
    pthread_mutex_lock(&l->m);
    atomic_store(&l->holder, self_tag);
}

static void kspinlock_unlock(kspinlock_t *l)
{
    assert(atomic_load(&l->holder) == self_tag);
    atomic_store(&l->holder, 0);
    pthread_mutex_unlock(&l->m);
}

static interrupt_soul_t souls[NENT];
static atomic_int released[NENT];
static process_t *release_prp;

/* Stand-ins for the kernel's attachment lock and heir pick: the heir here is
 * prp->valid_thp, which is what these tests set up.
 */
static kspinlock_t intr_attach_slock = {.m = PTHREAD_MUTEX_INITIALIZER};
static thread_t *interrupt_heir_locked(process_t *prp, thread_t *dying)
{
    (void) dying;
    return prp->valid_thp;
}

static atomic_int unlinked[NENT];

/* The handler drain: counted per thread, so a free can check one ran after
 * its unlink (flushes_at_unlink).
 */
static _Thread_local int flushes;
static int flushes_at_unlink[NENT];

/* Taken out of interrupt_vector and its level queue, with intr_attach_slock
 * held, in the same section as the claim off the owner's list.
 */
static void interrupt_unlink_locked(interrupt_t *itp)
{
    interrupt_soul_t *isp = INTR_SOUL(itp);

    assert(atomic_load(&intr_attach_slock.holder) == self_tag);
    assert(!isp->proc_pprev);
    flushes_at_unlink[isp - souls] = flushes;
    atomic_fetch_add(&unlinked[isp - souls], 1);
}

static void intrevent_flush(void)
{
    flushes++;
}

/* Freed with every lock dropped, once per entry, after its unlink and a
 * flush.
 */
static void interrupt_free(process_t *prp, interrupt_t *itp)
{
    interrupt_soul_t *isp = INTR_SOUL(itp);

    assert(prp == release_prp);
    assert(flushes > flushes_at_unlink[isp - souls]);
    assert(atomic_load(&prp->vec_slock.holder) != self_tag);
    assert(atomic_load(&intr_attach_slock.holder) != self_tag);
    assert(atomic_load(&unlinked[isp - souls]) == 1);
    atomic_fetch_add(&released[isp - souls], 1);
}

static void interrupt_reap(process_t *prp, interrupt_t *itp)
{
    intrevent_flush();
    interrupt_free(prp, itp);
}

/* An IST attachment that moved is handed to the replay, which runs with every
 * lock dropped.
 */
#define INTR_KIND_THREAD 1
static int replays;
static thread_t *replay_dying, *replay_heir;
static interrupt_t *replay_itp;

static void interrupt_heir_replay(process_t *prp,
                                  thread_t *dying,
                                  thread_t *heir,
                                  interrupt_t *moved,
                                  int id)
{
    assert(moved->id == id);
    replay_heir = heir;
    assert(atomic_load(&prp->vec_slock.holder) != self_tag);
    assert(atomic_load(&intr_attach_slock.holder) != self_tag);
    replay_dying = dying;
    replay_itp = moved;
    replays++;
}

void interrupt_proc_link(process_t *prp, interrupt_t *itp);
int interrupt_detach_entry(process_t *prp, unsigned index);
bool interrupt_detach_owned(process_t *prp, thread_t *thp);

#include "../../kernel/irq/owner.c"

static process_t proc = {.vec_slock = {.m = PTHREAD_MUTEX_INITIALIZER}};
static thread_t thr[2] = {{1}, {2}};

/* Attach n entries; entry i gets id 10 + i, bound to thread owner(i). */
static void attach(unsigned n, thread_t *(*owner)(unsigned), unsigned pflags)
{
    memset(souls, 0, sizeof souls);
    for (unsigned i = 0; i < NENT; i++) {
        atomic_store(&released[i], 0);
        atomic_store(&unlinked[i], 0);
    }
    proc.interrupts = NULL;
    release_prp = &proc;
    for (unsigned i = 0; i < n; i++) {
        souls[i].entry.id = (int) (10 + i);
        souls[i].entry.thread = owner(i);
        souls[i].entry.flags = (i & 1) ? pflags : 0;
        souls[i].entry.kind = INTR_KIND_THREAD;
        interrupt_proc_link(&proc, &souls[i].entry);
    }
}

static thread_t *alternate(unsigned i)
{
    return &thr[(i >> 1) & 1];
}

static unsigned list_len(void)
{
    unsigned n = 0;
    interrupt_t **pp = &proc.interrupts;

    for (interrupt_t *itp = proc.interrupts; itp;
         itp = INTR_SOUL(itp)->proc_next) {
        assert(INTR_SOUL(itp)->proc_pprev == pp);
        pp = &INTR_SOUL(itp)->proc_next;
        n++;
    }
    return n;
}

/* A detach releases its entry once; the second claimant sees ESRCH, as does an
 * id the process never attached. Unlinking the head, the middle and the tail
 * keeps the back links consistent.
 */
static void test_detach_entry(void)
{
    attach(5, alternate, 0);
    assert(list_len() == 5);
    assert(interrupt_detach_entry(&proc, 12) == EOK); /* middle */
    assert(released[2] == 1 && list_len() == 4);
    assert(interrupt_detach_entry(&proc, 12) == ESRCH);
    assert(released[2] == 1);
    assert(interrupt_detach_entry(&proc, 14) == EOK); /* head: linked last */
    assert(interrupt_detach_entry(&proc, 10) == EOK); /* tail */
    assert(list_len() == 2);
    assert(interrupt_detach_entry(&proc, 99) == ESRCH);
    assert(interrupt_detach_entry(&proc, 11) == EOK);
    assert(interrupt_detach_entry(&proc, 13) == EOK);
    assert(proc.interrupts == NULL);
    for (unsigned i = 0; i < 5; i++)
        assert(released[i] == 1);
}

/* A thread teardown with other threads still active releases that thread's
 * entries except a process-wide one, which moves to valid_thp; the last
 * thread's teardown releases every entry left. A detach after either finds
 * nothing.
 */
/* An exec (thp NULL) releases every entry of the process, a process-wide one
 * too, while threads remain: none is handed on.
 */
static void test_detach_owned_exec(void)
{
    attach(6, alternate, RTMUX_INTR_FLAGS_PROCESS);
    proc.num_active_threads = 1;
    proc.valid_thp = &thr[1];
    flushes = 0;
    assert(interrupt_detach_owned(&proc, NULL)); /* released, none moved */
    assert(flushes == 1); /* one drain for the whole pass */
    assert(proc.interrupts == NULL);
    for (unsigned i = 0; i < 6; i++)
        assert(released[i] == 1 && unlinked[i] == 1);
    assert(interrupt_detach_entry(&proc, 10) == ESRCH);
}

static void test_detach_owned(void)
{
    attach(8, alternate, RTMUX_INTR_FLAGS_PROCESS);
    proc.num_active_threads = 1;
    proc.valid_thp = &thr[1];
    replays = 0;
    flushes = 0;
    assert(interrupt_detach_owned(&proc, &thr[0])); /* 1 and 5 moved */
    assert(flushes == 1);
    assert(replays == 1 && replay_dying == &thr[0] && replay_heir == &thr[1] &&
           (replay_itp == &souls[1].entry || replay_itp == &souls[5].entry));
    /* thr[0] owns 0, 1, 4, 5; 1 and 5 are process-wide. */
    assert(released[0] == 1 && released[4] == 1);
    assert(released[1] == 0 && released[5] == 0);
    assert(souls[1].entry.thread == &thr[1] &&
           souls[5].entry.thread == &thr[1]);
    assert(list_len() == 6);
    assert(interrupt_detach_entry(&proc, 10) == ESRCH);

    proc.num_active_threads = 0;
    flushes = 0;
    assert(interrupt_detach_owned(&proc, &thr[1])); /* released the rest */
    assert(flushes == 1);
    assert(!interrupt_detach_owned(&proc, &thr[1])); /* nothing left */
    assert(flushes == 1); /* and no drain */
    assert(replays == 1); /* nothing moved, nothing replayed */
    assert(proc.interrupts == NULL);
    for (unsigned i = 0; i < 8; i++)
        assert(released[i] == 1);
    assert(interrupt_detach_entry(&proc, 11) == ESRCH);
}

struct racer {
    unsigned n;
    int ok, esrch;
};

static void *detacher(void *arg)
{
    struct racer *r = arg;

    self_tag = 2;
    for (unsigned i = 0; i < r->n; i++) {
        int e = interrupt_detach_entry(&proc, 10 + i);

        if (e == EOK)
            r->ok++;
        else if (e == ESRCH)
            r->esrch++;
    }
    return NULL;
}

static thread_t *first(unsigned i)
{
    (void) i;
    return &thr[0];
}

/* A detach racing the last thread's teardown: every entry is released once, by
 * whichever claims it first, and the detach gets ESRCH for each it lost.
 */
static void test_detach_races_teardown(void)
{
    for (int round = 0; round < 2000; round++) {
        struct racer r = {.n = NENT};
        pthread_t t;

        attach(NENT, first, 0);
        proc.num_active_threads = 0;
        assert(pthread_create(&t, NULL, detacher, &r) == 0);
        (void) interrupt_detach_owned(&proc, &thr[0]);
        pthread_join(t, NULL);
        assert(proc.interrupts == NULL);
        assert(r.ok + r.esrch == NENT);
        for (unsigned i = 0; i < NENT; i++)
            assert(released[i] == 1);
    }
}

int main(void)
{
    self_tag = 1;
    test_detach_entry();
    test_detach_owned();
    test_detach_owned_exec();
    test_detach_races_teardown();
    puts("interrupt-owner: PASS");
    return 0;
}
