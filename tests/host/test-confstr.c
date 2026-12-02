/*
 * Host-side test for confstr()'s continuation requests.
 *
 * A confstr value longer than one roottask reply cannot be made in a default
 * guest (the boot line that sets the longest one, the host name, is shorter
 * than a reply), so this links libc's confstr.c and _conf-get.c against a
 * stubbed msg_sendvnc_r that answers as roottask_sysconf_msg does, but with a
 * reply that holds only REPLY_ROOM bytes. Each buffer size from 0 to past the
 * value must give the full length and the value's bytes, NUL-terminated as
 * POSIX says, byte for byte. A value that shrinks between two requests below
 * what was already sent must be read again from its start.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/conf.h>
#include <sys/rtmux-core.h>
#include <sys/sysmsg.h>

#define REPLY_ROOM 7
#define VALUE_LEN 3000 /* NUL included */
#define POISON 0x5a

/* The tree's <errno.h> reaches errno through this; confstr() sets it only for
 * an invalid name, which this test never passes.
 */
int *__get_errno_ptr(void)
{
    static int err;

    return &err;
}

static char value[VALUE_LEN];
static size_t value_len = VALUE_LEN; /* what the stub serves, NUL included */
static size_t shrink_after = (size_t) -1; /* requests until the value shrinks */
static int requests;

/* roottask_sysconf_msg's _CONF_STR get, with a reply room of REPLY_ROOM. */
/* As confstr.c sends it: a negative sparts means siov is the message itself,
 * -sparts bytes of it.
 */
int msg_sendvnc_r(int coid, const iov_t *siov, int sparts, const iov_t *riov, int rparts)
{
    struct _sys_conf req;
    struct _sys_conf_reply *out = riov[0].iov_base;
    size_t size, chunk = 0;

    (void) coid;
    assert(sparts == -(int) sizeof req);
    memcpy(&req, siov, sizeof req);
    assert(rparts == 2 && req.type == _SYS_CONF && (req.cmd & _CONF_STR));
    if (requests++ == (int) shrink_after) {
        /* shorter than what was already sent, and different from it */
        value_len = REPLY_ROOM - 2;
        memcpy(value, "wxyz", value_len);
    }
    size = req.value < 0 || req.offset < 0 ? 0 : (size_t) req.value;
    size = size < REPLY_ROOM ? size : REPLY_ROOM;
    if ((size_t) req.offset < value_len) {
        chunk = value_len - (size_t) req.offset;
        chunk = chunk < size ? chunk : size;
        assert(chunk <= riov[1].iov_len);
    }
    if (chunk)
        memcpy(riov[1].iov_base, value + req.offset, chunk);
    memset(out, 0, sizeof *out);
    out->match = 0;
    out->value = (int64_t) value_len;
    out->chunk = (uint32_t) chunk;
    return 0;
}

static void reset(void)
{
    for (size_t i = 0; i < VALUE_LEN - 1; i++)
        value[i] = (char) ('a' + i % 26);
    value[VALUE_LEN - 1] = '\0';
    value_len = VALUE_LEN;
    shrink_after = (size_t) -1;
    requests = 0;
}

int main(void)
{
    static char buf[VALUE_LEN + 16];
    int fails = 0;

    /* Every size up to 16, a stride through the value, and each size around
     * its end, so short, exact-fit and larger buffers all read it.
     */
    reset();
    for (size_t len = 0; len <= VALUE_LEN + 8;
         len = len < 16 || len >= VALUE_LEN - 8 ? len + 1
               : len + 97 < VALUE_LEN - 8     ? len + 97
                                              : VALUE_LEN - 8) {
        size_t got, want = len < VALUE_LEN ? len : VALUE_LEN;

        memset(buf, POISON, sizeof buf);
        got = confstr(_CS_HOSTNAME, len ? buf : NULL, len);
        if (got != VALUE_LEN) {
            printf("FAIL len %zu: returned %zu, want %d\n", len, got, VALUE_LEN);
            fails++;
            continue;
        }
        if (!len)
            continue;
        if (memcmp(buf, value, want - 1) || buf[want - 1] != '\0' ||
            (len < sizeof buf && buf[len] != POISON)) {
            printf("FAIL len %zu: bytes differ from the value\n", len);
            fails++;
        }
    }

    /* The value shrinks after the first request below what was already sent,
     * then holds: confstr must start over and return the new value whole.
     */
    reset();
    shrink_after = 1;
    memset(buf, POISON, sizeof buf);
    {
        size_t got = confstr(_CS_HOSTNAME, buf, sizeof buf);

        if (got != REPLY_ROOM - 2 || memcmp(buf, value, REPLY_ROOM - 2)) {
            printf("FAIL shrinking value: returned %zu, want %d and \"%s\"\n", got,
                   REPLY_ROOM - 2, value);
            fails++;
        }
    }

    if (fails)
        return 1;
    printf("confstr-test: PASS\n");
    return 0;
}
