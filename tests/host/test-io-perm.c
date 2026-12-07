/* SPDX-License-Identifier: Apache-2.0 */

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <sys/ioserv.h>
#include <sys/rtmux-core.h>
#include <sys/stat.h>

static struct _client_info client;
static int lookup_status;

/* As the kernel does, copy no more supplementary groups than asked for, and
 * return an error negated.
 */
int connect_client_info_r(int scoid, struct _client_info *info, int ngroups)
{
    unsigned copy;

    assert(scoid == 42);
    if (lookup_status != EOK)
        return -lookup_status;
    *info = client;
    copy = (unsigned) ngroups < client.cred.ngroups ? (unsigned) ngroups
                                                    : client.cred.ngroups;
    __builtin_memset(info->cred.grouplist, 0, sizeof info->cred.grouplist);
    __builtin_memcpy(info->cred.grouplist, client.cred.grouplist,
           copy * sizeof client.cred.grouplist[0]);
    info->cred.ngroups = ngroups ? copy : client.cred.ngroups;
    return EOK;
}

static void be(uid_t uid, gid_t gid)
{
    __builtin_memset(&client, 0, sizeof client);
    client.cred.ruid = client.cred.euid = uid;
    client.cred.rgid = client.cred.egid = gid;
}

static int perm(mode_t mode, uid_t uid, gid_t gid, unsigned want)
{
    ioserv_context_t ctx;

    __builtin_memset(&ctx, 0, sizeof ctx);
    ctx.info.scoid = 42;
    return ioserv_check_perm(&ctx, mode, uid, gid, want);
}

int main(void)
{
    /* The owner is refused by the owner bits even when group and other bits
     * allow, and a matching group likewise hides the other bits.
     */
    be(1000, 2000);
    assert(perm(S_IFREG | 0077, 1000, 2000, S_IROTH) == EACCES);
    assert(perm(S_IFREG | 0400, 1000, 2000, S_IROTH) == EOK);
    assert(perm(S_IFREG | 0400, 1000, 2000, S_IWOTH) == EACCES);
    assert(perm(S_IFREG | 0600, 1000, 2000, S_IROTH | S_IWOTH) == EOK);
    assert(perm(S_IFREG | 0707, 0, 2000, S_IROTH) == EACCES);
    assert(perm(S_IFREG | 0040, 0, 2000, S_IROTH) == EOK);
    assert(perm(S_IFREG | 0004, 0, 0, S_IROTH) == EOK);
    assert(perm(S_IFREG | 0770, 0, 0, S_IROTH) == EACCES);
    assert(perm(S_IFREG | 0000, 0, 0, 0) == EOK);

    /* Supplementary groups, up to the last one the kernel can hold. */
    be(1000, 1000);
    client.cred.ngroups = NGROUPS_MAX;
    for (unsigned i = 0; i < NGROUPS_MAX; i++)
        client.cred.grouplist[i] = 3000 + i;
    assert(perm(S_IFREG | 0640, 0, 3000, S_IROTH) == EOK);
    assert(perm(S_IFREG | 0640, 0, 3000 + NGROUPS_MAX - 1, S_IROTH) == EOK);
    assert(perm(S_IFDIR | 0710, 0, 3001, S_IXOTH) == EOK);
    assert(perm(S_IFDIR | 0710, 0, 3001, S_IROTH) == EACCES);
    assert(perm(S_IFREG | 0640, 0, 4000, S_IROTH) == EACCES);
    assert(perm(S_IFREG | 0604, 0, 3001, S_IROTH) == EACCES);

    /* The superuser reads, writes and searches anything, but executes a file
     * only when someone may.
     */
    be(0, 0);
    assert(perm(S_IFREG | 0000, 1000, 1000, S_IROTH | S_IWOTH) == EOK);
    assert(perm(S_IFDIR | 0000, 1000, 1000, S_IXOTH) == EOK);
    assert(perm(S_IFREG | 0666, 1000, 1000, S_IXOTH) == EACCES);
    assert(perm(S_IFREG | 0100, 1000, 1000, S_IXOTH) == EOK);
    assert(perm(S_IFREG | 0010, 1000, 1000, S_IXOTH) == EOK);
    assert(perm(S_IFREG | 0001, 1000, 1000, S_IXOTH) == EOK);

    /* The effective ids decide, unless the real ones are asked for. */
    be(1000, 1000);
    client.cred.euid = 0;
    client.cred.egid = 0;
    assert(perm(S_IFREG | 0600, 0, 0, S_IROTH) == EOK);
    assert(perm(S_IFREG | 0600, 0, 0, S_IROTH | IOSERV_PERM_REALIDS) ==
           EACCES);
    assert(perm(S_IFREG | 0040, 0, 1000, S_IROTH | IOSERV_PERM_REALIDS) ==
           EOK);

    /* A client that cannot be looked up passes nothing, and the answer is an
     * errno.
     */
    be(0, 0);
    lookup_status = ESRCH;
    assert(perm(S_IFREG | 0777, 0, 0, S_IROTH) == ESRCH);
    return 0;
}
