/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <sys/ioserv-private.h>
#include "internal.h"

void *_ioserv_ocb(ioserv_context_t *ctp, struct _msg_info *info)
{
    struct binding *binding;

    if ((binding = (struct binding *) _ioserv_handle(
             info, 0, _IOSERV_HANDLE_FIND)) == (void *) -1) {
        return 0;
    }
    return binding->ocb;
}

/* One lookup of the binding info names, for its functions in *funcs and its ocb
 * in *ocb, both read under the table mutex so that they are of one binding.
 * Nothing keeps them: see ioserv_binding_find.
 *
 * Return value: 0, or -1 if info names no binding.
 */
int _ioserv_binding_find(struct _msg_info *info,
                         const ioserv_ops_t **funcs,
                         void **ocb)
{
    struct _ioserv_binding_copy copy;

    if (_ioserv_handle(info, &copy,
                       _IOSERV_HANDLE_FIND | _IOSERV_HANDLE_COPY) ==
        (void *) -1)
        return -1;
    *funcs = copy.funcs;
    *ocb = copy.ocb;
    return 0;
}
