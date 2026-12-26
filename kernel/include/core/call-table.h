/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * KSYS_CALL_LIST -- every named kernel-call slot but the spares, each with its
 * handler and the short name CONFIG_TRACE_SYSCALLS prints. Used by:
 * - core/sys.c (the dispatch table)
 * - arch/riscv/trap-handler.c (the syscall trace names)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef KSYS_CALL_TBL_H
#define KSYS_CALL_TBL_H

/* X(SLOT, handler, name): slot __KSYS_<SLOT> of <sys/calls.h> runs
 * ksys_<handler>. A removed call that keeps its enum name is listed with
 * handler bad, so the trace still names it; a spare or unnamed slot is not
 * listed. Either way the slot runs ksys_bad, which fails with ENOSYS.
 * scripts/check-syscall-abi.py fails on a named non-spare slot with no row.
 */
#define KSYS_CALL_LIST(X)                                                 \
    X(NOP, nop, "nop")                                                    \
    X(TRACE_EVENT, trace_event, "trace_event")                            \
    X(PRIV, priv, "priv")                                                 \
    X(DBGPRINT, dbgprint, "dbgprint")                                     \
                                                                          \
    X(SYS_CPUPAGE_GET, sys_cpupage_get, "cpupage_get")                    \
    X(SYS_CPUPAGE_SET, sys_cpupage_set, "cpupage_set")                    \
                                                                          \
    X(MSG_CURRENT, msg_current, "msg_current")                            \
    X(MSG_SENDV, msg_sendv, "msg_sendv")                                  \
    X(MSG_SENDVNC, msg_sendv, "msg_sendvnc")                              \
    X(MSG_ERROR, msg_error, "msg_error")                                  \
    X(MSG_RECEIVEV, msg_receivev, "msg_recv")                             \
    X(MSG_REPLYV, msg_replyv, "msg_replyv")                               \
    X(MSG_READV, msg_readv, "msg_readv")                                  \
    X(MSG_WRITEV, msg_writev, "msg_writev")                               \
    X(MSG_READWRITEV, bad, "msg_rdwr") /* removed, ENOSYS */              \
    X(MSG_INFO, msg_info, "msg_info")                                     \
    X(MSG_SEND_NOTIFICATION, msg_sendnotification, "send_notification")   \
    X(MSG_DELIVER_EVENT, msg_deliver_event, "deliver_ev")                 \
    X(MSG_KEYDATA, msg_keydata, "msg_keydata")                            \
    X(MSG_READIOV, msg_readiov, "msg_readiov")                            \
    X(MSG_RECEIVENOTIFICATIONV, msg_receivev, "msg_rcvnotification")      \
    X(MSG_VERIFY_EVENT, msg_verify_event, "msg_verify_ev")                \
                                                                          \
    /* 26..34: the removed signal calls, then spares; no enum names. */   \
                                                                          \
    X(CHANNEL_CREATE, channel_create, "ch_create")                        \
    X(CHANNEL_DESTROY, channel_destroy, "ch_destroy")                     \
                                                                          \
    X(CONNECT_ATTACH, connect_attach, "con_attach")                       \
    X(CONNECT_DETACH, connect_detach, "con_detach")                       \
    X(CONNECT_SERVER_INFO, connect_server_info, "con_srvinfo")            \
    X(CONNECT_CLIENT_INFO, connect_client_info, "con_cliinfo")            \
    X(CONNECT_FLAGS, connect_flags, "con_flags")                          \
                                                                          \
    X(THREAD_CREATE, thread_create, "thr_create")                         \
    X(THREAD_DESTROY, thread_destroy, "thr_destroy")                      \
    X(THREAD_DESTROYALL, thread_destroyall, "thr_destroyall")             \
    X(THREAD_DETACH, thread_detach, "thr_detach")                         \
    X(THREAD_JOIN, thread_join, "thr_join")                               \
    X(THREAD_CANCEL, thread_cancel, "thr_cancel")                         \
    X(THREAD_CTL, thread_ctl, "thr_ctl")                                  \
                                                                          \
    X(INTERRUPT_ATTACH_THREAD, interrupt_attach_thread, "int_attach_thr") \
    X(INTERRUPT_ATTACH_EVENT, interrupt_attach_event, "int_attach_ev")    \
    X(INTERRUPT_DETACH, interrupt_detach, "int_detach")                   \
    X(INTERRUPT_WAIT, interrupt_wait, "int_wait")                         \
    X(INTERRUPT_MASK, interrupt_mask, "int_mask")                         \
    X(INTERRUPT_UNMASK, interrupt_unmask, "int_unmask")                   \
                                                                          \
    X(CLOCK_TIME, clock_time, "clock_time")                               \
    X(CLOCK_PERIOD, clock_period, "clock_period")                         \
    X(CLOCK_ID, clock_id, "clock_id")                                     \
                                                                          \
    X(TIMER_CREATE, timer_create, "timer_cre")                            \
    X(TIMER_DESTROY, timer_destroy, "timer_del")                          \
    X(TIMER_SETTIME, timer_settime, "timer_set")                          \
    X(TIMER_INFO, timer_info, "timer_info")                               \
    X(TIMER_TIMEOUT, timer_timeout, "timer_timeout")                      \
                                                                          \
    X(SYNC_CREATE, sync_create, "sync_create")                            \
    X(SYNC_DESTROY, sync_destroy, "sync_destroy")                         \
    X(SYNC_MUTEX_LOCK, sync_mutex_lock, "mtx_lock")                       \
    X(SYNC_MUTEX_UNLOCK, sync_mutex_unlock, "mtx_unlock")                 \
    X(SYNC_CONDVAR_WAIT, sync_condvar_wait, "cv_wait")                    \
    X(SYNC_CONDVAR_SIGNAL, sync_condvar_signal, "cv_signal")              \
    X(SYNC_SEM_POST, sync_sem_post, "sem_post")                           \
    X(SYNC_SEM_WAIT, sync_sem_wait, "sem_wait")                           \
    X(SYNC_CTL, sync_ctl, "sync_ctl")                                     \
    X(SYNC_MUTEX_REVIVE, sync_mutex_revive, "mtx_revive")                 \
                                                                          \
    X(SCHED_GET, sched_get, "sched_get")                                  \
    X(SCHED_SET, sched_set, "sched_set")                                  \
    X(SCHED_YIELD, sched_yield, "sched_yield")                            \
    X(SCHED_INFO, sched_info, "sched_info")                               \
                                                                          \
    X(SYNC_MUTEX_TRYLOCK, sync_mutex_trylock, "mtx_trylock")

#endif /* KSYS_CALL_TBL_H */
