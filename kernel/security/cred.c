/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>

void rdecl cred_dirty(process_t *prp)
{
    if (++prp->seq == 0) {
        vector_t *vec;
        int i;

        /* Never zero: a zero connection seq marks dirty credentials. */
        ++prp->seq;
        for (vec = &prp->fdcons;;) {
            for (i = 0; i < vec->nentries; ++i) {
                connect_t *cop;

                if ((cop = VECP2(cop, vec, i))) {
                    if (cop->type == TYPE_CONNECTION && cop->process == prp &&
                        (cop->flags & COF_NETCON) == 0) {
                        cop->un.lcl.seq = 0;
                    }
                }
            }
            if (vec == &prp->chancons) {
                break;
            }
            vec = &prp->chancons;
        }
    }
}

/* The entry a cred_set may need, taken before cred_slock: a growing pool
 * reaches the heap allocator, which must not run interrupts-off. fresh is NULL
 * when there is no memory.
 */
struct cred_spare rdecl cred_spare_alloc(void)
{
    struct cred_spare spare = {.fresh = object_alloc(0, &credential_souls)};

    return spare;
}

/* Free, after cred_slock is released, the fresh entry cred_set left unused and
 * the entry it retired.
 */
void rdecl cred_spare_free(struct cred_spare *spare)
{
    if (spare->fresh)
        object_free(0, &credential_souls, spare->fresh);
    if (spare->retired)
        object_free(0, &credential_souls, spare->retired);
}

/* Drop *pcrp's link, if it names a credential. Takes cred_slock. */
void rdecl cred_drop(const process_t *prp, credential_t **pcrp)
{
    struct cred_spare spare = {0};

    if (!*pcrp)
        return;
    kspinlock_lock(&cred_slock);
    (void) cred_set(prp, pcrp, NULL, &spare);
    kspinlock_unlock(&cred_slock);
    cred_spare_free(&spare);
}

/* Point *pcrp at a credential holding cip (NULL: none), sharing an interned
 * match, else using spare->fresh; an old entry left without links goes to
 * spare->retired. The replacement is held before the old link drops, so EAGAIN
 * (no match, no fresh entry) leaves *pcrp as it was. prp is the process the
 * change is for (or a new child's creator). Under cred_slock.
 */
int rdecl cred_set(const process_t *prp,
                   credential_t **pcrp,
                   struct _cred_info *cip,
                   struct cred_spare *spare)
{
    credential_t *old = *pcrp;
    credential_t *crp = NULL;
    unsigned size;
    struct _cred_info info;

    size = 0;
    if (cip) {
        /* One copy: cip can be roottask memory, so ngroups is read once. */
        info = *cip;
        if (info.ngroups > NUM_ELTS(info.grouplist))
            info.ngroups = NUM_ELTS(info.grouplist);
        cip = &info;
        size = (unsigned) (offsetof(struct _cred_info, grouplist) +
                           (info.ngroups * sizeof(info.grouplist[0])));
    }

    if (old) {
#ifndef NDEBUG
        if (old->links == 0)
            crash();
#endif

        if (cip && memcmp(&old->info, cip, size) == 0) {
            return EOK;
        }
    }

    if (cip) {
        for (crp = credential_list; crp; crp = crp->next) {
            if (crp->info.ruid == cip->ruid &&
                memcmp(&crp->info, cip, size) == 0) {
                ++crp->links;
                break;
            }
        }

        if (!crp) {
            if (inject_cred_alloc_fails(prp) || !spare->fresh)
                return EAGAIN;
            crp = spare->fresh;
            spare->fresh = NULL;
            crp->links = 1;
            memcpy(&crp->info, cip, size);
            crp->next = credential_list;
            credential_list = crp;
        }
    }

    if (old && --old->links == 0) {
        LINK1_REM(credential_list, old, credential_t);
        spare->retired = old;
    }
    *pcrp = crp;
    return EOK;
}
