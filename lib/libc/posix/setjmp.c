/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <setjmp.h>
#include <signal.h>
#include <string.h>
#include "signal-state.h"

/* Older headers set __flg to 1 without saving a signal mask. */
enum { JMP_SAVED_SIGMASK = 2 };

/* The assembly entry saves the caller's frame after this helper returns. The
 * mask saved is the caller's own, not another thread's pselect or handler.
 */
void __jmp_save_mask(jmp_buf env, int save)
    __attribute__((visibility("hidden")));
void __jmp_save_mask(jmp_buf env, int save)
{
    sigset_t mask;
    _Static_assert(sizeof(mask) <= sizeof(env[0].__msk),
                   "jmp_buf mask storage");
    env[0].__flg = 0;
    if (save) {
        __libc_signal_own_mask(&mask);
        memcpy(env[0].__msk, &mask, sizeof(mask));
        env[0].__flg = JMP_SAVED_SIGMASK;
    }
}

/* The register restore (_setjmp.S). */
void __jmp_restore(jmp_buf env, int val)
    __attribute__((visibility("hidden"), __noreturn__));

/* The savearea offset of the saved stack pointer (_setjmp.S layout). */
enum { JMP_SP_OFFSET = 8 };

/* Leave the frames below env's (__libc_signal_jump), with the mask env saved if
 * saved is set and it has one (_setjmp leaves __flg unset: _longjmp passes
 * saved 0), and jump.
 */
static __attribute__((__noreturn__)) void jmp_leave(jmp_buf env,
                                                    int val,
                                                    int saved)
{
    const void *sp;
    sigset_t mask;
    int set = saved && env[0].__flg == JMP_SAVED_SIGMASK;

    memcpy(&sp, (const char *) env[0].__jmpbuf_un.__savearea + JMP_SP_OFFSET,
           sizeof sp);
    if (set)
        memcpy(&mask, env[0].__msk, sizeof(mask));
    __libc_signal_jump(sp, set ? &mask : NULL);
    __jmp_restore(env, val);
}

void siglongjmp(sigjmp_buf env, int val)
{
    jmp_leave(env, val, 1);
}

void longjmp(jmp_buf env, int val)
{
    siglongjmp(env, val);
}

void _longjmp(jmp_buf env, int val)
{
    jmp_leave(env, val, 0);
}
