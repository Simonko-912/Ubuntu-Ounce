/* SPDX-License-Identifier: MIT
 *
 * The way in and out of the "kernel" for guest code.
 *
 * Each `svc #0` (and each trap instruction) in guest code is replaced, when
 * the image is mapped, by a branch to a stub of its own (image.c writes it):
 *
 *     stp  x16, x17, [sp, #-32]!
 *     str  x30, [sp, #16]
 *     ldr  x16, <resume pc, or trap site | 1>
 *     ldr  x17, <ao_svc_entry>
 *     blr  x17
 *   epilogue (AO_STUB_EPILOGUE):
 *     ldr  x30, [sp, #16]
 *     ldp  x16, x17, [sp], #32
 *     b    <the instruction after the svc>
 *
 * ao_svc_entry saves every register in the thread's context, switches to
 * the thread's host stack and calls ao_dispatch. ao_resume then restores
 * the registers, so that a system call keeps every register but x0, as on
 * Linux, and returns through a stub epilogue: the epilogue restores x16,
 * x17 and x30 from the guest stack, so no register is needed for the final
 * branch.
 *
 * The context is found without touching any guest register:
 *   - console: libounce's ThreadVars.thread_ptr (TPIDRRO_EL0 + 0x1e8) is the
 *     libounce Thread embedded in the context at T_HTHREAD;
 *   - PC build (AO_HOST, under qemu-aarch64 with the host libc): a table
 *     indexed by the host thread id (exactly: see AO_HOST_CTX_SLOTS), and
 *     TPIDR_EL0 swapped with the host libc's.
 */
#include "ao_ctx.h"

#ifdef AO_HOST
    .bss
    .balign 8
    .global ao_host_ctx_table
ao_host_ctx_table:
    .space 8 * AO_HOST_CTX_SLOTS
#endif

    .text

    .global ao_svc_entry
    .type   ao_svc_entry, %function
    .balign 16
ao_svc_entry:
    /* [sp] = guest x16, [sp+8] = guest x17, [sp+16] = guest x30;
     * x16 = the stub's literal; x30 = the stub's epilogue; x17 is free. */
#ifdef AO_HOST
    stp     x0, x8, [sp, #-16]!
    mov     x8, #178                    /* gettid */
    svc     #0
    adrp    x17, ao_host_ctx_table
    add     x17, x17, :lo12:ao_host_ctx_table
    and     x0, x0, #(AO_HOST_CTX_SLOTS - 1)
    ldr     x17, [x17, x0, lsl #3]
    ldp     x0, x8, [sp], #16
#else
    mrs     x17, tpidrro_el0
    ldr     x17, [x17, #AO_TLS_THREAD_PTR]
    sub     x17, x17, #T_HTHREAD
#endif
    stp     x0, x1,   [x17, #R_X(0)]
    stp     x2, x3,   [x17, #R_X(2)]
    stp     x4, x5,   [x17, #R_X(4)]
    stp     x6, x7,   [x17, #R_X(6)]
    stp     x8, x9,   [x17, #R_X(8)]
    stp     x10, x11, [x17, #R_X(10)]
    stp     x12, x13, [x17, #R_X(12)]
    stp     x14, x15, [x17, #R_X(14)]
    stp     x18, x19, [x17, #R_X(18)]
    stp     x20, x21, [x17, #R_X(20)]
    stp     x22, x23, [x17, #R_X(22)]
    stp     x24, x25, [x17, #R_X(24)]
    stp     x26, x27, [x17, #R_X(26)]
    stp     x28, x29, [x17, #R_X(28)]
    str     x16, [x17, #R_PC]
    str     x30, [x17, #T_STUB_RET]
    ldp     x0, x1, [sp]                /* the guest's x16 and x17 */
    stp     x0, x1, [x17, #R_X(16)]
    ldr     x0, [sp, #16]               /* the guest's x30 */
    str     x0, [x17, #R_X(30)]
    add     x0, sp, #32                 /* sp at the svc */
    str     x0, [x17, #R_SP]
    mrs     x0, nzcv
    str     x0, [x17, #R_NZCV]
    mrs     x0, fpcr
    mrs     x1, fpsr
    stp     x0, x1, [x17, #R_FPCR]
    mrs     x0, tpidr_el0
    str     x0, [x17, #R_TPIDR]
    add     x0, x17, #R_V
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
    mov     x19, x17
#ifdef AO_HOST
    ldr     x0, [x19, #T_HOST_TP]
    msr     tpidr_el0, x0
#endif
    ldr     x0, [x19, #T_HOST_SP]
    mov     sp, x0
    mov     x29, #0
    mov     x30, #0
    mov     x0, x19
    bl      ao_dispatch
    mov     x0, x19
    b       ao_resume
    .size   ao_svc_entry, . - ao_svc_entry

/* Restores everything but x16, x17, x30 and sp from the context at x17. */
.macro RESTORE_BODY
    add     x0, x17, #R_V
    ldp     q0, q1,   [x0, #0]
    ldp     q2, q3,   [x0, #32]
    ldp     q4, q5,   [x0, #64]
    ldp     q6, q7,   [x0, #96]
    ldp     q8, q9,   [x0, #128]
    ldp     q10, q11, [x0, #160]
    ldp     q12, q13, [x0, #192]
    ldp     q14, q15, [x0, #224]
    ldp     q16, q17, [x0, #256]
    ldp     q18, q19, [x0, #288]
    ldp     q20, q21, [x0, #320]
    ldp     q22, q23, [x0, #352]
    ldp     q24, q25, [x0, #384]
    ldp     q26, q27, [x0, #416]
    ldp     q28, q29, [x0, #448]
    ldp     q30, q31, [x0, #480]
    ldp     x0, x1, [x17, #R_FPCR]
    msr     fpcr, x0
    msr     fpsr, x1
    ldr     x0, [x17, #R_NZCV]
    msr     nzcv, x0
    ldr     x0, [x17, #R_TPIDR]
    msr     tpidr_el0, x0
    ldp     x18, x19, [x17, #R_X(18)]
    ldp     x20, x21, [x17, #R_X(20)]
    ldp     x22, x23, [x17, #R_X(22)]
    ldp     x24, x25, [x17, #R_X(24)]
    ldp     x26, x27, [x17, #R_X(26)]
    ldp     x28, x29, [x17, #R_X(28)]
    ldp     x14, x15, [x17, #R_X(14)]
    ldp     x12, x13, [x17, #R_X(12)]
    ldp     x10, x11, [x17, #R_X(10)]
    ldp     x8, x9,   [x17, #R_X(8)]
    ldp     x6, x7,   [x17, #R_X(6)]
    ldp     x4, x5,   [x17, #R_X(4)]
    ldp     x2, x3,   [x17, #R_X(2)]
    ldp     x0, x1,   [x17, #R_X(0)]
.endm

    .global ao_resume
    .type   ao_resume, %function
    .balign 16
ao_resume:
    mov     x17, x0
    ldr     x1, [x17, #T_RESUME_KIND]
    cbnz    x1, 1f
    /* Through a stub epilogue: x16, x17 and x30 go where it reads them. */
    ldr     x1, [x17, #R_SP]
    sub     x1, x1, #32
    ldp     x2, x3, [x17, #R_X(16)]
    stp     x2, x3, [x1]
    ldr     x2, [x17, #R_X(30)]
    str     x2, [x1, #16]
    mov     sp, x1
    ldr     x30, [x17, #T_RESUME_STUB]
    RESTORE_BODY
    ret
1:  /* A jump to regs.pc as a function entry: x16 and x17 are not kept. */
    ldr     x1, [x17, #R_SP]
    mov     sp, x1
    ldr     x30, [x17, #R_X(30)]
    ldr     x16, [x17, #R_PC]
    RESTORE_BODY
    br      x16
    .size   ao_resume, . - ao_resume

/* The return from a signal handler that names no sa_restorer (glibc's way:
 * Linux's vDSO has __kernel_rt_sigreturn, which the loader does not give).
 * The handler returns here with sp at its frame; this makes rt_sigreturn
 * as a patched svc would (a stub's prologue, then ao_svc_entry), with no
 * svc instruction in the loader's own code. x16 (the "resume pc") is this
 * trampoline: never resumed through, rt_sigreturn sets where to go. */
    .global ao_sigreturn_tramp
    .type   ao_sigreturn_tramp, %function
    .balign 16
ao_sigreturn_tramp:
    mov     x8, #139
    stp     x16, x17, [sp, #-32]!
    str     x30, [sp, #16]
    adr     x16, ao_sigreturn_tramp
    bl      ao_svc_entry
    ldr     x30, [sp, #16]
    ldp     x16, x17, [sp], #32
1:  b       1b
    .size   ao_sigreturn_tramp, . - ao_sigreturn_tramp
