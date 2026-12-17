/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Common startup command-line options. */

#include <stdlib.h>
#include <startup.h>
#include <startup-api.h>
#include <confname.h>
#include <options.h>

static void get_freq(unsigned long *fp)
{
    unsigned long freq;
    char *end;

    freq = strtoul(optarg, &end, 10);
    if (optarg != end) {
        switch (*end) {
        case 'm':
        case 'M':
            freq *= 1000;
            /* fall through */
        case 'k':
        case 'K':
            freq *= 1000;
            /* fall through */
        case 'h':
        case 'H':
            ++end;
            break;
        default:
            if (freq < 1000)
                freq *= 1000000;
            break;
        }
        *fp = freq;
        optarg = end;
    }
    if (*optarg == ',')
        ++optarg;
}

/* One -R number, followed by next or the end; anything else (e.g. "1.5G") stops
 * startup rather than reserve almost nothing. Advances *arg.
 */
static paddr_t reserve_number(char **arg, char next)
{
    char *start = *arg;
    paddr_t v = getsize(start, arg);

    if (*start < '0' || *start > '9' || (**arg && **arg != next))
        crash(
            "-R%s: expected size[,alignment], each a number with an optional "
            "K, M or G (a leading 0 is octal, 0x hexadecimal)\n",
            optarg);
    return v;
}

void handle_common_option(int opt)
{
    unsigned long num;
    char *cp;

    if (cpu_handle_common_option(opt))
        return;
    switch (opt) {
    case 'D': /* Output channel: the SBI console is the only one. */
    case 'K':
        break;
    case 'F':
        num = strtoul(optarg, &cp, 10);
        /* The descriptor vector uses a 16-bit count and reserves 0xffff. */
        if (*optarg && !*cp && num >= 3 && num < 0xffff)
            kopt.max_fds = (unsigned) num;
        break;
    case 'f': /* CPU and timer frequency */
        get_freq(&kopt.timebase_freq);
        get_freq(&kopt.timer_freq);
        break;
    case 'N':
        add_typed_string(_CS_HOSTNAME, optarg);
        break;
    case 'R':
        cp = optarg;
        kopt.reserved_size = reserve_number(&cp, ',');
        if (*cp++ == ',')
            kopt.reserved_align = reserve_number(&cp, '\0');
        break;
    case 'P':
        num = strtoul(optarg, &optarg, 10);
        if (num > 0) {
            if (num > CONFIG_PROCESSORS_MAX)
                crash(
                    "Too many CPUs specified in '-P' option (%ld, but "
                    "maximum allowed is %d)\n",
                    num, CONFIG_PROCESSORS_MAX);
            kopt.max_cpus = (unsigned) num;
        }
        break;
    case 'p':
        kopt.nopreempt = true;
        break;
    case 'T':
        kopt.auto_trace = true;
        break;
    case 'v':
        kopt.loglevel++;
        break;
    }
}
