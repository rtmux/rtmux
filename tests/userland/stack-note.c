/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * stack-note.c — a program that states a 64 KiB stack in its ELF note.
 *
 * With a number of bytes it exits 0 if its stack is that large, and the one
 * page its arguments add; with no argument it overflows that stack onto the
 * guard (stack-guard.c). The loader-negative cases also run copies of it whose
 * note asks for another size.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <elf/notes.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#include "test.h"

RTMUX_STACK_SIZE(64 * 1024);

int main(int argc, char *argv[])
{
    size_t want, have;

    if (argc < 2)
        return stack_guard_child(0, 1);
    want = strtoul(argv[1], NULL, 10) + __PAGESIZE;
    have = stack_mapped_size();
    if (have == want)
        return EXIT_SUCCESS;
    printf("stack-note: %zu bytes of stack, want %zu\n", have, want);
    return EXIT_FAILURE;
}
