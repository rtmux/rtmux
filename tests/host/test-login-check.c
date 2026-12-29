/*
 * Which passwords open an account: never one with no hash or an empty one, and
 * always at the cost of one crypt.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned crypts;
static const char *crypt_result; /* what crypt answers; NULL: it fails */
static const char *crypt_salt;   /* what it must be given */

static char *test_crypt(const char *key, const char *salt)
{
    static char out[128];

    assert(key && strcmp(key, "guess") == 0);
    assert(salt && strcmp(salt, crypt_salt) == 0);
    crypts++;
    if (!crypt_result)
        return NULL;
    snprintf(out, sizeof out, "%s", crypt_result);
    return out;
}

#define crypt test_crypt
#include "../../userland/utils/login-check.c"
#undef crypt

/* Whether an account with this hash opens when crypt answers result. */
static bool opens(const char *hash, const char *result)
{
    bool ok;

    crypts = 0;
    crypt_result = result;
    crypt_salt = hash && hash[0] != '\0' ? hash : no_account;
    ok = login_check("guess", hash);
    assert(crypts == 1);
    return ok;
}

int main(void)
{
    assert(opens("$6$s$abc", "$6$s$abc"));
    assert(!opens("$6$s$abc", "$6$s$abd"));
    assert(!opens("$6$s$abc", "$6$s$ab"));
    assert(!opens("$6$s$abc", ""));
    assert(!opens("$6$s$abc", NULL));

    /* An empty hash, whatever crypt makes of it. */
    assert(!opens("", ""));
    assert(!opens("", no_account));

    /* An unknown user, even with a guess the stand-in hash is made from. */
    assert(!opens(NULL, no_account));
    assert(!opens(NULL, NULL));

    puts("login-check-test: ok");
    return 0;
}
