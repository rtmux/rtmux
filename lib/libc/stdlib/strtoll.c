/* SPDX-License-Identifier: BSD-3-Clause */

#include <stdlib.h>

/* long long and long are both 64 bits on LP64, so strtol() already converts the
 * full range: one implementation serves both.
 */
_Static_assert(sizeof(long long) == sizeof(long), "LP64 only");

long long strtoll(const char *__restrict nptr,
                  char **__restrict endptr,
                  int base)
{
    return strtol(nptr, endptr, base);
}
