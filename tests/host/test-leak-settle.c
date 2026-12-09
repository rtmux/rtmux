/*
 * Test the real leak_suite_delta with controlled kstats snapshots.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KS_POOLS 32
#define KS_BUF 4096
struct pool_gauge {
    char name[48];
    long base;
};
struct __rtmux_mallocstats {
    unsigned long long bytes_in_use;
};
static int reads, fail_at, fails, parsed, lookups, open_fail;
static int gauge_base = 7, name_changed, unstable, truncated, missing;
static int live_base, live_unstable, live_missing, live_reads, full_pool;
static int name_unstable, count_unstable, two_pools;

static int fake_open(const char *path, int flags)
{
    (void) path;
    (void) flags;
    if (open_fail) {
        errno = EIO;
        return -1;
    }
    return 3;
}
static int fake_close(int fd)
{
    (void) fd;
    return 0;
}
#define open fake_open
#define close fake_close
static int kstats_read(int fd, char *s, size_t cap)
{
    (void) fd;
    reads++;
    if (truncated)
        return (int) cap - 1;
    if (reads == fail_at) {
        errno = EIO;
        return -1;
    }
    strcpy(s, "snapshot");
    return 8;
}
static int pools_parse(const char *s, struct pool_gauge *out)
{
    (void) s;
    /* Equal values, intentionally different unused name bytes. */
    memset(out, (++parsed & 1) ? 0xaa : 0x55, sizeof *out);
    strcpy(out->name, name_changed || (name_unstable && (parsed & 1))
                          ? "soul.y.used"
                          : "soul.x.used");
    out->base = gauge_base + (unstable ? parsed : 0);
    if (two_pools || count_unstable) {
        memset(&out[1], 0, sizeof out[1]);
        strcpy(out[1].name, "soul.z.used");
        out[1].base = gauge_base;
    }
    return missing                                         ? 0
           : full_pool                                     ? KS_POOLS
           : two_pools || (count_unstable && (parsed & 1)) ? 2
                                                           : 1;
}
static void sleep_ms(int n)
{
    (void) n;
}
static void test_fail(const char *name, const char *detail)
{
    (void) name;
    (void) detail;
    fails++;
}
static int __rtmux_mallocstats(struct __rtmux_mallocstats *ms)
{
    ms->bytes_in_use = 0;
    return 0;
}
static long kstats_get(const char *s, const char *key)
{
    (void) s;
    lookups++;
    if (strcmp(key, "thread.live"))
        return 0;
    live_reads++;
    return live_missing ? -1 : live_base + (live_unstable ? live_reads : 0);
}
static void print_procs(int lap, const char *suite)
{
    (void) lap;
    (void) suite;
}

#include "leak-settle.inc"

#define REQUIRE(cond)                                                   \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "leak settle test failed at line %d: %s\n", \
                    __LINE__, #cond);                                   \
            return 1;                                                   \
        }                                                               \
    } while (0)
int main(void)
{
    open_fail = 1;
    leak_suite_delta(1, "unit");
    REQUIRE(fails == 1 && reads == 0 && lookups == 0);
    open_fail = 0;
    fail_at = 1;
    reads = fails = lookups = 0;
    leak_suite_delta(1, "unit");
    REQUIRE(fails == 1 && reads == 1 && lookups == 0);
    fail_at = 2;
    reads = fails = lookups = 0;
    leak_suite_delta(1, "unit");
    REQUIRE(fails == 1 && reads == 2 && lookups == 1);
    fail_at = 0;
    reads = fails = lookups = parsed = 0;
    leak_suite_delta(1, "unit");
    REQUIRE(!fails && reads == 2 && lookups);
    reads = fails = lookups = 0;
    fail_at = 1;
    leak_suite_delta(2, "broken");
    REQUIRE(fails == 1);
    reads = fails = lookups = 0;
    fail_at = 0;
    gauge_base = 10;
    leak_suite_delta(2, "after-broken");
    REQUIRE(!fails);
    reads = fails = lookups = 0;
    gauge_base = 11;
    leak_suite_delta(3, "healthy-change");
    REQUIRE(!fails);
    reads = fails = lookups = 0;
    gauge_base = 12;
    name_changed = 1;
    leak_suite_delta(4, "new-name");
    REQUIRE(fails == 1);
    name_changed = 0;
    reads = fails = lookups = 0;
    unstable = 1;
    leak_suite_delta(5, "unstable");
    REQUIRE(fails == 1 && reads == 40);
    unstable = 0;
    reads = fails = lookups = 0;
    truncated = 1;
    leak_suite_delta(6, "truncated");
    REQUIRE(fails == 1 && !lookups);
    truncated = 0;
    reads = fails = lookups = 0;
    missing = 1;
    leak_suite_delta(7, "missing");
    REQUIRE(fails == 1 && !lookups);
    missing = 0;
    reads = fails = lookups = 0;
    full_pool = 1;
    leak_suite_delta(8, "full-pool");
    REQUIRE(fails == 1 && !lookups);
    full_pool = 0;
    reads = fails = lookups = 0;
    live_missing = 1;
    leak_suite_delta(9, "missing-live");
    REQUIRE(fails == 1 && reads == 1);
    live_missing = 0;
    live_unstable = 1;
    reads = fails = lookups = 0;
    leak_suite_delta(10, "unstable-live");
    REQUIRE(fails == 1 && reads == 40);
    live_unstable = 0;
    reads = fails = lookups = 0;
    live_base = 1;
    leak_suite_delta(11, "live-baseline");
    REQUIRE(!fails);
    reads = fails = lookups = 0;
    live_base = 2;
    leak_suite_delta(12, "live-change");
    REQUIRE(!fails);
    /* Each failure must discard an existing baseline independently. */
    for (int kind = 0; kind < 3; kind++) {
        char after[32];

        reads = fails = lookups = 0;
        gauge_base = 20 + kind * 10;
        leak_suite_delta(13, "reset-baseline");
        REQUIRE(!fails);
        open_fail = kind == 0;
        unstable = kind == 1;
        missing = kind == 2;
        reads = fails = lookups = 0;
        leak_suite_delta(13, "reset-failure");
        REQUIRE(fails == 1);
        open_fail = unstable = missing = 0;
        reads = fails = lookups = 0;
        gauge_base++;
        snprintf(after, sizeof after, "after-reset-%d", kind);
        leak_suite_delta(13, after);
        REQUIRE(!fails);
    }
    name_unstable = 1;
    reads = fails = lookups = 0;
    leak_suite_delta(14, "unstable-name");
    REQUIRE(fails == 1 && reads == 40);
    name_unstable = 0;
    count_unstable = 1;
    reads = fails = lookups = 0;
    leak_suite_delta(14, "unstable-count");
    REQUIRE(fails == 1 && reads == 40);
    count_unstable = 0;
    two_pools = 1;
    reads = fails = lookups = 0;
    leak_suite_delta(15, "two-pool-baseline");
    REQUIRE(!fails);
    two_pools = 0;
    reads = fails = lookups = 0;
    gauge_base++;
    leak_suite_delta(16, "fewer-pools");
    REQUIRE(fails == 1);
    puts("leak settle fault controls: PASS");
    return 0;
}
