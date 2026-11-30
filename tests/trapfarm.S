/* SPDX-License-Identifier: MIT
 *
 * trapfarm: a program with more traps than stubs of their own can hold
 * (120 002 of them, "brk #0; hlt #0" pairs as Chromium's CHECKs are, in
 * half a megabyte of code), so that image.c gives its traps shared stubs
 * (tests/elf-sweep.sh builds it twice: with a gap after the code, and with
 * none, where the stubs go to islands). No libc: its two system calls are
 * its own svc, which keep stubs of their own.
 *
 *   trapfarm      writes "svc ok", exits 0
 *   trapfarm t    runs a brk among the others: SIGTRAP
 *   trapfarm h    runs a hlt among the others: SIGILL
 */
    .text
    .global _start
    .type _start, %function
_start:
    ldr     x0, [sp]                /* argc */
    cmp     x0, #2
    b.lt    1f
    ldr     x1, [sp, #16]           /* argv[1] */
    ldrb    w2, [x1]
    cmp     w2, #'t'
    b.eq    brk_target
    cmp     w2, #'h'
    b.eq    hlt_target
1:  mov     x0, #1
    adr     x1, msg
    mov     x2, #7
    mov     x8, #64                 /* write */
    svc     #0
    mov     x0, #0
    mov     x8, #94                 /* exit_group */
    svc     #0
msg:
    .ascii  "svc ok\n"
    .balign 4
    .rept   40000
    brk     #0
    hlt     #0
    .endr
brk_target:
    brk     #0x123
hlt_target:
    hlt     #0x7
    .rept   40000
    brk     #1
    .endr
    .section .note.GNU-stack, "", %progbits
