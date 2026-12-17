/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <startup.h>
#include <startup-api.h>

/* Parse a number with an optional K, M or G scale suffix. */
paddr_t getsize(char *str, char **dst)
{
    unsigned shift = 0;
    paddr_t v = strtopaddr(str, &str, 0);

    switch (*str) {
    case 'G':
    case 'g':
        shift = 30;
        break;
    case 'M':
    case 'm':
        shift = 20;
        break;
    case 'K':
    case 'k':
        shift = 10;
        break;
    }
    if (shift) {
        if (v > ((paddr_t) -1 >> shift))
            crash("size suffix overflows physical address range");
        v <<= shift;
        ++str;
    }
    if (dst)
        *dst = str;
    return v;
}
