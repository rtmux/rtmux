/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* test-util.h — the suite's helpers that need the /proc thread status type.
 * test.h stays free of system headers the host build of the pure-algorithm
 * suites does not have; the helpers declared there live in test-util.c too.
 */

#ifndef _RTMUX_TEST_UTIL_H
#define _RTMUX_TEST_UTIL_H

#include <stdbool.h>
#include <sys/procfs.h>
#include <sys/types.h>

#include "test.h"

/* /proc/<pid> opened read-only, or -1 with errno set. */
int test_proc_open(pid_t pid);

/* Thread tid's status through the /proc descriptor fd: EOK, ESRCH when tid
 * is gone (the kernel then reports the next thread, or none), or the devctl
 * error.
 */
int test_tid_status(int fd, int tid, procfs_status *st);

/* Thread tid's state (a STATE_* of sys/states.h) through fd, or -1. */
int test_tid_state(int fd, int tid);

/* A test_tid_wait condition: 1 once st is what the caller waits for, 0 to
 * look again, -1 to give up.
 */
typedef int test_tid_match_fn(const procfs_status *st, const void *arg);

/* Poll thread tid through fd every 10 ms, for ms milliseconds at most, until
 * match(st, arg) is 1. False when it never was, match gave up, or the thread
 * could not be read.
 */
bool test_tid_wait(int fd, int tid, int ms, test_tid_match_fn *match, const void *arg);

/* test_tid_wait for one state. */
bool test_tid_wait_state(int fd, int tid, int state, int ms);

/* test_tid_wait for a thread blocked in state (STATE_SEND, STATE_REPLY, or -1
 * for either) on connection coid.
 */
bool test_tid_wait_coid(int fd, int tid, int state, int coid, int ms);

#endif
