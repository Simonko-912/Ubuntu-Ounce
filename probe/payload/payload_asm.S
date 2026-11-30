/* SPDX-License-Identifier: MIT
 *
 * The payload's instructions that the loader patches:
 *   pl_cntvct   - mrs x0, cntvct_el0 (becomes cntpct_el0)
 *   pl_getpid   - a Linux getpid through svc #0 (becomes a stub)
 *   pl_brk      - brk #0x3e8, as GCC's __builtin_trap (becomes a trap stub)
 *   pl_regtest  - fills x1-x30 (but x8), NZCV and q0-q31 with patterns,
 *                 makes the system call in x0, and stores every register
 *                 as it came back into out[] (x1): out[0..30] = x0..x30,
 *                 out[31] = nzcv, out[32..95] = q0..q31 (low, high).
 *                 The loader must have kept all of them but x0.
 */
    .text

    .global pl_cntvct
    .type pl_cntvct, %function
pl_cntvct:
    mrs     x0, cntvct_el0
    ret
    .size pl_cntvct, . - pl_cntvct

    .global pl_getpid
    .type pl_getpid, %function
pl_getpid:
    mov     x8, #172
    svc     #0
    ret
    .size pl_getpid, . - pl_getpid

    .global pl_brk
    .type pl_brk, %function
pl_brk:
    brk     #0x3e8
    ret
    .size pl_brk, . - pl_brk

/* pattern for register n: 0x5a00_0000_0000_0000 | n << 8 | n */
.macro PAT reg, n
    movz    \reg, #(((\n) << 8) | (\n))
    movk    \reg, #0x5a00, lsl #48
.endm

    .global pl_regtest
    .type pl_regtest, %function
pl_regtest:
    /* Keep what the caller needs: x19-x30 and d8-d15; then out (160),
     * x30 after the call (168) and x0 after the call (176). */
    sub     sp, sp, #192
    stp     x19, x20, [sp, #0]
    stp     x21, x22, [sp, #16]
    stp     x23, x24, [sp, #32]
    stp     x25, x26, [sp, #48]
    stp     x27, x28, [sp, #64]
    stp     x29, x30, [sp, #80]
    stp     d8, d9,   [sp, #96]
    stp     d10, d11, [sp, #112]
    stp     d12, d13, [sp, #128]
    stp     d14, d15, [sp, #144]
    str     x1, [sp, #160]
    mov     x8, x0
    /* q0-q31: each lane its own value */
    .irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    PAT     x9, (\n + 64)
    fmov    d\n, x9
    PAT     x9, (\n + 128)
    mov     v\n\().d[1], x9
    .endr
    mov     x9, #0xa0000000         /* N and C */
    msr     nzcv, x9
    PAT     x0, 0
    PAT     x1, 1
    PAT     x2, 2
    PAT     x3, 3
    PAT     x4, 4
    PAT     x5, 5
    PAT     x6, 6
    PAT     x7, 7
    PAT     x9, 9
    PAT     x10, 10
    PAT     x11, 11
    PAT     x12, 12
    PAT     x13, 13
    PAT     x14, 14
    PAT     x15, 15
    PAT     x16, 16
    PAT     x17, 17
    PAT     x18, 18
    PAT     x19, 19
    PAT     x20, 20
    PAT     x21, 21
    PAT     x22, 22
    PAT     x23, 23
    PAT     x24, 24
    PAT     x25, 25
    PAT     x26, 26
    PAT     x27, 27
    PAT     x28, 28
    PAT     x29, 29
    PAT     x30, 30
    svc     #0
    /* Store everything; x0 first, so that it can hold out. */
    str     x30, [sp, #168]
    mrs     x30, nzcv
    str     x0, [sp, #176]
    ldr     x0, [sp, #160]
    stp     x1, x2,   [x0, #8]
    stp     x3, x4,   [x0, #24]
    stp     x5, x6,   [x0, #40]
    stp     x7, x8,   [x0, #56]
    stp     x9, x10,  [x0, #72]
    stp     x11, x12, [x0, #88]
    stp     x13, x14, [x0, #104]
    stp     x15, x16, [x0, #120]
    stp     x17, x18, [x0, #136]
    stp     x19, x20, [x0, #152]
    stp     x21, x22, [x0, #168]
    stp     x23, x24, [x0, #184]
    stp     x25, x26, [x0, #200]
    stp     x27, x28, [x0, #216]
    str     x29, [x0, #232]
    str     x30, [x0, #248]         /* nzcv into out[31] */
    ldr     x1, [sp, #168]
    str     x1, [x0, #240]          /* x30 into out[30] */
    ldr     x1, [sp, #176]
    str     x1, [x0, #0]            /* x0 into out[0] */
    add     x0, x0, #256
    stp     q0, q1,   [x0, #0]
    stp     q2, q3,   [x0, #32]
    stp     q4, q5,   [x0, #64]
    stp     q6, q7,   [x0, #96]
    stp     q8, q9,   [x0, #128]
    stp     q10, q11, [x0, #160]
    stp     q12, q13, [x0, #192]
    stp     q14, q15, [x0, #224]
    stp     q16, q17, [x0, #256]
    stp     q18, q19, [x0, #288]
    stp     q20, q21, [x0, #320]
    stp     q22, q23, [x0, #352]
    stp     q24, q25, [x0, #384]
    stp     q26, q27, [x0, #416]
    stp     q28, q29, [x0, #448]
    stp     q30, q31, [x0, #480]
    ldp     x19, x20, [sp, #0]
    ldp     x21, x22, [sp, #16]
    ldp     x23, x24, [sp, #32]
    ldp     x25, x26, [sp, #48]
    ldp     x27, x28, [sp, #64]
    ldp     x29, x30, [sp, #80]
    ldp     d8, d9,   [sp, #96]
    ldp     d10, d11, [sp, #112]
    ldp     d12, d13, [sp, #128]
    ldp     d14, d15, [sp, #144]
    add     sp, sp, #192
    ret
    .size pl_regtest, . - pl_regtest
