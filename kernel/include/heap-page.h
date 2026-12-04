/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Whole-page kernel heap allocations (kernel/object/alloc.c). Kept apart from
 * decls.h, which needs the kernel object types, so that startup code can use
 * them too: kernel_guard_page() takes its split tables from here.
 */
#ifndef _KERNEL_HEAP_PAGE_H
#define _KERNEL_HEAP_PAGE_H

void *_scalloc_page(void);
void _sfree_page(void *p);

#endif
