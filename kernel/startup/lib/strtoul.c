/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <startup.h>
#include <startup-api.h>

#define hexstr(p) (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))

static unsigned radix_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return 37;
}

/* strtopaddr, and *overflow set if the number does not fit (the value is then
 * the largest), else cleared.
 */
paddr_t strtopaddr_checked(const char *nptr,
                           char **endptr,
                           int base,
                           bool *overflow)
{
    const char *p;
    const char *startp;
    unsigned digit;
    paddr_t value;

    if (endptr)
        *endptr = (char *) nptr;
    p = nptr;
    if (base == 0) {
        if (hexstr(p))
            base = 16;
        else if (*p == '0')
            base = 8;
        else
            base = 10;
    }
    if (base == 16) {
        if (hexstr(p))
            p += 2; /* skip over '0x' */
    }
    startp = p;
    value = 0;
    *overflow = false;
    for (;;) {
        digit = radix_value(*p);
        if (digit >= (unsigned) base)
            break;

        /* Saturate rather than wrap, as libc's strtoul does: a number too large
         * for the type must not come back as a small one.
         */
        if (*overflow || value > ((paddr_t) -1 - digit) / (unsigned) base) {
            value = (paddr_t) -1;
            *overflow = true;
        } else
            value = value * (unsigned) base + digit;
        ++p;
    }
    if (p == startp)
        p = nptr;
    if (endptr)
        *endptr = (char *) p;
    return value;
}

paddr_t strtopaddr(const char *nptr, char **endptr, int base)
{
    bool overflow;

    return strtopaddr_checked(nptr, endptr, base, &overflow);
}

unsigned long strtoul(const char *nptr, char **endptr, int base)
{
    /* paddr_t is at least as wide as unsigned long. */
    return strtopaddr(nptr, endptr, base);
}
