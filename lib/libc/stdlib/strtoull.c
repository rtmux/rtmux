/* SPDX-License-Identifier: BSD-3-Clause */

#include <stdlib.h>

/* unsigned long long and unsigned long are both 64 bits on LP64, so strtoul()
 * already converts the full range: one implementation serves both.
 */
_Static_assert(sizeof(unsigned long long) == sizeof(unsigned long),
               "LP64 only");

unsigned long long strtoull(const char *__restrict nptr,
                            char **__restrict endptr,
                            int base)
{
    return strtoul(nptr, endptr, base);
}
