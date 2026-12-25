/* SPDX-License-Identifier: Apache-2.0 */
.text
#ifndef KERNEL_INTERNAL
.global setjmp
.type setjmp, %function
setjmp:
    mov w1, #1
    b sigsetjmp
.size setjmp, . - setjmp

.global sigsetjmp
.type sigsetjmp, %function
sigsetjmp:
    stp x0, x30, [sp, #-16]!
    bl __jmp_save_mask
    ldp x0, x30, [sp], #16
    b _setjmp
.size sigsetjmp, . - sigsetjmp
#endif

.global _setjmp
.type _setjmp, %function
_setjmp:
    stp x19, x20, [x0]
    stp x21, x22, [x0, #16]
    stp x23, x24, [x0, #32]
    stp x25, x26, [x0, #48]
    stp x27, x28, [x0, #64]
    stp x29, x30, [x0, #80]
    mov x9, sp
    str x9, [x0, #96]
#ifndef KERNEL_INTERNAL
    stp d8, d9, [x0, #112]
    stp d10, d11, [x0, #128]
    stp d12, d13, [x0, #144]
    stp d14, d15, [x0, #160]
#endif
    mov x0, #0
    ret
.global _longjmp
.type _longjmp, %function
_longjmp:
    ldp x19, x20, [x0]
    ldp x21, x22, [x0, #16]
    ldp x23, x24, [x0, #32]
    ldp x25, x26, [x0, #48]
    ldp x27, x28, [x0, #64]
    ldp x29, x30, [x0, #80]
    ldr x9, [x0, #96]
    mov sp, x9
#ifndef KERNEL_INTERNAL
    ldp d8, d9, [x0, #112]
    ldp d10, d11, [x0, #128]
    ldp d12, d13, [x0, #144]
    ldp d14, d15, [x0, #160]
#endif
    cmp w1, #0
    csinc w0, w1, wzr, ne
    ret
