/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include "ext-pid.h"

/* CRED_DIRTY has no caller left; the slot stays so the priv call ids keep their
 * numbers.
 */
void kext_cred_dirty(void *data)
{
    (void) data;
    kcall_err(get_active_thread(get_cpunum()), ENOSYS);
}

struct kcall_args_cred_get {
    pid_t pid;
    struct _cred_info *cip;
};

/* Copy a process's _cred_info, snapshot under cred_slock, to the caller. */
void kext_cred_get(void *data)
{
    struct kcall_args_cred_get *kap = data;
    struct _cred_info info;
    process_t *prp;

    if (!(prp = kext_lookup_pid(get_active_thread(get_cpunum()), kap->pid)))
        return;
    kspinlock_lock(&cred_slock);
    info = prp->cred->info;
    kspinlock_unlock(&cred_slock);
    rcu_read_unlock(&process_rcu);
    *kap->cip = info; /* roottask memory: no store under the lock */

    SETKSTATUS(get_active_thread(get_cpunum()), 0);
}

struct kcall_args_cred_set {
    pid_t pid;
    struct _cred_info *cip;
};

/* Mark a process's credentials dirty and install a new _cred_info, both under
 * cred_slock.
 */
void kext_cred_set(void *data)
{
    struct kcall_args_cred_set *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    int status;
    process_t *prp;

    if (!(prp = kext_pin_pid(act, kap->pid)))
        return;

    struct cred_spare spare = cred_spare_alloc();

    kspinlock_lock(&cred_slock);
    cred_dirty(prp);
    status = cred_set(prp, &prp->cred, kap->cip, &spare);
    kspinlock_unlock(&cred_slock);
    cred_spare_free(&spare);
    process_unpin(prp);
    SETKSTATUS(act, status);
}
