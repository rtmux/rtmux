/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <pthread.h>
#include <sys/rtmux-core.h>
#include "cpucfg.h"
#include "pthread-ulock-debug.h"

int pthread_mutex_destroy(pthread_mutex_t *mutex)
{
    int ret = __rtmux_pthread_ret(sync_destroy_r((sync_t *) mutex));

    if (ret == EOK)
        __ulock_debug_forget(mutex);
    return ret;
}
