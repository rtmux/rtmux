/* SPDX-License-Identifier: Apache-2.0 */

/* The host's errno.h with the target's name for success. */
#include_next <errno.h>

#ifndef EOK
#define EOK 0
#endif
