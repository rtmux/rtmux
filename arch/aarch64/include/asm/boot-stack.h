/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RTMUX_AARCH64_BOOT_STACK_H
#define RTMUX_AARCH64_BOOT_STACK_H

/* Primary startup stack: [_end, _end + BOOT_STACK_SIZE), before the workspace.
 */
#define BOOT_STACK_SIZE 0x10000
#define BOOT_STACK_FILL 0x5a5a5a5a5a5a5a5a
#define BOOT_STACK_GUARD 256
#endif
