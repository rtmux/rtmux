/* SPDX-License-Identifier: BSD-2-Clause */

#include <sys/types.h>
#include <limits.h>
#include <string.h>

#define IDX(c) ((u_char) (c) / LONG_BIT)
#define BIT(c) ((u_long) 1 << ((u_char) (c) % LONG_BIT))

_Static_assert(LONG_BIT == 64, "the set below is four words");

/* The length of the prefix of s whose bytes are all in charset (accept) or all
 * outside it (!accept). The NUL is never in an accept set and always in a
 * reject one, so either scan stops at the end of s.
 */
static size_t span(const char *s, const char *charset, int accept)
{
    const char *s1;
    u_long tbl[(UCHAR_MAX + 1) / LONG_BIT];

    if (*s == '\0')
        return 0;

    tbl[3] = tbl[2] = tbl[1] = 0;
    tbl[0] = accept ? 0 : 1;
    for (; *charset != '\0'; charset++)
        tbl[IDX(*charset)] |= BIT(*charset);

    for (s1 = s; ((tbl[IDX(*s1)] & BIT(*s1)) != 0) == accept; s1++)
        continue;
    return (size_t) (s1 - s);
}

size_t strspn(const char *s, const char *charset)
{
    return span(s, charset, 1);
}

size_t strcspn(const char *s, const char *charset)
{
    return span(s, charset, 0);
}
