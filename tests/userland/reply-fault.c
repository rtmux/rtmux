/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * reply-fault — a reply whose source the kernel cannot read.
 *
 * The server's reply names memory that is not there: the buffer, or the iov
 * array itself, or a one-entry iov array at a kernel address (unmapped, or
 * the mapped kernel image, whose words must not be read as an iov). The reply
 * fails with EFAULT, and so does the client's send:
 * the kernel fails the client itself, since nothing else would ever answer
 * it. The connection is as good as before for the next exchange.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/rtmux-core.h>

#include "test.h"

#define RF_WAIT_MS 5000

struct rf_client {
    int coid;
    atomic_int sent;
    int rc, err;
    char answer;
};

static void *rf_client_main(void *raw)
{
    struct rf_client *c = raw;
    char req = 'q', rep[64] = {0};

    c->rc = msg_send(c->coid, &req, 1, rep, sizeof rep);
    c->err = errno;
    c->answer = rep[0];
    atomic_store(&c->sent, 1);
    return NULL;
}

/* The defconfig kernel image (CONFIG_KERNEL_LOAD_PA 0x80200000) in the
 * kernel's linear map: mapped kernel memory, above every user boundary.
 */
#define RF_KERNEL_IMAGE (TEST_KERNEL_ADDR + 0x80200000UL)

/* One exchange's reply: src and n go to msg_replyv when iov, else to
 * msg_reply. want is the errno the reply and the client's send both fail with,
 * or 0 for a good reply the client receives.
 */
struct rf_kind {
    const char *name;
    const void *src;
    int n;
    bool iov;
    int want;
};

/* One exchange. Returns false when the next exchange must not run: a client
 * left blocked would hand it a stale request and write over the state it
 * shares.
 */
static bool rf_exchange(int chid, int coid, const struct rf_kind *k)
{
    static struct rf_client client; /* a client left behind still uses it */
    pthread_t tc;
    char req = 0, detail[128];
    int rcvid, rc, err;

    client = (struct rf_client) {.coid = coid};
    if (pthread_create(&tc, NULL, rf_client_main, &client) != 0) {
        test_fail(k->name, "client thread");
        return false;
    }
    test_receive_within(RF_WAIT_MS * 1000000ULL);
    rcvid = msg_receive(chid, &req, 1, NULL);
    if (rcvid == -1) {
        test_fail(k->name, "the request was not received");
        return false; /* the client is ended by the channel's destroy */
    }
    errno = 0;
    rc = k->iov ? msg_replyv(rcvid, 0, (const iov_t *) k->src, k->n)
                : msg_reply(rcvid, 0, k->src, k->n);
    err = errno;
    if (!test_wait_flag(&client.sent, 1, RF_WAIT_MS)) {
        /* Left in REPLY by a reply that failed: end the exchange so that the
         * thread can be joined, and say so.
         */
        (void) msg_error(rcvid, ECANCELED);
        test_fail(k->name, "the client was left blocked by the failed reply");
        if (!test_wait_flag(&client.sent, 1, RF_WAIT_MS))
            return false;
    } else {
        snprintf(detail, sizeof detail,
                 "reply rc=%d errno=%d, send rc=%d errno=%d answer=%d", rc,
                 rc == -1 ? err : 0, client.rc,
                 client.rc == -1 ? client.err : 0, client.answer);
        check(!k->want ? rc == 0 && client.rc == 0 && client.answer == 'g'
                       : rc == -1 && err == k->want && client.rc == -1 &&
                             client.err == k->want,
              k->name, detail);
    }
    (void) pthread_join(tc, NULL);
    return true;
}


struct sf_server {
    int chid;
    atomic_int done;
};

static void *sf_server_main(void *arg)
{
    struct sf_server *sv = arg;
    char buf[64];
    int rcvid = msg_receive(sv->chid, buf, sizeof buf, NULL);

    if (rcvid > 0)
        (void) msg_reply(rcvid, 0, NULL, 0);
    atomic_store(&sv->done, 1);
    return NULL;
}

/* A short send whose buffer or iov entry is unmapped must fail EFAULT, not
 * fault the kernel: short messages are copied into the sender's thread at send
 * time, before any receiver is involved.
 */
static void test_send_fault(void *bad, int chid, int coid)
{
    static struct sf_server sv;
    pthread_t ts;
    iov_t iov, riov;
    char r;
    int rc, err;

    sv = (struct sf_server) {.chid = chid};
    if (pthread_create(&ts, NULL, sf_server_main, &sv) != 0) {
        test_fail("send_fault", "server thread");
        return;
    }
    errno = 0;
    rc = msg_send(coid, bad, 16, &r, 1);
    err = errno;
    check(rc == -1 && err == EFAULT, "send_fault unmapped short buffer",
          "expected EFAULT");
    SETIOV(&iov, bad, 16);
    errno = 0;
    SETIOV(&riov, &r, 1);
    rc = msg_sendv(coid, &iov, 1, &riov, 1);
    err = errno;
    check(rc == -1 && err == EFAULT, "send_fault unmapped single iov",
          "expected EFAULT");
    errno = 0;
    rc = msg_sendv(coid, (const iov_t *) bad, 1, &riov, 1);
    err = errno;
    check(rc == -1 && err == EFAULT, "send_fault unmapped iov array",
          "expected EFAULT");
    (void) msg_send(coid, &r, 1, &r, 1); /* let the server go */
    (void) pthread_join(ts, NULL);
}

void test_reply_fault(void)
{
    static const char good = 'g';
    void *bad = test_unmapped_user_addr();
    /* The reply's buffer, its iov array, its one-entry iov array: unmapped,
     * at an unmapped kernel address, at the mapped kernel image. Then a good
     * reply, on the same connection.
     */
    const struct rf_kind kinds[] = {
        {"reply_fault unmapped buffer", bad, 64, false, EFAULT},
        {"reply_fault unmapped iov array", bad, 2, true, EFAULT},
        {"reply_fault unmapped one-entry iov", bad, 1, true, EFAULT},
        {"reply_fault kernel one-entry iov", (const void *) TEST_KERNEL_ADDR, 1,
         true, EFAULT},
        {"reply_fault kernel image one-entry iov",
         (const void *) RF_KERNEL_IMAGE, 1, true, EFAULT},
        {"reply_fault good reply afterwards", &good, 1, false, 0},
    };
    int chid, coid;

    if (!bad) {
        test_skip("reply_fault", "no unmapped address to reply from");
        return;
    }
    if (!test_chan_open(0, &chid, &coid)) {
        test_fail("reply_fault", "channel setup failed");
        return;
    }
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++)
        if (!rf_exchange(chid, coid, &kinds[i]))
            break;
    test_send_fault(bad, chid, coid);
    (void) __connect_detach((uint64_t) coid);
    (void) channel_destroy(chid);
}
