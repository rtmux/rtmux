/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { struct { char *name; } fdmem; } path_object_t;
static pthread_mutex_t fdmem_mutex;
static int callback_count;

static void memobj_lock(path_object_t *obp) { (void)obp; }

/* The extracted lock wrappers account mutex hold time; not under test here. */
static inline void fdmem_hold_begin(void) {}
static inline void fdmem_hold_end(void) {}

static void *compete(void *unused)
{
    int *result = unused;
    *result = pthread_mutex_trylock(&fdmem_mutex);
    if (*result == 0)
        pthread_mutex_unlock(&fdmem_mutex);
    return NULL;
}

/* Model the last-reference path: memobj_unlock -> object_done -> fdmem_done.
 * The competitor must be excluded during the nested fdmem_done hold.
 */
static void memobj_unlock(path_object_t *obp)
{
    pthread_t thread;
    int competing = -1;
    (void)obp;
    if (pthread_mutex_lock(&fdmem_mutex) != 0) {
        fputs("setname nested lock failed\n", stderr);
        abort();
    }
    assert(pthread_create(&thread, NULL, compete, &competing) == 0);
    assert(pthread_join(thread, NULL) == 0);
    assert(competing == EBUSY);
    assert(pthread_mutex_unlock(&fdmem_mutex) == 0);
    callback_count++;
}

#include "fdmem-setname.inc"

int main(void)
{
    pthread_mutexattr_t attr;
    path_object_t object = {0};
    assert(pthread_mutexattr_init(&attr) == 0);
    assert(pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK) == 0);
    assert(pthread_mutex_init(&fdmem_mutex, &attr) == 0);
    assert(pthread_mutexattr_destroy(&attr) == 0);
    assert(vm_fd_setname(&object, "mapped ELF") == 0);
    assert(callback_count == 1);
    assert(strcmp(object.fdmem.name, "mapped ELF") == 0);
    assert(pthread_mutex_trylock(&fdmem_mutex) == 0);
    assert(pthread_mutex_unlock(&fdmem_mutex) == 0);
    assert(pthread_mutex_destroy(&fdmem_mutex) == 0);
    free(object.fdmem.name);
    puts("fdmem setname last-reference locking: PASS");
    return 0;
}
