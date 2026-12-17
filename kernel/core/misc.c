/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>

void rdecl kcall_err(thread_t *thp, int err)
{
    if (TYPE_MASK(thp->type) == TYPE_VTHREAD) {
        return;
    }

    /* Last error wins, so condvar code can override the mutex code's error. */
    SETKSTATUS(thp, -err);

    /* Only the first error of a kernel call skips ahead. */
    if (err != EOK && (thp->flags & RTMUX_FLG_THR_KCALL_ERR_SET) == 0) {
        atomic_or((volatile unsigned *) &thp->flags,
                  RTMUX_FLG_THR_KCALL_ERR_SET);
        thp->restart = NULL;
        timeout_stop(thp);
        SETKIP(thp, KIP(thp) + KCALL_ERR_SKIPAHEAD);
    }
}



int rdecl ksched_ok(thread_t *thp, int policy, const struct sched_param *param)
{
    if (param->sched_priority < 0 || param->sched_priority >= NUM_PRI)
        return EINVAL;
    if (param->sched_priority == 0 &&
        ((thp->process->flags & RTMUX_FLG_PROC_LOADING) != 0 ||
         thp->process->priv_caps == 0))
        return EINVAL;
    if (!(thp->process->priv_caps & RTMUX_PRIV_CAP_SCHED) &&
        param->sched_priority >= kopt.priv_prio)
        return EPERM;
    if (policy < RTMUX_SCHED_NOCHANGE || policy > SCHED_SPORADIC)
        return EINVAL;
    if (policy != SCHED_SPORADIC)
        return EOK;
    if (param->ss_max_repl < 1 || param->ss_max_repl > SS_REPL_MAX)
        return EINVAL;
    if (param->ss_low_priority <= 0 ||
        param->ss_low_priority > param->sched_priority)
        return EINVAL;
    if (timespec2nsec(&param->ss_repl_period) <
        timespec2nsec(&param->ss_init_budget))
        return EINVAL;
    return EOK;
}

/* pril (PRIority List): a doubly linked list in decreasing priority order,
 * except that the first entry of each priority (FLAG_HEAD) has its prev point
 * at the last entry of that priority (FLAG_TAIL) instead. FLAG_TAIL is
 * redundant but simplifies pril_rem(). Top lines are next, bottom lines prev:
 *
 *    H                   T      H T      H          T
 * ### ---> ### ---> ### ---> ### ---> ### ---> ###
 *    #9#      #9#      #9#      #7#      #6#      #6#
 * +- ### <--- ### <--- ###   +- ###   +- ### <--- ###
 * |                    ^     |  ^     |           ^
 * +--------------------+     +--+     +-----------+
 */

#define FLAG_TAIL (TYPE_FLAG_FIRST << 1)
#define FLAG_HEAD (TYPE_FLAG_FIRST << 2)

/* TYPE_FLAG_FIRST is an extra priority bit for front-of-queue inserts. */
#define PRIL_PRIORITY(p) \
    ((p)->priority + (((p)->type & TYPE_FLAG_FIRST) ? NUM_PRI : 0))

#if defined(CONFIG_DEBUG_PRIL)
static void pril_dump(const char *why, pril_head_t *ph, pril_t *bad)
{
    pril_t *p;
    int i;

    kprintf("\n*** PRIL CORRUPTION: %s ***\n", why);
    kprintf("  ph=%p ph->data=%p bad=%p\n", ph, ph->data, bad);
    if (bad)
        kprintf("  bad: type=0x%x prio=%u next=%p prev=%p\n", bad->type,
                bad->priority, bad->next.pril, bad->prev.pril);
    kprintf("  list walk:\n");
    for (p = ph->data, i = 0; p && i < 16; p = p->next.pril, ++i) {
        unsigned tmask = p->type & 0x0f; /* TYPE_TYPE_MASK */
        const char *tn = (tmask == 0)   ? "THREAD"
                         : (tmask == 1) ? "NOTIFICATION"
                         : (tmask == 3) ? "VTHREAD"
                         : (tmask == 6) ? "SYNCEVENT"
                                        : "??";
        kprintf("    [%d] %p %s type=0x%x prio=%u next=%p prev=%p", i, p, tn,
                p->type, p->priority, p->next.pril, p->prev.pril);
        if (tmask == 0) {
            thread_t *thp = (thread_t *) p;
            kprintf(" tid=%u pid=%u state=%u", thp->tid + 1,
                    thp->process ? thp->process->pid : 0, thp->state);
        }
        kprintf("\n");
    }
    if (p)
        kprintf("    ...(truncated)\n");
}

void pril_validate(pril_head_t *ph, pril_t *present, pril_t *not_present)
{
    pril_t **owner;
    pril_t *p;
    pril_t *n;

    owner = &ph->data;
    for (;;) {
        p = *owner;
        if (!p)
            break;
        if (p == not_present) {
            pril_dump("expected-absent entry is present", ph, p);
            crash();
        }
        if (p == present) {
            present = NULL;
        }
        if (p->type & FLAG_HEAD) {
            n = p->prev.prio_tail;
            if (PRIL_PRIORITY(p) != PRIL_PRIORITY(n)) {
                pril_dump("HEAD prev.prio_tail priority mismatch", ph, p);
                crash();
            }
        } else {
            if (p->prev.pril != owner) {
                pril_dump("non-HEAD prev.pril != owner", ph, p);
                crash();
            }
        }
        n = p->next.pril;
        if (p->type & FLAG_TAIL) {
            if (n && PRIL_PRIORITY(p) <= PRIL_PRIORITY(n)) {
                pril_dump("TAIL next has >= priority", ph, p);
                crash();
            }
        } else {
            /* Not-TAIL must have a successor at same priority. */
            if (!n) {
                pril_dump("non-TAIL with NULL next", ph, p);
                crash();
            }
            if (PRIL_PRIORITY(p) != PRIL_PRIORITY(n)) {
                pril_dump("non-TAIL priority mismatch with next", ph, p);
                crash();
            }
        }
        owner = &p->next.pril;
    }

    if (present) {
        pril_dump("expected-present entry is missing", ph, present);
        crash();
    }
}
#else
#define pril_validate(h, p, np)
#endif


#if !defined(pril_first)
void *rdecl pril_first(pril_head_t *ph)
{
    return ph->data;
}
#endif


#if !defined(pril_next)
void *rdecl pril_next(void *p)
{
    return ((pril_t *) p)->next.pril;
}
#endif



void *rdecl pril_find_insertion(pril_head_t *ph, unsigned priority)
{
    pril_t *head;
    pril_t *tail;
    pril_t **owner;
    unsigned n_prio;
    unsigned h_prio;

    pril_validate(ph, NULL, NULL);
    n_prio = (uint8_t) priority;
    if (priority & _NOTIFICATION_PRIO_BOOST)
        n_prio += NUM_PRI;
    owner = &ph->data;
    for (;;) {
        head = *owner;
        if (!head)
            break;
        h_prio = PRIL_PRIORITY(head);
        if (h_prio < n_prio)
            break;
        tail = head->prev.prio_tail;
        if (h_prio == n_prio) {
            return (priority & _NOTIFICATION_PRIO_HEAD) ? head : tail;
        }
        owner = &tail->next.pril;
    }
    return NULL;
}


void rdecl pril_add(pril_head_t *ph, void *d)
{
    pril_t *new = d;
    pril_t *head;
    pril_t *tail;
    pril_t **owner;
    unsigned n_prio;
    unsigned h_prio;

    pril_validate(ph, NULL, new);
    n_prio = PRIL_PRIORITY(new);
    owner = &ph->data;
    for (;;) {
        head = *owner;
        if (!head)
            goto new_level;
        h_prio = PRIL_PRIORITY(head);
        if (h_prio < n_prio)
            goto new_level;
        tail = head->prev.prio_tail;
        if (h_prio == n_prio)
            break;
        owner = &tail->next.pril;
    }

    head->prev.prio_tail = new;
    new->next.pril = tail->next.pril;
    new->type = (new->type &(uint8_t) ~FLAG_HEAD) | FLAG_TAIL;
    tail->type &= (uint8_t) ~FLAG_TAIL;
    tail->next.pril = new;
    new->prev.pril = &tail->next.pril;
    pril_validate(ph, new, NULL);
    return;

new_level:
    new->next.pril = head;
    new->type |= FLAG_HEAD | FLAG_TAIL;
    new->prev.prio_tail = new;
    *owner = new;
    pril_validate(ph, new, NULL);
    return;
}


void rdecl pril_rem(pril_head_t *ph, void *d)
{
    pril_t *p = d;
    pril_t *next;
    pril_t *t;
    pril_t *head;
    pril_t *tail;
    pril_t **owner;
    unsigned f;
    unsigned p_prio;

    pril_validate(ph, p, NULL);
    next = p->next.pril;
    f = p->type;
    if (f & (FLAG_HEAD | FLAG_TAIL)) {
        p_prio = PRIL_PRIORITY(p);
        owner = &ph->data;
        for (;;) {
            head = *owner;
            if (PRIL_PRIORITY(head) == p_prio)
                break;
            tail = head->prev.prio_tail;
            owner = &tail->next.pril;
        }
        if (!(f & FLAG_TAIL)) {
            /* just removing a head */
            *owner = next;
            next->prev.prio_tail = p->prev.prio_tail;
            next->type |= FLAG_HEAD;
        } else if (!(f & FLAG_HEAD)) {
            /* just removing a tail */
            owner = p->prev.pril;
            *owner = next;
            t = (pril_t *) ((uintptr_t) owner - offsetof(pril_t, next.pril));
            head->prev.prio_tail = t;
            t->type |= FLAG_TAIL;
        } else {
            /* totally removing a level */
            *owner = next;
        }
        p->type &= (uint8_t) ~(FLAG_HEAD | FLAG_TAIL);
    } else {
        owner = p->prev.pril;
        next->prev.pril = owner;
        *owner = next;
    }
    pril_validate(ph, NULL, p);
}
