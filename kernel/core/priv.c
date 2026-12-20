/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * ksys_priv: kcall slot 2 (__KSYS_PRIV). syscall_priv(id, arg) passes a fixed
 * sub-ID from <private/priv-calls.h>; priv_table is the whitelist, gated per op
 * on process_t.priv_caps. No function pointer crosses the boundary.
 */

#include <core/globals.h>

/* Handlers report through SETKSTATUS on the active thread; the dispatcher
 * returns ENOERROR so the kcall framework leaves that status alone. A handler
 * compiled out is declared but never referenced.
 */
#define PRIV_PROTO_ROW(id, cap, phase, handler, gate) \
    extern void handler(void *);
RTMUX_PRIV_CALL_LIST(PRIV_PROTO_ROW)
#undef PRIV_PROTO_ROW

static void (*const priv_table[__KSYS_PRIV_NR])(void *) = {
#define PRIV_TABLE_ROW(id, cap, phase, handler, gate) \
    [__KSYS_PRIV_##id] = RTMUX_PRIV_IF_##gate(handler),
    RTMUX_PRIV_CALL_LIST(PRIV_TABLE_ROW)
#undef PRIV_TABLE_ROW
};

static const uint64_t priv_caps[__KSYS_PRIV_NR] = {
#define PRIV_CAP_ROW(id, cap, phase, handler, gate) \
    [__KSYS_PRIV_##id] = RTMUX_PRIV_CAP_##cap,
    RTMUX_PRIV_CALL_LIST(PRIV_CAP_ROW)
#undef PRIV_CAP_ROW
};

_Static_assert(sizeof(priv_table) / sizeof(priv_table[0]) == __KSYS_PRIV_NR,
               "priv_table size disagrees with __KSYS_PRIV_NR");
_Static_assert(sizeof(priv_caps) / sizeof(priv_caps[0]) == __KSYS_PRIV_NR,
               "priv_caps size disagrees with __KSYS_PRIV_NR");

int priv_check(process_t *prp, unsigned id)
{
    /* An unprivileged caller gets EPERM before the table is consulted, so it
     * cannot tell implemented sub-IDs from unbound ones (ENOSYS).
     */
    if (!prp || prp->priv_caps == 0)
        return EPERM;
    if (id >= __KSYS_PRIV_NR || !priv_table[id])
        return ENOSYS;
    if ((prp->priv_caps & priv_caps[id]) == 0)
        return EPERM;
    return EOK;
}

int priv_dispatch(process_t *prp, unsigned id, void *arg)
{
    int err;

    err = priv_check(prp, id);
    if (err != EOK)
        return err;
    priv_table[id](arg);
    return EOK;
}

int kdecl ksys_priv(thread_t *act, struct kcall_args_priv *kap)
{
    int err;

    err = priv_dispatch(act->process, (unsigned) kap->id, kap->arg);
    if (err != EOK)
        return err;

    return ENOERROR;
}

/* Slot 0: a no-op whose kernel exit processes async_flags. */
int kdecl ksys_nop(thread_t *act, struct kcall_args_null *kap)
{
    (void) act;
    (void) kap;
    return ENOERROR;
}
