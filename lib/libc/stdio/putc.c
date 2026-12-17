/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 1990, 1993
 * The Regents of the University of California. All rights reserved.
 */

#include <stdio.h>
#include "local.h"

int putc(int c, FILE *fp)
{
    int r;

    FLOCKFILE(fp);
    r = __sputc(c, fp);
    FUNLOCKFILE(fp);
    return r;
}

/* putc() is not a macro here, so fputc() is putc() itself. */
int fputc(int c, FILE *fp) __attribute__((alias("putc")));
