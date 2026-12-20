/* SPDX-License-Identifier: Apache-2.0 */

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <sys/rtmux-core.h>
#include <sys/ioserv-private.h>
#include "api.h"
#include "internal.h"

static struct link registered = {.id = 7, .count = 1};

int *__get_errno_ptr(void)
{
    static int error;
    return &error;
}

struct link *_ioserv_link_query(int id, int countadj)
{
    assert(id == registered.id);
    registered.count += countadj;
    return &registered;
}

void _ioserv_link_return(struct link *link, int countadj)
{
    assert(link == &registered);
    link->count -= countadj;
}

/* The handle table refuses the binding with this errno; 0 if never asked. */
static int table_errno;
static int table_calls;

void *_ioserv_handle(struct _msg_info *info,
                     void *handle,
                     enum _ioserv_handle_type type)
{
    (void) info;
    assert(handle != NULL);
    assert(type == _IOSERV_HANDLE_SET);
    assert(table_errno != 0);
    table_calls++;
    errno = table_errno;
    return (void *) -1;
}

static int alloc_fails;

/* -Dcalloc renamed stdlib's declaration: the real one, for a binding. */
#undef calloc
void *calloc(size_t count, size_t size);

void *fail_binding_alloc(size_t count, size_t size)
{
    assert(count * size == sizeof(struct binding));
    return alloc_fails ? NULL : calloc(count, size);
}

int main(void)
{
    ioserv_context_t ctx = {.id = registered.id};

    alloc_fails = 1;
    assert(ioserv_backend_open_bind(&ctx, NULL, NULL) == -1);
    assert(errno == ENOMEM);
    assert(registered.count == 1);
    assert(table_calls == 0);

    /* The table's own reason reaches the caller: proc_wait takes EBUSY as the
     * binding its waiters share being in place already.
     */
    alloc_fails = 0;
    table_errno = EBUSY;
    assert(ioserv_backend_open_bind(&ctx, NULL, NULL) == -1);
    assert(errno == EBUSY);
    assert(table_calls == 1);
    assert(registered.count == 1);
    assert(ctx.bound == NULL);

    table_errno = ENOMEM;
    assert(ioserv_backend_open_bind(&ctx, NULL, NULL) == -1);
    assert(errno == ENOMEM);
    assert(table_calls == 2);
    return 0;
}
