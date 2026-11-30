/* SPDX-License-Identifier: MIT
 *
 * The per-thread context that entry.S and the C side share.
 *
 * A guest thread's registers are saved here when it makes a system call
 * (its patched `svc #0` branches to a stub, which calls ao_svc_entry), and
 * loaded from here when it resumes. The offsets are written out for the
 * assembler; ao_ctx.c checks them against the C structure at compile time.
 */
#pragma once

/* struct ao_regs */
#define R_X(n)      ((n) * 8)      /* x0..x30 */
#define R_SP        248
#define R_PC        256            /* where the thread resumes; bit 0 set: a trap at pc & ~1 */
#define R_NZCV      264
#define R_FPCR      272
#define R_FPSR      280
#define R_TPIDR     288            /* the guest's TPIDR_EL0 */
#define R_V         304            /* q0..q31 */
#define R_SIZE      816

/* struct ao_thread: the assembler's part comes first */
#define T_REGS          0
#define T_HOST_SP       816        /* the top of this thread's host stack */
#define T_HOST_TP       824        /* PC build only: the host libc's TPIDR_EL0 */
#define T_STUB_RET      832        /* the stub epilogue of the call being served */
#define T_RESUME_KIND   840
#define T_RESUME_STUB   848        /* the stub epilogue that a full resume returns through */
#define T_HTHREAD       864        /* console: libounce's Thread, so TLS+0x1e8 finds the context */

/* How a thread resumes (T_RESUME_KIND). */
#define AO_RESUME_STUB 0          /* through the stub epilogue at T_RESUME_STUB, every register restored */
#define AO_RESUME_JUMP 1          /* a jump to regs.pc, as a function entry: x16 and x17 are not kept */

/* The stub that replaces each patched instruction. */
#define AO_STUB_SIZE       48
#define AO_STUB_EPILOGUE   20     /* offset of the stub's return path */

/* libounce's ThreadVars.thread_ptr, in the thread's TLS (TPIDRRO_EL0). */
#define AO_TLS_THREAD_PTR  0x1e8

/* The PC build finds a thread's context by its host thread id, in a table
 * indexed by the id itself: Linux's thread ids are below 2^22 (its largest
 * pid_max), so no two live threads share a slot. (A table indexed by the
 * id modulo 4096 gave two threads the same context whenever their ids met
 * modulo 4096: each then ran the other's calls on the other's host stack,
 * which ended the loader with a fault or "stack corruption detected".)
 * 32 MiB of .bss, of which only the pages of ids in use are ever touched. */
#define AO_HOST_CTX_SLOTS  (1 << 22)

#ifndef __ASSEMBLER__
#include <stdint.h>

typedef struct ao_regs {
    uint64_t x[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t nzcv;
    uint64_t fpcr;
    uint64_t fpsr;
    uint64_t tpidr;
    uint64_t pad;
    __uint128_t v[32];
} ao_regs;

struct task;

typedef struct ao_thread {
    ao_regs regs;
    uint64_t host_sp;
    uint64_t host_tp;
    uint64_t stub_ret;
    uint64_t resume_kind;
    uint64_t resume_stub;
    uint64_t pad;
    /* T_HTHREAD: libounce's Thread on the console (opaque here). */
    uint8_t  hthread[128] __attribute__((aligned(16)));
    /* Free for the C side from here on. */
    struct task *task;
    void *host_stack;
    uint64_t host_stack_size;
    int tid;
    int exiting;
    uint64_t clear_tid;     /* CLONE_CHILD_CLEARTID, set_tid_address */
    uint64_t sigmask;
    /* ksignal.c (k_lock): the thread's own signals and how they reach it. */
    uint64_t sig_pending;        /* thread-directed: tgkill, tkill, SIGPIPE, traps, SIGSYS */
    struct ksigq *sig_queue;     /* their siginfo, oldest first */
    uint64_t saved_sigmask;      /* sigsuspend, ppoll, pselect6, epoll_pwait: the mask after the call */
    int restore_sigmask;         /* saved_sigmask is to come back */
    int sigmask_keep;            /* ...but after the handler when the call returns this (-errno) */
    uint64_t ss_sp, ss_size;     /* sigaltstack: ss_size 0 is none */
    uint32_t ss_flags;           /* as set: LX_SS_AUTODISARM, LX_SS_DISABLE */
    uint64_t orig_x0;            /* the call's first argument, for a restart */
    int restart_kind;            /* ERESTART_RESTARTBLOCK: the call to go on with (ksignal.c) */
    uint64_t restart_deadline;   /* its end (monotonic ns) */
    uint64_t restart_rem;        /* nanosleep's rem */
    uint64_t futex_addr;         /* the word it waits on in futex (a signal wakes it there) */
    uint64_t sigwait_set;        /* rt_sigtimedwait's set while it waits: still blocked (Linux's real_blocked) */
    int sig_redo;                /* rt_sigreturn: the restored pc is an svc, made again at once */
    volatile uint64_t paused_pc; /* where a hold (kplat_hold) stopped its own code; 0: unknown */
    volatile int parked_in_guest;/* the PC: parked in the hold signal, its code stopped at paused_pc */
    uint64_t async_due;          /* a signal waits while it runs its own code: interrupted after this */
    int inject_state;            /* asynchronous delivery: 1 its next instruction leads into the loader */
    uint64_t inject_pc;          /* that instruction */
    uint32_t inject_insn;        /* what it was */
    uint32_t inject_hold;        /* the hold on the other threads, ended once it is in */
    uint64_t inject_at;          /* when it was let go (the entry watchdog) */
    uint64_t inject_slot;        /* the slot its patched instruction branches to */
    int inject_fails;            /* tries that could not be made since (fewer ones each time) */
    int jc_paused;               /* paused by the platform for a job-control stop (console) */
    int jc_parking;              /* in k_jc_park (its own kcond_wait does not park again) */
    int sud_mode;                /* PR_SET_SYSCALL_USER_DISPATCH: 0 off */
    uint64_t sud_selector, sud_off, sud_len;
    uint64_t cpu_lent;           /* CPU time it spent running fork children, charged to them */
    /* proc.c: a thread started on a stack of its own, while its sp is still
     * that stack's top: what its creator left just below it (Go's
     * runtime·clone), which every svc stub's prologue overwrites. */
    uint64_t fresh_sp;
    uint64_t fresh_red[3];
    uint64_t robust_list;
    void *user;
    struct ao_thread *next_dead;
    /* ktrace.c: what the thread is doing, for the flight recorder and the
     * quit (+). in_kernel: set from ao_dispatch's start until after it
     * lets go of k_lock (0: guest code, or about to return to it). */
    volatile int in_kernel;
    uint32_t last_nr;           /* its latest system call */
    uint64_t last_ns;           /* when that began */
    uint64_t kt_seq;            /* its slot in the flight recorder */
    void *volatile waiting_on;  /* the kcond it waits on, inside a call */
    struct ao_thread *live_next, *live_prev;   /* k_live */
    int live;                   /* on k_live */
    int paused;                 /* stopped for good at the quit */
    void *old_mm;               /* k_retire_mm: its process left this memory */
    /* proc.c: a fork child runs in the memory this thread runs in, on
     * another thread, until it calls execve or exits; meanwhile this thread
     * is held (fork_hold: the hold's id) and must not touch that memory. The
     * fields below are written with k_lock held, but host_tid (the thread
     * itself, as it starts). */
    volatile uint32_t fork_hold;
    volatile int fork_parked;   /* held, waiting in k_fork_park (the PC: maybe in its signal handler) */
    int fork_paused;            /* console: held, paused in its own code (kplat_hold) */
    int in_call;                /* in a system call: it passes k_fork_park before its code runs again */
    int unlocked_safe;          /* without k_lock in a wait that touches no guest memory */
    uint32_t fork_holding;      /* the hold it is taking as it forks (released if it ends meanwhile) */
    volatile long host_tid;     /* the PC: its host thread's id (the signal that holds it) */
    /* Its name (PR_SET_NAME, /proc/PID/task/TID/comm) when it is not its
     * process's main thread, whose name is the process's (task.comm):
     * k_thread_name in proc.c. */
    char comm[16];
    /* gpu_nx.c: inside OunceVK through one of the loader's thunks. Like
     * in_kernel, it keeps a fork's hold from pausing the thread, which may
     * hold the driver's locks, and the quit until its deadline. */
    volatile int in_driver;
} ao_thread;

/* entry.S */
extern void ao_svc_entry(void);
/* Resumes the thread described by t (never returns). */
extern void ao_resume(ao_thread *t) __attribute__((noreturn));
/* The return from a signal handler that has no sa_restorer (ksignal.c):
 * rt_sigreturn, made as a patched svc makes a call. */
extern void ao_sigreturn_tramp(void);

/* Called by entry.S on the thread's host stack after its registers are saved.
 * When it returns, the thread resumes as t->resume_kind says. */
void ao_dispatch(ao_thread *t);
#endif
