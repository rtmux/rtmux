/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _KERNEL_PERCPU_H
#define _KERNEL_PERCPU_H

/* Per-CPU arrays sized PROCESSORS_MAX, indexed by hart ID (get_cpunum(); not
 * necessarily 0..N-1). Hart-ID semantics live only here: use this_cpu_ptr()
 * rather than indexing directly. DEFINE_PER_CPU(int, foo) emits exactly "int
 * foo[PROCESSORS_MAX]", so assembly references keep working.
 */

#ifndef __ASSEMBLY__

/* Fallback so lock.h (and objects.h) build without smpswitch.h, as roottask
 * does.
 */
#ifndef PROCESSORS_MAX
#define PROCESSORS_MAX CONFIG_PROCESSORS_MAX
#endif

#define DEFINE_PER_CPU(type, name) type name[PROCESSORS_MAX]

#define this_cpu_ptr(name) (&(name)[get_cpunum()])

#endif /* __ASSEMBLY__ */

#endif /* _KERNEL_PERCPU_H */
