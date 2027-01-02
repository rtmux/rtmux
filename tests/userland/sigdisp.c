/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * sigdisp: report the signal state this image started with.
 *
 *   sigdisp           the dispositions of the terminal's signals, one line:
 *                     "sigdisp INT=DFL QUIT=DFL TSTP=DFL TTIN=DFL TTOU=DFL"
 *                     (IGN for one ignored, CAUGHT for one with a handler)
 *   sigdisp --state   "state dfl=<hex> ign=<hex> blk=<hex> auxign=<hex|none>
 *                     auxmask=<hex|none>": the signals at SIG_DFL, those at
 *                     SIG_IGN and those blocked, as sigset_t words (signal n
 *                     at bit n-1), and
 *                     the AT_RTMUX_SIGIGN and AT_RTMUX_SIGMASK words the
 *                     loader put in the aux vector, read from it directly,
 *                     before libc drops what no image may ignore or block
 *
 * The login shell of the tty tests' sigprobe account, and the child of the
 * syscall_testing case "spawn signal inheritance". Exits 0.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>

static const char *disp(int signo)
{
    struct sigaction sa;

    if (sigaction(signo, NULL, &sa) != 0)
        return "ERR";
    if (sa.sa_handler == SIG_DFL)
        return "DFL";
    return sa.sa_handler == SIG_IGN ? "IGN" : "CAUGHT";
}

static void aux_word(const uint64_t *av, uint64_t type, char *out, size_t len)
{
    snprintf(out, len, "none");
    for (; av[0] != AT_NULL; av += 2)
        if (av[0] == type)
            snprintf(out, len, "%#llx", (unsigned long long) av[1]);
}

int main(int argc, char *argv[])
{
    char **ep = argv + argc + 1; /* argv is NULL-terminated, envp follows */
    const uint64_t *av;
    unsigned long long dfl = 0, ign = 0, blk = 0;
    char auxign[24], auxmask[24];
    sigset_t mask;

    if (argc < 2 || strcmp(argv[1], "--state")) {
        printf("sigdisp INT=%s QUIT=%s TSTP=%s TTIN=%s TTOU=%s\n",
               disp(SIGINT), disp(SIGQUIT), disp(SIGTSTP), disp(SIGTTIN),
               disp(SIGTTOU));
        return 0;
    }
    while (*ep)
        ep++;
    av = (const uint64_t *) (ep + 1);
    aux_word(av, AT_RTMUX_SIGIGN, auxign, sizeof auxign);
    aux_word(av, AT_RTMUX_SIGMASK, auxmask, sizeof auxmask);
    (void) sigprocmask(SIG_BLOCK, NULL, &mask);
    for (int signo = 1; signo <= MAXSIG; signo++) {
        struct sigaction sa;

        if (sigaction(signo, NULL, &sa) == 0) {
            if (sa.sa_handler == SIG_IGN)
                ign |= 1ULL << (signo - 1);
            else if (sa.sa_handler == SIG_DFL)
                dfl |= 1ULL << (signo - 1);
        }
        if (sigismember(&mask, signo) == 1)
            blk |= 1ULL << (signo - 1);
    }
    printf("state dfl=%#llx ign=%#llx blk=%#llx auxign=%s auxmask=%s\n", dfl,
           ign, blk, auxign, auxmask);
    return 0;
}
