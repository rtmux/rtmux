/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Whole-page kernel heap allocations (kernel/object/alloc.c), apart from
 * decls.h so startup code can use them.
 */
#ifndef _KERNEL_HEAP_PAGE_H
#define _KERNEL_HEAP_PAGE_H

void *_scalloc_page(void);
void _sfree_page(void *p);

#endif
