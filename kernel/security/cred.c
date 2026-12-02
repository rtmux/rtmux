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

        /* Don't allow the prp sequence number to be zero.. */
        ++prp->seq;
        for (vec = &prp->fdcons;;) {
            for (i = 0; i < vec->nentries; ++i) {
                connect_t *cop;

                if ((cop = VECP2(cop, vec, i))) {
                    if (cop->type == TYPE_CONNECTION && cop->process == prp &&
                        (cop->flags & COF_NETCON) == 0) {
                        /* Seq connection to zero indicate DIRTY credentials */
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

/* Point *pcrp at a credential holding cip (NULL: none), sharing an interned one
 * when it matches and dropping the old link. The replacement is found or
 * allocated before the old link goes: on EAGAIN *pcrp still names the
 * credential it had, with its link, so a failed change leaves the process as it
 * was. Under cred_slock (credential_list and the links counts).
 */
int rdecl cred_set(credential_t **pcrp, struct _cred_info *cip)
{
    credential_t *old = *pcrp;
    credential_t *crp = NULL;
    unsigned size;
    struct _cred_info info;

    size = 0;
    if (cip) {
        /* Check to see if the number of groups passed is more than we were
         * compiled for.
         */
        if (cip->ngroups > NUM_ELTS(cip->grouplist)) {
            /* Only remember the number of groups set a compile time. */
            info = *cip;
            info.ngroups = NUM_ELTS(cip->grouplist);
            cip = &info;
        }
        size = (unsigned) (offsetof(struct _cred_info, grouplist) +
                           (cip->ngroups * sizeof(cip->grouplist[0])));
    }

    if (old) {
#ifndef NDEBUG
        if (old->links == 0)
            crash();
#endif

        /* If there was no change ignore the request. */
        if (cip && memcmp(&old->info, cip, size) == 0) {
            return EOK;
        }
    }

    if (cip) {
        /* Try and find an existing match and link to it first. */
        for (crp = credential_list; crp; crp = crp->next) {
            if (crp->info.ruid == cip->ruid &&
                memcmp(&crp->info, cip, size) == 0) {
                ++crp->links;
                break;
            }
        }

        /* No match so we need to create a new entry. */
        if (!crp) {
            if (inject_cred_alloc_fails() ||
                !(crp = object_alloc(0, &credential_souls)))
                return EAGAIN;
            crp->links = 1;
            memcpy(&crp->info, cip, size);
            crp->next = credential_list;
            credential_list = crp;
        }
    }

    /* Drop the old link now that the replacement is held, and free the old
     * entry if nothing uses it any more.
     */
    if (old && --old->links == 0) {
        LINK1_REM(credential_list, old, credential_t);
        object_free(0, &credential_souls, old);
    }
    *pcrp = crp;
    return EOK;
}
