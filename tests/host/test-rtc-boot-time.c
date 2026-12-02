/*
 * Host-side test for the RTC boot time's width.
 *
 * QEMU's goldfish RTC itself wraps a -rtc base past 2106 to 32 bits of
 * seconds, so no guest boot can show a later time. This takes a goldfish
 * nanosecond count for 2200-01-01T00:00:00Z through the conversion
 * read_rtc_boot_time() uses, into rtc_boot_time as startup-api.h declares it,
 * and on into a syspage qtime entry the way init_qtime() stores it, and
 * requires the seconds to arrive unchanged.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <stdio.h>
#include <startup.h>
#include <startup-api.h>
#include <sys/syspage.h>

#define SECS_2200 7258118400ULL /* 2200-01-01T00:00:00Z */

/* The definition must match the header's declaration, or this fails to build. */
uint64_t rtc_boot_time;

int main(void)
{
    uint64_t ns = SECS_2200 * 1000000000ULL + 999999999ULL;
    struct qtime_entry qt = {0};

    rtc_boot_time = goldfish_rtc_seconds((uint32_t) ns, (uint32_t) (ns >> 32));
    qt.boot_time = rtc_boot_time;
    if (qt.boot_time != SECS_2200) {
        printf("FAIL rtc-boot-time: boot_time %llu, want %llu\n",
               (unsigned long long) qt.boot_time, SECS_2200);
        return 1;
    }
    printf("rtc-boot-time-test: PASS\n");
    return 0;
}
