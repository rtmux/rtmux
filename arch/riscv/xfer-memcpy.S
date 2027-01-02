/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* int xfer_memcpy(void *dst, const void *src, size_t len)
 *
 * Copy between a kernel and a user buffer; a fault returns XFER_SRC_FAULT or
 * XFER_DST_FAULT. An armed fault handler takes the fault instead, and its
 * longjmp ends the caller's transfer.
 *
 * With none armed the trap handler returns from this function for it
 * (xfer_copy_fault), so there is no env to save and no per-hart state to leave
 * behind. That needs a leaf: nothing between xfer_memcpy and xfer_memcpy_end
 * may write ra, sp, gp, tp or a callee-saved register, or call.
 *
 * Words when both ends share alignment: an aligned word lies in one page, so a
 * fault still stops at a page boundary with every byte before it moved. Load
 * and store alternate for the same reason.
 */

    .section .text
    .balign 4
    .globl xfer_memcpy
    .type xfer_memcpy, @function
xfer_memcpy:
    xor     t0, a0, a1
    andi    t0, t0, 7
    add     a2, a1, a2              /* a2 = end of src */
    bnez    t0, .Ltail

.Lhead:                             /* up to the first word boundary */
    andi    t0, a1, 7
    beqz    t0, .Lwords
    beq     a1, a2, .Ldone
    lbu     t1, 0(a1)
    addi    a1, a1, 1
    sb      t1, 0(a0)
    addi    a0, a0, 1
    j       .Lhead

.Lwords:
    andi    a3, a2, -8              /* a3 = end of the whole words */
    beq     a1, a3, .Ltail
1:  ld      t1, 0(a1)
    addi    a1, a1, 8
    sd      t1, 0(a0)
    addi    a0, a0, 8
    bne     a1, a3, 1b

.Ltail:
    beq     a1, a2, .Ldone
1:  lbu     t1, 0(a1)
    addi    a1, a1, 1
    sb      t1, 0(a0)
    addi    a0, a0, 1
    bne     a1, a2, 1b

.Ldone:
    li      a0, 0
    ret
    .globl xfer_memcpy_end
xfer_memcpy_end:
    .size xfer_memcpy, . - xfer_memcpy
