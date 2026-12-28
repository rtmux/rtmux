/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * auxv-probe: count the AT_PAGESZ entries in the aux vector the loader handed
 * this image and compare the value with sysconf(_SC_PAGESIZE). Built twice,
 * linked against libc.so (with an interpreter) and against libc.a (with none),
 * so sysconf-test.c can check that both kinds of image see the page size
 * exactly once. Exit status: 0 for one entry with the right value, 1 for none,
 * 2 for more than one, 3 for a wrong value.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <unistd.h>
#include <sys/auxv.h>

/* crt0's _start takes the initial stack pointer in a0, where the dynamic
 * linker puts it. The static image starts with no dynamic linker, so its entry
 * point (-e in the Makefile) is this shim, which passes sp itself.
 */
#ifdef __aarch64__
__asm__(".section .text\n"
        ".globl auxv_probe_static_start\n"
        ".type auxv_probe_static_start, %function\n"
        "auxv_probe_static_start:\n"
        "    mov x0, sp\n"
        "    b _start\n");
#else
__asm__(".section .text\n"
        ".globl auxv_probe_static_start\n"
        ".type auxv_probe_static_start, @function\n"
        "auxv_probe_static_start:\n"
        "    mv a0, sp\n"
        "    j _start\n");
#endif

int main(int argc, char *argv[])
{
    char **ep = argv + argc + 1; /* argv is NULL-terminated, envp follows */
    const uint64_t *av;
    unsigned long value = 0;
    int n = 0;

    while (*ep)
        ep++;
    for (av = (const uint64_t *) (ep + 1); av[0] != AT_NULL; av += 2) {
        if (av[0] == AT_PAGESZ) {
            value = (unsigned long) av[1];
            n++;
        }
    }
    if (n != 1)
        return n ? 2 : 1;
    return value == (unsigned long) sysconf(_SC_PAGESIZE) ? 0 : 3;
}
