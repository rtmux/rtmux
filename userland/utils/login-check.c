/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <crypt.h>
#include <string.h>

#include "login-check.h"

/* Hashed in place of a hash that is missing; its result is never accepted. */
static const char no_account[] =
    "$6$rtmuxnouser$YiwRCDCkOV4nqEZyRsccxvT.alpENSF58eKdataXZ114f3C/"
    "klC8ybJqCX3XyvpDHpc1Tr0g4jKmwaebx4gsr0";

/* The hashes are authentication material: compare without leaking the first
 * byte that differs.
 */
static bool hash_equal(const char *a, const char *b)
{
    size_t len = strlen(b);
    unsigned char diff = 0;

    if (strlen(a) != len)
        return false;
    for (size_t i = 0; i < len; i++)
        diff |= (unsigned char) ((unsigned char) a[i] ^ (unsigned char) b[i]);
    return diff == 0;
}

bool login_check(const char *guess, const char *hash)
{
    bool usable = hash && hash[0] != '\0';
    const char *got = crypt(guess, usable ? hash : no_account);

    return usable && got && hash_equal(got, hash);
}
