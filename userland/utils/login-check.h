/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _RTMUX_LOGIN_CHECK_H
#define _RTMUX_LOGIN_CHECK_H

#include <stdbool.h>

/* Whether guess opens the account whose stored hash is hash. An account with no
 * hash (NULL, as for an unknown user) or an empty one has no password that
 * opens it. Every call hashes guess once, for such an account with the default
 * number of rounds: only a wrong password for one with a rounds= of its own
 * takes another time.
 */
bool login_check(const char *guess, const char *hash);

#endif
