/* SPDX-License-Identifier: MIT
 *
 * execve: maps a program and its interpreter (ld.so) into a new address
 * space and sets up the stack the way Linux does.
 */
#include "kernel.h"
#include "backend.h"
#include "cred.h"
#include "ao_elf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PG AO_PAGE
#define STACK_MAX (8UL << 20)
#define STACK_MIN (256UL << 10)

/* What this CPU has (the console's Cortex-A78C class cores, which the PC's
 * qemu also has). CPUID is left out on purpose: with it, glibc and OpenSSL
 * read MIDR_EL1, which ends the process on the console. */
#define HWCAP_FP (1UL << 0)
#define HWCAP_ASIMD (1UL << 1)
#define HWCAP_AES (1UL << 3)
#define HWCAP_PMULL (1UL << 4)
#define HWCAP_SHA1 (1UL << 5)
#define HWCAP_SHA2 (1UL << 6)
#define HWCAP_CRC32 (1UL << 7)
#define HWCAP_ATOMICS (1UL << 8)
#define HWCAP_FPHP (1UL << 9)
#define HWCAP_ASIMDHP (1UL << 10)
#define HWCAP_ASIMDRDM (1UL << 12)
#define HWCAP_LRCPC (1UL << 15)
#define HWCAP_DCPOP (1UL << 16)
#define HWCAP_ASIMDDP (1UL << 20)
static const uint64_t k_hwcap = HWCAP_FP | HWCAP_ASIMD | HWCAP_AES | HWCAP_PMULL | HWCAP_SHA1 | HWCAP_SHA2 |
                                HWCAP_CRC32 | HWCAP_ATOMICS | HWCAP_FPHP | HWCAP_ASIMDHP | HWCAP_ASIMDRDM |
                                HWCAP_LRCPC | HWCAP_DCPOP | HWCAP_ASIMDDP;

static int load_image(mm *m, vnode *vn, const char *name, ao_image **out)
{
    uint8_t *data;
    size_t size;
    int rc = vfs_readfile(vn, &data, &size);
    if (rc)
        return rc;
    char err[200];
    ao_layout lay;
    if (ao_image_layout(data, size, &lay, err, sizeof(err))) {
        klog("exec %s: %s", name, err);
        free(data);
        return -LX_ENOEXEC;
    }
    if (lay.type != ET_DYN) {
        klog("exec %s: not position-independent (ET_EXEC); only PIE programs can be placed", name);
        free(data);
        return -LX_ENOEXEC;
    }
    size_t span = lay.vhi - lay.vlo;
    /* With room on both sides for stub islands (image.c), as mm.c keeps
     * for ld.so's libraries; what the islands do not take goes back. */
    size_t al = lay.align > AO_PAGE ? lay.align : AO_PAGE;
    size_t slack = mm_island_slack(span, al);
    uintptr_t s0 = (uintptr_t)be_span_reserve(slack + span + slack, al);
    if (!s0) {
        free(data);
        return -LX_ENOMEM;
    }
    uintptr_t lo = s0 + slack, hi = lo + span;
    ao_island_space space = {s0, lo, hi, hi + slack};
    ao_image *img = calloc(1, sizeof(*img));
    if (!img || ao_image_map(img, data, size, lo - lay.vlo, &space, name, err, sizeof(err))) {
        klog("exec %s: %s", name, img ? err : "out of memory");
        free(img);
        free(data);
        be_span_release((void *)s0, slack + span + slack);
        return -LX_ENOEXEC;
    }
    free(data);
    uintptr_t b_end = img->isl_hi[0] > img->isl_lo[0] ? img->isl_lo[0] : lo;
    if (b_end > s0)
        be_span_release((void *)s0, b_end - s0);
    uintptr_t a_beg = img->isl_hi[1] > img->isl_lo[1] ? img->isl_hi[1] : hi;
    if (hi + slack > a_beg)
        be_span_release((void *)a_beg, hi + slack - a_beg);
    mm_insert_image(m, img, lo, hi);
    mm_add_islands(m, img);
    *out = img;
    return 0;
}

/* A regular file the task may execute (root too needs some x bit). */
static int check_exec(task *t, vnode *vn)
{
    if (!LX_S_ISREG(vn->mode) || !(vn->mode & 0111))
        return -LX_EACCES;
    return k_permission(t ? &t->cred : NULL, vn, K_MAY_EXEC);
}

/* The credentials the program in vn runs with: its setuid bit makes the
 * file's owner the effective (and saved) uid, its setgid bit (with group
 * execute) the file's group the effective gid; the saved and file system
 * ids follow the effective ones, as after any execve. *secure: the ids
 * changed or differ from the real ones (AT_SECURE: then glibc ignores
 * LD_LIBRARY_PATH, LD_PRELOAD and the like). */
static void exec_cred(task *t, vnode *vn, kcred *nc, int *secure)
{
    static const kcred root;
    const kcred *old = t ? &t->cred : &root;
    *nc = *old;
    if (vn->mode & (LX_S_ISUID | LX_S_ISGID)) {
        lx_stat st;
        vn_stat(vn, &st);
        if (vn->mode & LX_S_ISUID)
            nc->euid = st.st_uid;
        if ((vn->mode & (LX_S_ISGID | 010)) == (LX_S_ISGID | 010))
            nc->egid = st.st_gid;
    }
    nc->suid = nc->fsuid = nc->euid;
    nc->sgid = nc->fsgid = nc->egid;
    *secure = nc->euid != nc->uid || nc->egid != nc->gid || nc->euid != old->euid ||
              (nc->egid != old->egid && !cred_in_group(old, nc->egid));
}

/* Builds the initial stack: argc, argv, envp, auxv and the strings. */
static uint64_t build_stack(task *t, uintptr_t base, size_t size, char *const argv[], char *const envp[], const char *execfn,
                            ao_image *main, ao_image *interp, const kcred *cr, int secure)
{
    uint8_t *top = (uint8_t *)base + size;
    uint8_t *sp = top;
    int argc = 0, envc = 0;
    while (argv && argv[argc])
        argc++;
    while (envp && envp[envc])
        envc++;
    uint64_t *argp = malloc(sizeof(uint64_t) * (argc + 1));
    uint64_t *envpp = malloc(sizeof(uint64_t) * (envc + 1));

#define PUSH_STR(s)                         \
    ({                                      \
        size_t _l = strlen(s) + 1;          \
        sp -= _l;                           \
        memcpy(sp, (s), _l);                \
        (uint64_t)(uintptr_t)sp;            \
    })
    uint64_t execfn_p = PUSH_STR(execfn);
    for (int i = envc - 1; i >= 0; i--)
        envpp[i] = PUSH_STR(envp[i]);
    for (int i = argc - 1; i >= 0; i--)
        argp[i] = PUSH_STR(argv[i]);
    uint64_t platform_p = PUSH_STR("aarch64");
    sp = (uint8_t *)((uintptr_t)sp & ~15UL);
    sp -= 16;
    be_random(sp, 16);
    uint64_t random_p = (uint64_t)(uintptr_t)sp;

    uint64_t aux[64];
    int na = 0;
#define AUX(k, v) (aux[na++] = (k), aux[na++] = (uint64_t)(v))
    AUX(AT_PHDR, main->phdr);
    AUX(AT_PHENT, sizeof(Elf64_Phdr));
    AUX(AT_PHNUM, main->phnum);
    AUX(AT_PAGESZ, PG);
    AUX(AT_BASE, interp ? interp->base : 0);
    AUX(AT_FLAGS, 0);
    AUX(AT_ENTRY, main->entry);
    AUX(AT_UID, cr->uid);
    AUX(AT_EUID, cr->euid);
    AUX(AT_GID, cr->gid);
    AUX(AT_EGID, cr->egid);
    AUX(AT_SECURE, secure);
    AUX(AT_RANDOM, random_p);
    AUX(AT_HWCAP, k_hwcap);
    AUX(AT_HWCAP2, 0);
    AUX(AT_CLKTCK, 100);
    AUX(AT_PLATFORM, platform_p);
    AUX(AT_EXECFN, execfn_p);
    AUX(AT_MINSIGSTKSZ, 5120);
    AUX(AT_NULL, 0);

    size_t words = 1 + (size_t)argc + 1 + (size_t)envc + 1 + (size_t)na;
    sp -= words * 8;
    sp = (uint8_t *)((uintptr_t)sp & ~15UL);
    uint64_t *w = (uint64_t *)sp;
    *w++ = (uint64_t)argc;
    for (int i = 0; i < argc; i++)
        *w++ = argp[i];
    *w++ = 0;
    for (int i = 0; i < envc; i++)
        *w++ = envpp[i];
    *w++ = 0;
    memcpy(w, aux, (size_t)na * 8);
    /* Keep a copy of the auxv for /proc/<pid>/auxv (synth.c): rustix reads
     * that file when it cannot use PR_GET_AUXV, and coreutils' tools are
     * rustix's clients here. */
    free(t->auxv);
    t->auxv = malloc((size_t)na * 8);
    if (t->auxv) {
        memcpy(t->auxv, aux, (size_t)na * 8);
        t->auxv_len = (size_t)na * 8;
    } else {
        t->auxv_len = 0;
    }
    free(argp);
    free(envpp);
    return (uint64_t)(uintptr_t)sp;
}

static int read_shebang(vnode *vn, char *interp, size_t ilen, char *arg, size_t alen)
{
    char buf[256];
    long n = vn->ops->pread ? vn->ops->pread(vn, buf, sizeof(buf) - 1, 0) : -1;
    if (n < 2 || buf[0] != '#' || buf[1] != '!')
        return 0;
    buf[n] = 0;
    char *p = buf + 2;
    char *nl = strchr(p, '\n');
    if (nl)
        *nl = 0;
    while (*p == ' ' || *p == '\t')
        p++;
    char *e = p;
    while (*e && *e != ' ' && *e != '\t')
        e++;
    if (e == p)
        return 0;
    char *a = *e ? e + 1 : e;
    *e = 0;
    while (*a == ' ' || *a == '\t')
        a++;
    size_t al = strlen(a);
    while (al && (a[al - 1] == ' ' || a[al - 1] == '\t' || a[al - 1] == '\r'))
        a[--al] = 0;
    snprintf(interp, ilen, "%s", p);
    snprintf(arg, alen, "%s", a);
    return 1;
}

/* The main thread's stack: RLIMIT_STACK, how far Linux lets it grow, but
 * at most 8 MiB (all of it is committed at once here) and room for the
 * arguments and environment and STACK_MIN more. */
static size_t stack_size(const task *t, char *const argv[], char *const envp[])
{
    size_t strings = 0;
    for (int i = 0; argv && argv[i]; i++)
        strings += strlen(argv[i]) + 1 + 8;
    for (int i = 0; envp && envp[i]; i++)
        strings += strlen(envp[i]) + 1 + 8;
    uint64_t lim = t ? t->rlim[3].rlim_cur : STACK_MAX;
    size_t size = lim < STACK_MAX ? (size_t)lim : STACK_MAX;
    if (size < strings + STACK_MIN)
        size = strings + STACK_MIN;
    return (size + PG - 1) & ~(PG - 1);
}

/* Loads the program into a new address space. On success, *out_mm holds
 * it, th->regs the entry state and *cred the credentials it runs with; the
 * caller swaps them in. */
static long exec_load(task *t, const char *path, char *const argv[], char *const envp[], int depth, mm **out_mm,
                      ao_regs *regs, char *exe, size_t exelen, kcred *cred)
{
    vnode *vn;
    int rc = vfs_lookup(t, LX_AT_FDCWD, path, 1, &vn);
    if (rc)
        return rc;
    rc = check_exec(t, vn);
    if (rc) {
        vn_put(vn);
        return rc;
    }
    char sh[256], sharg[256];
    if (read_shebang(vn, sh, sizeof(sh), sharg, sizeof(sharg))) {
        vn_put(vn);
        if (depth > 4)
            return -LX_ELOOP;
        int argc = 0;
        while (argv && argv[argc])
            argc++;
        char **nargv = calloc((size_t)argc + 4, sizeof(char *));
        int k = 0;
        nargv[k++] = sh;
        if (sharg[0])
            nargv[k++] = sharg;
        nargv[k++] = (char *)path;
        for (int i = 1; i < argc; i++)
            nargv[k++] = argv[i];
        long r = exec_load(t, sh, nargv, envp, depth + 1, out_mm, regs, exe, exelen, cred);
        free(nargv);
        return r;
    }
    uint8_t magic[4];
    if (!vn->ops->pread || vn->ops->pread(vn, magic, 4, 0) != 4 || memcmp(magic, "\177ELF", 4)) {
        vn_put(vn);
        return -LX_ENOEXEC;
    }

    /* A script's own setuid bit is ignored (its interpreter's counts), as
     * on Linux: this is the ELF file that runs. */
    int secure;
    exec_cred(t, vn, cred, &secure);
    mm *m = mm_new();
    ao_image *main_img = NULL, *interp = NULL;
    rc = load_image(m, vn, path, &main_img);
    char fullpath[K_PATH_MAX];
    if (vfs_path_of(vn, fullpath, sizeof(fullpath)) < 0)
        snprintf(fullpath, sizeof(fullpath), "%s", path);
    vn_put(vn);
    if (rc) {
        mm_destroy(m);
        return rc;
    }
    if (main_img->interp[0]) {
        vnode *iv;
        rc = vfs_lookup(t, LX_AT_FDCWD, main_img->interp, 1, &iv);
        if (!rc && (rc = check_exec(t, iv)) != 0)
            vn_put(iv);
        else if (!rc) {
            char ipath[K_PATH_MAX];
            if (vfs_path_of(iv, ipath, sizeof(ipath)) < 0)
                snprintf(ipath, sizeof(ipath), "%s", main_img->interp);
            rc = load_image(m, iv, ipath, &interp);
            vn_put(iv);
        }
        if (rc) {
            klog("exec %s: interpreter %s: error %d", path, main_img->interp, rc);
            mm_destroy(m);
            return rc;
        }
        m->interp = interp;
    }
    size_t ssize = stack_size(t, argv, envp);
    uintptr_t stack = mm_anon(m, ssize, LX_PROT_READ | LX_PROT_WRITE);
    if (!stack) {
        mm_destroy(m);
        return -LX_ENOMEM;
    }
    memset(regs, 0, sizeof(*regs));
    regs->sp = build_stack(t, stack, ssize, argv, envp, path, main_img, interp, cred, secure);
    regs->pc = interp ? interp->entry : main_img->entry;
    snprintf(exe, exelen, "%s", fullpath);
    *out_mm = m;
    return 0;
}

static char *join_args(char *const argv[], size_t *len)
{
    size_t n = 0;
    for (int i = 0; argv && argv[i]; i++)
        n += strlen(argv[i]) + 1;
    char *b = malloc(n ? n : 1);
    size_t p = 0;
    for (int i = 0; argv && argv[i]; i++) {
        size_t l = strlen(argv[i]) + 1;
        memcpy(b + p, argv[i], l);
        p += l;
    }
    *len = n;
    return b;
}

/* Called with the arguments already copied out of guest memory. */
long k_execve(ao_thread *th, const char *path, char *const argv[], char *const envp[])
{
    task *t = th->task;
    mm *nm;
    ao_regs regs;
    char exe[K_PATH_MAX];
    kcred cred;
    if (t->fork_parent && !k_on_parents_thread(th, t)) {
        /* A thread a fork child started (one that never ran execve, like a
         * daemon) cannot give the parent back the thread the child runs on,
         * and the parent's memory cannot be copied back under that one.
         * Linux would end the child's other threads; this refuses, rarely
         * as it happens, rather than run the parent and the child at once
         * in the same memory. */
        klog("pid %d (%s): execve from a thread of a fork child that never ran execve: refused", t->pid, t->comm);
        return -LX_EAGAIN;
    }
    long rc = exec_load(t, path, argv, envp, 0, &nm, &regs, exe, sizeof(exe), &cred);
    if (rc)
        return rc;

    /* Past the point of no return. */
    t->cred = cred;
    if (t->fork_parent) {
        /* This child ran in its parent's memory since fork: give that back,
         * once the threads it may have started are stopped (they end, as
         * execve ends a process's other threads). The new program runs on a
         * host thread of its own; this one goes back to the parent
         * (proc.c). */
        uint32_t stop = k_fork_child_stop(th);
        snprintf(t->exe, sizeof(t->exe), "%s", exe);
        free(t->cmdline);
        t->cmdline = join_args(argv, &t->cmdline_len);
        const char *base = strrchr(exe, '/');
        snprintf(t->comm, sizeof(t->comm), "%.15s", base ? base + 1 : exe);
        fdt_close_cloexec(t->fdt);
        k_signal_exec(th);   /* handlers, altstack, timers (ksignal.c) */
        for (int i = 1; i <= LX_NSIG; i++)
            if (t->sigact[i].handler > LX_SIG_IGN)
                t->sigact[i].handler = LX_SIG_DFL;
        k_fork_child_detach(th, nm, &regs, stop);
        return 0;
    }
    k_retire_mm(t->mm, t, th);   /* other threads end, as Linux's execve ends them */
    t->mm = nm;
    /* The thread that ran execve is the process's only one now, and its
     * leader: it takes the pid as its id, as on Linux. */
    t->nthreads = 1;
    th->tid = t->pid;
    snprintf(t->exe, sizeof(t->exe), "%s", exe);
    free(t->cmdline);
    t->cmdline = join_args(argv, &t->cmdline_len);
    const char *base = strrchr(exe, '/');
    snprintf(t->comm, sizeof(t->comm), "%.15s", base ? base + 1 : exe);
    fdt_close_cloexec(t->fdt);
    k_signal_exec(th);   /* handlers, altstack, timers (ksignal.c) */
    for (int i = 1; i <= LX_NSIG; i++)
        if (t->sigact[i].handler > LX_SIG_IGN)
            t->sigact[i].handler = LX_SIG_DFL;
    th->regs = regs;
    th->resume_kind = AO_RESUME_JUMP;
    th->clear_tid = 0;
    return 0;
}
