/*
 * spawn-bss - a program that exits at once, built twice for icount-gate's spawn
 * rows.
 *
 * spawn-bss-0 and spawn-bss-8m are this source with BSS_PAD_BYTES 0 and 8 MiB:
 * the second has 8 MiB more bss that it never touches, and nothing else
 * differs. icount-gate spawns each and waits for it, so the difference between
 * the two rows is what the loader and the memory manager spend on bss the
 * program does not use.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef BSS_PAD_BYTES
#error "BSS_PAD_BYTES must be set"
#endif

#if BSS_PAD_BYTES > 0
/* Kept by "used" and never read or written: the pages are the loader's cost
 * alone.
 */
__attribute__((used)) static char bss_pad[BSS_PAD_BYTES];
#endif

int main(void)
{
    return 0;
}
