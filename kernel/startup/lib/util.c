/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <startup.h>
#include <startup-api.h>

/* Parse a number with an optional K, M or G scale suffix. A number or a scale
 * too large for a physical address stops startup: saturated, it would read as
 * no limit at all.
 */
paddr_t getsize(char *str, char **dst)
{
    unsigned shift = 0;
    bool overflow;
    paddr_t v = strtopaddr_checked(str, &str, 0, &overflow);

    if (overflow)
        crash("size overflows physical address range");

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

/* getsize of a number that starts with a digit and ends at next or the end of
 * the string, advancing *str past it; anything else stops startup rather than
 * take, say, "1.5G" as one byte or "08M" as none. The diagnostic reads
 * "<opt><shown>: expected <form> a number with an optional K, M or G".
 */
paddr_t getsize_strict(char **str,
                       char next,
                       const char *opt,
                       const char *shown,
                       const char *form)
{
    char *start = *str;
    paddr_t v = getsize(start, str);

    if (*start < '0' || *start > '9' || (**str && **str != next))
        crash(
            "%s%s: expected %s a number with an optional K, M or G (a leading "
            "0 is octal, 0x hexadecimal)\n",
            opt, shown, form);
    return v;
}
