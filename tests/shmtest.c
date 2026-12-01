/* SPDX-License-Identifier: MIT
 *
 * shmtest: shared memory under the loader, next to Linux (plain
 * qemu-aarch64). No libc: raw system calls, a static PIE (built like
 * tests/fork-mt.c). Each line is "NAME: value"; shm-test.sh compares the
 * two runs, knowing where the loader differs on purpose (one address per
 * object page: the same pages mapped twice are at one address), and which
 * lines only the loader answers as Linux does ("(loader only)": qemu-user
 * ignores madvise, and turns clone's namespace flags into a plain fork).
 *
 *   shmtest            every check
 *   shmtest peer FD    (internal) the other process of the cross-process checks
 *   shmtest store FILE OFF TEXT MODE
 *                      TEXT at OFF of FILE through a MAP_SHARED mapping (the
 *                      file made that long), then MODE: msync (MS_SYNC, then
 *                      munmap and close), munmap (no msync), hold (the
 *                      mapping stays: sleeps), msync-hold (both); prints
 *                      "stored" or "synced" first (persist-test, hostfs-test)
 *   shmtest coherent FILE
 *                      a mapping of FILE and its read() and write() see each
 *                      other at once (hostfs-test)
 *   shmtest replaced FILE unlink|rename msync|munmap
 *                      FILE mapped and closed; another file takes its name
 *                      (unlink and a new one, or one renamed over it); the
 *                      old mapping's stores, msync'd or unmapped, must not
 *                      reach the new file (hostfs-test)
 *   shmtest aba FILE   pwrite through the file, then the mapping puts the
 *                      old byte back: the file must have it (hostfs-test)
 *   shmtest window FILE MB
 *                      a page of a MB MiB file mapped and stored to: what
 *                      Cached grew by, and the store in the file (hostfs-test)
 *   shmtest dirty FILE MB [munmap]
 *                      MB MiB mapped, stored to, then msync (storage-quit-test:
 *                      the quit in the middle), or munmap and the end (the
 *                      loader leaves while it writes them back: hostfs-test)
 *   shmtest bigmap FILE
 *                      all of FILE mapped: its pages read in (storage-quit-test:
 *                      the quit in the middle)
 *   shmtest rwindow FILE
 *                      a page of FILE mapped read-only: what Cached grew by
 *                      (shm-test: a page cache holds what mappings need)
 *   shmtest exitcode   (internal) ends with status 7: the program a memfd
 *                      holds for check_exec_memfd
 *   shmtest cache FILE...
 *                      each FILE mapped MAP_SHARED read-only, read through
 *                      and unmapped, in turn; a moment later /proc/meminfo's
 *                      Cached, each file's pages, and whether read() still
 *                      gives the bytes its mapping showed (shm-test.sh:
 *                      page-cache retention)
 */
typedef unsigned long u64;
typedef long i64;
typedef unsigned int u32;

enum {
    NR_fcntl = 25, NR_unlinkat = 35, NR_ftruncate = 46, NR_fallocate = 47, NR_openat = 56, NR_close = 57,
    NR_read = 63, NR_write = 64, NR_pread64 = 67, NR_pwrite64 = 68, NR_readlinkat = 78, NR_fstat = 80,
    NR_exit_group = 94, NR_futex = 98, NR_uname = 160, NR_getpid = 172, NR_shmget = 194, NR_shmctl = 195,
    NR_shmat = 196, NR_shmdt = 197, NR_socketpair = 199, NR_sendmsg = 211, NR_recvmsg = 212, NR_munmap = 215,
    NR_mremap = 216, NR_clone = 220, NR_execve = 221, NR_mmap = 222, NR_mprotect = 226, NR_msync = 227,
    NR_madvise = 233, NR_wait4 = 260, NR_memfd_create = 279, NR_dup = 23, NR_fchmod = 52, NR_pipe2 = 59,
    NR_unshare = 97, NR_nanosleep = 101, NR_mincore = 232, NR_setns = 268,
};

#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_FIXED 0x10
#define MAP_ANONYMOUS 0x20
#define O_RDONLY 0
#define O_RDWR 2
#define O_CREAT 0100
#define O_TRUNC 01000
#define AT_FDCWD (-100)
#define F_ADD_SEALS 1033
#define F_GET_SEALS 1034
#define F_SEAL_SEAL 1
#define F_SEAL_SHRINK 2
#define F_SEAL_GROW 4
#define F_SEAL_WRITE 8
#define MFD_CLOEXEC 1
#define MFD_ALLOW_SEALING 2
#define MFD_NOEXEC_SEAL 8
#define SIGCHLD 17
#define MREMAP_MAYMOVE 1
#define MADV_DONTNEED 4
#define IPC_PRIVATE 0
#define IPC_CREAT 01000
#define IPC_EXCL 02000
#define IPC_RMID 0
#define IPC_STAT 2
#define IPC_INFO 3
#define SHM_RDONLY 010000
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define PG 4096
#define MAP_SHARED_VALIDATE 3
#define MAP_SYNC 0x80000
#define MADV_FREE 8
#define MADV_REMOVE 9
#define MS_ASYNC 1
#define MS_SYNC 4
#define FALLOC_FL_KEEP_SIZE 1
#define FALLOC_FL_PUNCH_HOLE 2
#define FALLOC_FL_ZERO_RANGE 0x10
#define F_SEAL_FUTURE_WRITE 0x10
#define MFD_EXEC 0x10
#define IPC_SET 1
#define SHM_LOCK 11
#define SHM_UNLOCK 12
#define SHM_STAT 13
#define SHM_EXEC 0100000
#define CLONE_NEWNS 0x20000
#define CLONE_NEWUSER 0x10000000

static i64 sc6(i64 n, i64 a, i64 b, i64 c, i64 d, i64 e, i64 f)
{
    register i64 x8 __asm__("x8") = n;
    register i64 x0 __asm__("x0") = a;
    register i64 x1 __asm__("x1") = b;
    register i64 x2 __asm__("x2") = c;
    register i64 x3 __asm__("x3") = d;
    register i64 x4 __asm__("x4") = e;
    register i64 x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory", "cc");
    return x0;
}
#define sc(n, a, b, c, d, e) sc6(n, a, b, c, d, e, 0)
#define MMAP(a, l, p, f, fd, o) sc6(NR_mmap, (i64)(a), (i64)(l), p, f, fd, (i64)(o))

static u64 slen(const char *s)
{
    u64 n = 0;
    while (s[n])
        n++;
    return n;
}

static int scmp(const char *a, const char *b)
{
    while (*a && *a == *b)
        a++, b++;
    return (unsigned char)*a - (unsigned char)*b;
}

static int has(const char *hay, u64 n, const char *needle)
{
    u64 l = slen(needle);
    for (u64 i = 0; i + l <= n; i++) {
        u64 k = 0;
        while (k < l && hay[i + k] == needle[k])
            k++;
        if (k == l)
            return 1;
    }
    return 0;
}

static void out(const char *s) { sc(NR_write, 1, (i64)s, (i64)slen(s), 0, 0); }

static void fmtnum(char *b, i64 v)
{
    char t[32];
    int i = 31, neg = v < 0;
    u64 u = neg ? (u64)(-v) : (u64)v;
    t[i] = 0;
    do {
        t[--i] = (char)('0' + u % 10);
        u /= 10;
    } while (u);
    if (neg)
        t[--i] = '-';
    int k = 0;
    while (t[i])
        b[k++] = t[i++];
    b[k] = 0;
}

static void line(const char *name, i64 v)
{
    char b[32];
    fmtnum(b, v);
    out(name);
    out(": ");
    out(b);
    out("\n");
}

static void fill(unsigned char *p, int c, u64 n)
{
    for (u64 i = 0; i < n; i++)
        p[i] = (unsigned char)c;
}

/* d = a then b. */
static void cat2(char *d, const char *a, const char *b)
{
    while (*a)
        *d++ = *a++;
    while (*b)
        *d++ = *b++;
    *d = 0;
}

/* The whole of a (small) file. */
static i64 slurp(const char *path, char *buf, u64 cap)
{
    i64 fd = sc6(NR_openat, AT_FDCWD, (i64)path, O_RDONLY, 0, 0, 0);
    if (fd < 0)
        return fd;
    u64 n = 0;
    for (;;) {
        i64 r = sc(NR_read, fd, (i64)(buf + n), (i64)(cap - 1 - n), 0, 0);
        if (r <= 0)
            break;
        n += (u64)r;
    }
    sc(NR_close, fd, 0, 0, 0, 0);
    buf[n] = 0;
    return (i64)n;
}

static char g_buf[65536];

/* A /proc/meminfo value in kB ("Shmem:", "Cached:"), or -1. */
static i64 meminfo_kb(const char *key)
{
    i64 n = slurp("/proc/meminfo", g_buf, sizeof(g_buf)), kl = (i64)slen(key);
    for (i64 i = 0; i + kl < n; i++) {
        if ((i && g_buf[i - 1] != '\n') || !has(g_buf + i, (u64)kl, key))
            continue;
        i64 v = 0;
        for (i += kl; g_buf[i] == ' '; i++)
            ;
        while (g_buf[i] >= '0' && g_buf[i] <= '9')
            v = v * 10 + (g_buf[i++] - '0');
        return v;
    }
    return -1;
}

static i64 shmem_kb(void) { return meminfo_kb("Shmem:"); }

static i64 fork_wait(int (*fn)(void *), void *arg)
{
    i64 pid = sc(NR_clone, SIGCHLD, 0, 0, 0, 0);
    if (pid == 0)
        sc(NR_exit_group, fn(arg), 0, 0, 0, 0);
    if (pid < 0)
        return pid;
    int st = 0;
    sc(NR_wait4, pid, (i64)&st, 0, 0, 0);
    return st;
}

static int under_loader(void)
{
    static char u[6 * 65];
    sc(NR_uname, (i64)u, 0, 0, 0, 0);
    return has(u + 2 * 65, 64, "ubuntu-ounce");
}

/* Names in namespaces the PC shares when Linux runs (plain qemu-aarch64:
 * its /dev/shm and its SysV keys are the host's, and other runs of this
 * test may be going on at once) are this run's own: the pid is in them. */
static char g_tag[24];   /* "-PID" */
static i64 g_key;        /* a SysV key (even: g_key + 1 is no run's) */

static void tags_init(void)
{
    i64 pid = sc(NR_getpid, 0, 0, 0, 0, 0);
    g_tag[0] = '-';
    fmtnum(g_tag + 1, pid);
    g_key = 0x5a000000 + (pid & 0x3fffff) * 2;
}

/* base and the run's tag, in buf (64 bytes). */
static const char *uniq(char *buf, const char *base)
{
    u64 n = 0;
    for (u64 i = 0; base[i] && n < 39; i++)
        buf[n++] = base[i];
    for (u64 i = 0; g_tag[i]; i++)
        buf[n++] = g_tag[i];
    buf[n] = 0;
    return buf;
}

/* ---- the peer: maps the memfd it was given, answers through it ---------- */

struct page0 {
    volatile u32 ready;     /* futex: the peer sets 1 */
    volatile u32 value;     /* the peer writes 0x5eed */
    volatile u64 peer_addr; /* where the peer mapped it */
};

struct cmsg1 {
    u64 len;
    int level, type;
    int fd;
    int pad;
};
struct iov1 {
    void *base;
    u64 len;
};
struct msghdr1 {
    void *name;
    u32 namelen, pad;
    void *iov;
    u64 iovlen;
    void *ctl;
    u64 ctllen;
    int flags, pad2;
};

/* The peer: takes the memfd from the socket sock (SCM_RIGHTS), maps it,
 * answers through it. */
static int peer(i64 sock)
{
    char data;
    struct cmsg1 cm = {0, 0, 0, -1, 0};
    struct iov1 iov = {&data, 1};
    struct msghdr1 msg = {0, 0, 0, &iov, 1, &cm, sizeof(cm), 0, 0};
    if (sc(NR_recvmsg, sock, (i64)&msg, 0, 0, 0) != 1 || cm.fd < 0)
        return 4;
    struct page0 *p = (void *)MMAP(0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, cm.fd, 0);
    if ((i64)p < 0)
        return 3;
    p->value = 0x5eed;
    p->peer_addr = (u64)p;
    __atomic_store_n(&p->ready, 1, __ATOMIC_SEQ_CST);
    sc(NR_futex, (i64)&p->ready, FUTEX_WAKE, 1, 0, 0);
    return 0;
}

/* ---- checks ----------------------------------------------------------------- */

static int child_writes(void *arg)
{
    unsigned char *p = arg;
    p[0] = 0x55;
    p[PG] = 0x66;
    return 0;
}

static int child_maps_and_exits(void *arg)
{
    (void)arg;
    i64 fd = sc(NR_memfd_create, (i64)"leak", 0, 0, 0, 0);
    sc(NR_ftruncate, fd, 1 << 20, 0, 0, 0);
    i64 a = MMAP(0, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ((char *)a)[0] = 1;
    i64 id = sc(NR_shmget, IPC_PRIVATE, 1 << 16, IPC_CREAT | 0600, 0, 0);
    char *s = (char *)sc(NR_shmat, id, 0, 0, 0, 0);
    s[0] = 7;
    sc(NR_shmctl, id, IPC_RMID, 0, 0, 0);
    return 0;   /* nothing unmapped: exit must */
}

static i64 g_sysv_id;
static int child_attaches(void *arg)
{
    (void)arg;
    char *s = (char *)sc(NR_shmat, g_sysv_id, 0, 0, 0, 0);
    if ((i64)s < 0)
        return 1;
    s[100] = 42;
    return 0;   /* no shmdt: exit detaches */
}

static void check_memfd(void)
{
    i64 fd = sc(NR_memfd_create, (i64)"shmtest", MFD_CLOEXEC | MFD_ALLOW_SEALING, 0, 0, 0);
    line("memfd_create", fd >= 0);
    line("memfd bad flags", sc(NR_memfd_create, (i64)"x", 0x100, 0, 0, 0));
    static char longname[300];
    fill((unsigned char *)longname, 'a', 299);
    line("memfd long name", sc(NR_memfd_create, (i64)longname, 0, 0, 0, 0));
    i64 st[16];
    sc(NR_fstat, fd, (i64)st, 0, 0, 0);
    u32 mode = ((u32 *)st)[4], nlink = ((u32 *)st)[5];
    line("memfd st_mode", mode);
    line("memfd st_nlink", nlink);
    line("memfd st_size", st[6]);
    char path[64] = "/proc/self/fd/", lnk[300];
    fmtnum(path + 14, fd);
    i64 n = sc(NR_readlinkat, AT_FDCWD, (i64)path, (i64)lnk, sizeof(lnk) - 1, 0);
    lnk[n > 0 ? n : 0] = 0;
    line("memfd fd link is /memfd:shmtest (deleted)", !scmp(lnk, "/memfd:shmtest (deleted)"));
    line("memfd seals at first", sc(NR_fcntl, fd, F_GET_SEALS, 0, 0, 0));
    i64 ns = sc(NR_memfd_create, (i64)"noseal", MFD_CLOEXEC, 0, 0, 0);
    line("memfd without sealing: seals", sc(NR_fcntl, ns, F_GET_SEALS, 0, 0, 0));
    line("memfd without sealing: add", sc(NR_fcntl, ns, F_ADD_SEALS, F_SEAL_GROW, 0, 0));
    sc(NR_close, ns, 0, 0, 0, 0);
    i64 nx = sc(NR_memfd_create, (i64)"noexec", MFD_CLOEXEC | MFD_NOEXEC_SEAL, 0, 0, 0);
    sc(NR_fstat, nx, (i64)st, 0, 0, 0);
    line("memfd NOEXEC_SEAL mode", ((u32 *)st)[4]);
    line("memfd NOEXEC_SEAL seals", sc(NR_fcntl, nx, F_GET_SEALS, 0, 0, 0));
    sc(NR_close, nx, 0, 0, 0, 0);

    line("memfd ftruncate", sc(NR_ftruncate, fd, 3 * PG, 0, 0, 0));
    static unsigned char pat[3 * PG];
    fill(pat, 'A', sizeof(pat));
    line("memfd pwrite", sc(NR_pwrite64, fd, (i64)pat, 3 * PG, 0, 0));
    unsigned char *a = (void *)MMAP(0, 3 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    unsigned char *b = (void *)MMAP(0, PG, PROT_READ, MAP_SHARED, fd, PG);
    line("memfd maps", (i64)a > 0 && (i64)b > 0);
    line("memfd sees pwrite", a[2 * PG] == 'A');
    a[PG] = 'z';
    line("memfd second map sees store", b[0] == 'z');
    line("memfd two maps of one page distinct (Linux 1; loader 0)", b != a + PG);
    unsigned char c = 0;
    sc(NR_pread64, fd, (i64)&c, 1, PG, 0);
    line("memfd pread sees store", c == 'z');
    n = slurp("/proc/self/maps", g_buf, sizeof(g_buf));
    line("memfd in maps (rw-s ... /memfd:shmtest (deleted))", has(g_buf, (u64)n, "rw-s") && has(g_buf, (u64)n, "/memfd:shmtest (deleted)"));
    i64 x = MMAP(0, PG, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    line("memfd PROT_EXEC shared (Linux 0; loader -13)", x < 0 ? -13 : 0);
    if (x > 0)
        sc(NR_munmap, x, PG, 0, 0, 0);

    line("seal WRITE while mapped writable", sc(NR_fcntl, fd, F_ADD_SEALS, F_SEAL_WRITE, 0, 0));
    sc(NR_munmap, (i64)a, 3 * PG, 0, 0, 0);
    line("seal WRITE while mapped read-only (O_RDWR)", sc(NR_fcntl, fd, F_ADD_SEALS, F_SEAL_WRITE, 0, 0));
    sc(NR_munmap, (i64)b, PG, 0, 0, 0);
    line("seal WRITE unmapped", sc(NR_fcntl, fd, F_ADD_SEALS, F_SEAL_WRITE, 0, 0));
    line("sealed write()", sc(NR_pwrite64, fd, (i64)pat, 1, 0, 0));
    line("sealed mmap PROT_WRITE shared", MMAP(0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) < 0 ? -1 : 0);
    i64 r = MMAP(0, PG, PROT_READ, MAP_SHARED, fd, 0);
    line("sealed mmap read-only shared", r > 0);
    line("sealed mprotect +W", sc(NR_mprotect, r, PG, PROT_READ | PROT_WRITE, 0, 0));
    unsigned char *pv = (void *)MMAP(0, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    line("sealed private writable map", (i64)pv > 0);
    pv[0] = 'p';
    line("private store stays private", ((unsigned char *)r)[0] == 'A');
    line("sealed ftruncate grow (no GROW seal)", sc(NR_ftruncate, fd, 4 * PG, 0, 0, 0));
    line("seal GROW|SHRINK|SEAL", sc(NR_fcntl, fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL, 0, 0));
    line("sealed ftruncate", sc(NR_ftruncate, fd, PG, 0, 0, 0));
    line("seal after SEAL", sc(NR_fcntl, fd, F_ADD_SEALS, F_SEAL_WRITE, 0, 0));
    sc(NR_close, fd, 0, 0, 0, 0);

    i64 fa = sc(NR_memfd_create, (i64)"falloc", 0, 0, 0, 0);
    line("fallocate memfd", sc(NR_fallocate, fa, 0, 0, 3 * PG, 0));
    sc(NR_fstat, fa, (i64)st, 0, 0, 0);
    line("size after fallocate", st[6]);
    sc(NR_close, fa, 0, 0, 0, 0);
}

static void check_fork(void)
{
    unsigned char *sa = (void *)MMAP(0, 2 * PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    i64 fd = sc(NR_memfd_create, (i64)"forked", 0, 0, 0, 0);
    sc(NR_ftruncate, fd, 2 * PG, 0, 0, 0);
    unsigned char *mf = (void *)MMAP(0, 2 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    line("fork: child status", fork_wait(child_writes, sa) | fork_wait(child_writes, mf));
    line("fork: child's write to shared anon kept", sa[0] == 0x55 && sa[PG] == 0x66);
    line("fork: child's write to memfd map kept", mf[0] == 0x55 && mf[PG] == 0x66);
    i64 n = slurp("/proc/self/maps", g_buf, sizeof(g_buf));
    line("shared anon in maps as /dev/zero (deleted)", has(g_buf, (u64)n, "/dev/zero (deleted)"));
    i64 before = shmem_kb();
    fork_wait(child_maps_and_exits, 0);
    i64 after = shmem_kb();
    line("fork: what a child mapped goes when it exits (Shmem kB same)", before >= 0 && before == after);
    sa[100] = 66;
    line("madvise DONTNEED on shared", sc(NR_madvise, (i64)sa, 2 * PG, MADV_DONTNEED, 0, 0));
    line("shared data after DONTNEED", sa[100]);
    i64 g = sc(NR_mremap, (i64)mf, 2 * PG, 4 * PG, MREMAP_MAYMOVE, 0);
    line("mremap shared grow", g > 0);
    line("mremap shared grow keeps data", g > 0 && ((unsigned char *)g)[0] == 0x55);
    line("mremap shared shrink", sc(NR_mremap, g, 4 * PG, PG, 0, 0) == g);
    line("msync mapped", sc(NR_msync, g, PG, 4, 0, 0));
    sc(NR_munmap, g, PG, 0, 0, 0);
    line("msync unmapped", sc(NR_msync, g, PG, 4, 0, 0));
    sc(NR_close, fd, 0, 0, 0, 0);
}

static i64 g_dupfd;
static int child_maps_again(void *arg)
{
    (void)arg;
    /* The parent maps these pages too: here they are the same address. */
    i64 a = MMAP(0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, g_dupfd, 0);
    return a > 0 ? 0 : 1;   /* exits without munmap */
}

/* A fork child maps what its parent maps, and ends: the parent's counts
 * must be as before (a writable map left counted would block F_SEAL_WRITE
 * for ever, and keep a SysV segment attached). */
static void check_fork_dup(void)
{
    g_dupfd = sc(NR_memfd_create, (i64)"forkdup", MFD_ALLOW_SEALING, 0, 0, 0);
    sc(NR_ftruncate, g_dupfd, PG, 0, 0, 0);
    i64 a = MMAP(0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, g_dupfd, 0);
    line("fork: child maps the parent's pages again", fork_wait(child_maps_again, 0));
    sc(NR_munmap, a, PG, 0, 0, 0);
    line("seal WRITE once the parent unmapped (the child's map went with it)", sc(NR_fcntl, g_dupfd, F_ADD_SEALS, F_SEAL_WRITE, 0, 0));
    sc(NR_close, g_dupfd, 0, 0, 0, 0);
}

static void check_fixed(void)
{
    i64 fd = sc(NR_memfd_create, (i64)"fixed", 0, 0, 0, 0);
    sc(NR_ftruncate, fd, 2 * PG, 0, 0, 0);
    sc(NR_pwrite64, fd, (i64)"hello", 5, 0, 0);
    i64 res = MMAP(0, 4 * PG, 0, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    i64 r = MMAP(res + PG, 2 * PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
    line("MAP_FIXED shared into own reservation", r == res + PG);
    line("MAP_FIXED shows the contents", r > 0 && ((char *)r)[0] == 'h');
    ((char *)r)[1] = 'E';
    char c = 0;
    sc(NR_pread64, fd, (i64)&c, 1, 1, 0);
    line("MAP_FIXED store seen by pread", c == 'E');
    i64 again = MMAP(0, 2 * PG, PROT_READ, MAP_SHARED, fd, 0);
    line("map again lands where the fixed map is (Linux 0; loader 1)", again == r);
    i64 other = MMAP(0, 8 * PG, 0, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    i64 second = MMAP(other, 2 * PG, PROT_READ, MAP_SHARED | MAP_FIXED, fd, 0);
    line("second view at another address (Linux 1; loader -22)", second == other ? 1 : second);
    sc(NR_close, fd, 0, 0, 0, 0);
}

static void check_sysv(void)
{
    i64 id = sc(NR_shmget, IPC_PRIVATE, 5000, IPC_CREAT | 0600, 0, 0);
    line("shmget", id >= 0);
    static i64 ds[14];
    line("IPC_STAT", sc(NR_shmctl, id, IPC_STAT, (i64)ds, 0, 0));
    line("shm_segsz", ds[6]);
    line("shm mode", ((u32 *)ds)[5] & 07777);
    line("shm nattch", ds[11]);
    line("shm cpid is us", (i64)((int *)ds)[20] == sc(NR_getpid, 0, 0, 0, 0, 0));
    char *s1 = (char *)sc(NR_shmat, id, 0, 0, 0, 0);
    char *s2 = (char *)sc(NR_shmat, id, 0, SHM_RDONLY, 0, 0);
    line("shmat twice", (i64)s1 > 0 && (i64)s2 > 0);
    line("two attaches distinct (Linux 1; loader 0)", s1 != s2);
    sc(NR_shmctl, id, IPC_STAT | 0x100, (i64)ds, 0, 0);
    line("nattch after two attaches (IPC_64 flag)", ds[11]);
    s1[10] = 'q';
    line("attach 2 sees attach 1", s2[10] == 'q');
    line("SHM_RDONLY mprotect +W with a writable attach in the same process (Linux -13; loader 0)", sc(NR_mprotect, (i64)s2, PG, PROT_READ | PROT_WRITE, 0, 0) == 0 ? 0 : -13);
    i64 n = slurp("/proc/sysvipc/shm", g_buf, sizeof(g_buf));
    line("/proc/sysvipc/shm lists it", n > 0 && has(g_buf, (u64)n, " 5000 "));
    n = slurp("/proc/self/maps", g_buf, sizeof(g_buf));
    line("maps shows /SYSV00000000 (deleted)", has(g_buf, (u64)n, "/SYSV00000000 (deleted)"));
    line("IPC_RMID attached", sc(NR_shmctl, id, IPC_RMID, 0, 0, 0));
    sc(NR_shmctl, id, IPC_STAT, (i64)ds, 0, 0);
    line("mode after RMID", ((u32 *)ds)[5] & 07777);
    line("shmdt 1", sc(NR_shmdt, (i64)s1, 0, 0, 0, 0));
    line("shmdt 2", sc(NR_shmdt, (i64)s2, 0, 0, 0, 0));
    line("shmdt again", sc(NR_shmdt, (i64)s2, 0, 0, 0, 0));
    line("IPC_STAT once gone", sc(NR_shmctl, id, IPC_STAT, (i64)ds, 0, 0));

    i64 k = sc(NR_shmget, g_key, 2 * PG, IPC_CREAT | IPC_EXCL | 0644, 0, 0);
    line("shmget key", k >= 0);
    line("shmget key EXCL again", sc(NR_shmget, g_key, 2 * PG, IPC_CREAT | IPC_EXCL | 0644, 0, 0));
    line("shmget key found", sc(NR_shmget, g_key, PG, 0, 0, 0) == k);
    line("shmget key too big", sc(NR_shmget, g_key, 4 * PG, 0, 0, 0));
    line("shmget unknown key", sc(NR_shmget, g_key + 1, PG, 0, 0, 0));
    g_sysv_id = k;
    line("fork: child attaches and exits", fork_wait(child_attaches, 0));
    sc(NR_shmctl, k, IPC_STAT, (i64)ds, 0, 0);
    line("nattch after the child exits", ds[11]);
    char *s3 = (char *)sc(NR_shmat, k, 0, 0, 0, 0);
    line("the child's write is there", s3[100] == 42);
    sc(NR_shmdt, (i64)s3, 0, 0, 0, 0);
    line("IPC_INFO", sc(NR_shmctl, 0, IPC_INFO, (i64)g_buf, 0, 0) >= 0);
    sc(NR_shmctl, k, IPC_RMID, 0, 0, 0);
}

static int child_writes_file(void *arg)
{
    char *p = arg;
    p[3] = 'C';
    return 0;
}

/* POSIX shared memory: glibc's shm_open is open("/dev/shm/NAME"). */
static void check_posix(void)
{
    char pbuf[64];
    const char *path = uniq(pbuf, "/dev/shm/shmtest-posix");
    sc(NR_unlinkat, AT_FDCWD, (i64)path, 0, 0, 0);
    i64 fd = sc6(NR_openat, AT_FDCWD, (i64)path, O_RDWR | O_CREAT | 0200000 /*O_NOFOLLOW*/, 0600, 0, 0);
    line("shm_open (open /dev/shm/NAME)", fd >= 0);
    line("shm ftruncate", sc(NR_ftruncate, fd, 2 * PG, 0, 0, 0));
    char *p = (char *)MMAP(0, 2 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    line("shm mmap", (i64)p > 0);
    p[0] = 'A';
    line("shm: fork child's store kept", fork_wait(child_writes_file, p) == 0 && p[3] == 'C');
    sc(NR_munmap, (i64)p, 2 * PG, 0, 0, 0);
    sc(NR_close, fd, 0, 0, 0, 0);
    fd = sc6(NR_openat, AT_FDCWD, (i64)path, O_RDONLY, 0, 0, 0);
    char b[4] = {0};
    sc(NR_pread64, fd, (i64)b, 4, 0, 0);
    line("shm: stores are the file's contents after munmap and close", b[0] == 'A' && b[3] == 'C');
    sc(NR_close, fd, 0, 0, 0, 0);
    line("shm_unlink", sc(NR_unlinkat, AT_FDCWD, (i64)path, 0, 0, 0));
}

/* ---- more: files, /dev/zero, magic links, seals, SysV, namespaces ---------- */

static i64 fsize(i64 fd)
{
    i64 st[16];
    return sc(NR_fstat, fd, (i64)st, 0, 0, 0) ? -1 : st[6];
}

static i64 fino(i64 fd)
{
    i64 st[16];
    return sc(NR_fstat, fd, (i64)st, 0, 0, 0) ? -1 : st[1];
}

static void msleep(i64 ms)
{
    i64 ts[2] = {ms / 1000, (ms % 1000) * 1000000};
    sc(NR_nanosleep, (i64)ts, 0, 0, 0, 0);
}

/* A file in /dev/shm (tmpfs; the loader's /run/shm) mapped twice, and read
 * and written through the file too: its pages are the file's. */
static void check_file(void)
{
    char pbuf[64];
    const char *path = uniq(pbuf, "/dev/shm/shmtest-file");
    sc(NR_unlinkat, AT_FDCWD, (i64)path, 0, 0, 0);
    i64 fd = sc6(NR_openat, AT_FDCWD, (i64)path, O_RDWR | O_CREAT, 0600, 0, 0);
    static unsigned char pat[3 * PG];
    fill(pat, 'F', sizeof(pat));
    line("file: pwrite", sc(NR_pwrite64, fd, (i64)pat, 3 * PG, 0, 0));
    unsigned char *a = (void *)MMAP(0, 3 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    unsigned char *b = (void *)MMAP(0, PG, PROT_READ, MAP_SHARED, fd, 2 * PG);
    line("file: maps", (i64)a > 0 && (i64)b > 0);
    a[2 * PG + 1] = 'g';
    line("file: second map sees store", b[1] == 'g');
    unsigned char c = 0;
    sc(NR_pread64, fd, (i64)&c, 1, 2 * PG + 1, 0);
    line("file: pread sees store", c == 'g');
    sc(NR_pwrite64, fd, (i64)"h", 1, 5, 0);
    line("file: map sees pwrite", a[5] == 'h');
    line("file: two maps of one page distinct (Linux 1; loader 0)", (u64)b != (u64)(a + 2 * PG));
    unsigned char *pv = (void *)MMAP(0, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    line("file: private copy sees the file", (i64)pv > 0 && pv[5] == 'h');
    if ((i64)pv > 0)
        pv[0] = 'p';
    line("file: private store stays private", a[0] == 'F');
    line("file: msync MS_SYNC", sc(NR_msync, (i64)a, 3 * PG, MS_SYNC, 0, 0));
    line("file: msync MS_ASYNC|MS_SYNC", sc(NR_msync, (i64)a, PG, MS_ASYNC | MS_SYNC, 0, 0));
    line("file: msync unaligned", sc(NR_msync, (i64)a + 1, PG, MS_SYNC, 0, 0));
    static unsigned char vec[8];
    line("file: mincore", sc(NR_mincore, (i64)a, 3 * PG, (i64)vec, 0, 0));
    line("file: mincore says in memory", vec[0] & vec[1] & vec[2] & 1);
    line("file: mincore unaligned", sc(NR_mincore, (i64)a + 1, PG, (i64)vec, 0, 0));
    i64 n = slurp("/proc/self/maps", g_buf, sizeof(g_buf));
    line("file: maps names it", has(g_buf, (u64)n, "shmtest-file"));
    line("file: MADV_REMOVE on a shared file mapping (loader only)", sc(NR_madvise, (i64)a + PG, PG, MADV_REMOVE, 0, 0));
    sc(NR_pread64, fd, (i64)&c, 1, PG, 0);
    line("file: MADV_REMOVE punches the file (loader only)", c == 0 && a[PG] == 0);
    line("file: ftruncate while mapped", sc(NR_ftruncate, fd, 4 * PG, 0, 0, 0));
    line("file: fallocate", sc(NR_fallocate, fd, 0, 4 * PG, PG, 0));
    line("file: size after fallocate", fsize(fd));
    line("file: fallocate KEEP_SIZE", sc(NR_fallocate, fd, FALLOC_FL_KEEP_SIZE, 8 * PG, PG, 0));
    line("file: size after KEEP_SIZE", fsize(fd));
    line("file: F_GET_SEALS (Linux 1; loader -22)", sc(NR_fcntl, fd, F_GET_SEALS, 0, 0, 0));
    sc(NR_munmap, (i64)a, 3 * PG, 0, 0, 0);
    sc(NR_munmap, (i64)b, PG, 0, 0, 0);
    if ((i64)pv > 0)
        sc(NR_munmap, (i64)pv, PG, 0, 0, 0);
    sc(NR_close, fd, 0, 0, 0, 0);
    fd = sc6(NR_openat, AT_FDCWD, (i64)path, O_RDONLY, 0, 0, 0);
    c = 0;
    sc(NR_pread64, fd, (i64)&c, 1, 2 * PG + 1, 0);
    line("file: the stores are its contents after munmap and close", c == 'g');
    line("file: fallocate on a read-only fd", sc(NR_fallocate, fd, 0, 0, PG, 0));
    sc(NR_close, fd, 0, 0, 0, 0);
    sc(NR_unlinkat, AT_FDCWD, (i64)path, 0, 0, 0);
}

static void check_more(void)
{
    line("memfd MFD_EXEC|MFD_NOEXEC_SEAL", sc(NR_memfd_create, (i64)"x", MFD_EXEC | MFD_NOEXEC_SEAL, 0, 0, 0));
    line("memfd bad name pointer", sc(NR_memfd_create, 16, 0, 0, 0, 0));
    i64 fd = sc(NR_memfd_create, (i64)"more", MFD_ALLOW_SEALING, 0, 0, 0);
    sc(NR_ftruncate, fd, 2 * PG, 0, 0, 0);
    unsigned char *a = (void *)MMAP(0, 2 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    a[0] = 'm';
    /* /proc/self/fd/N: the memfd itself, not its text. */
    char path[64] = "/proc/self/fd/";
    fmtnum(path + 14, fd);
    i64 r = sc6(NR_openat, AT_FDCWD, (i64)path, O_RDONLY, 0, 0, 0);
    line("memfd reopened through /proc/self/fd", r >= 0);
    unsigned char c = 0;
    sc(NR_pread64, r, (i64)&c, 1, 0, 0);
    line("reopened memfd reads its contents", c == 'm');
    line("reopened memfd is the same file", fino(r) == fino(fd));
    line("reopened read-only: F_ADD_SEALS", sc(NR_fcntl, r, F_ADD_SEALS, F_SEAL_GROW, 0, 0));
    line("reopened read-only: writable shared map", MMAP(0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, r, 0) < 0 ? -13 : 0);
    sc(NR_close, r, 0, 0, 0, 0);
    line("F_ADD_SEALS unknown bits", sc(NR_fcntl, fd, F_ADD_SEALS, 0x100, 0, 0));
    line("seal FUTURE_WRITE while mapped writable", sc(NR_fcntl, fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE, 0, 0));
    a[1] = 'n';
    sc(NR_pread64, fd, (i64)&c, 1, 1, 0);
    line("FUTURE_WRITE: the mapping made before still writes", c == 'n');
    line("FUTURE_WRITE: write()", sc(NR_pwrite64, fd, (i64)"x", 1, 0, 0));
    line("FUTURE_WRITE: a new writable shared map", MMAP(0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) < 0 ? -1 : 0);
    i64 v = MMAP(0, PG, PROT_READ, MAP_SHARED_VALIDATE, fd, 0);
    line("MAP_SHARED_VALIDATE on a memfd", v > 0);
    line("MAP_SHARED_VALIDATE with MAP_SYNC", MMAP(0, PG, PROT_READ, MAP_SHARED_VALIDATE | MAP_SYNC, fd, 0));
    line("mmap of an unknown kind", MMAP(0, PG, PROT_READ, 4, fd, 0));
    line("MADV_FREE on shared memory (loader only)", sc(NR_madvise, (i64)a, PG, MADV_FREE, 0, 0));
    line("MADV_REMOVE on private memory (loader only)", sc(NR_madvise, (i64)g_buf, PG, MADV_REMOVE, 0, 0));
    sc(NR_close, fd, 0, 0, 0, 0);

    i64 g = sc(NR_memfd_create, (i64)"falloc2", 0, 0, 0, 0);
    static unsigned char z2[2 * PG];
    fill(z2, 'Z', sizeof(z2));
    sc(NR_pwrite64, g, (i64)z2, 2 * PG, 0, 0);
    line("fallocate PUNCH_HOLE without KEEP_SIZE", sc(NR_fallocate, g, FALLOC_FL_PUNCH_HOLE, 0, PG, 0));
    line("fallocate PUNCH_HOLE|KEEP_SIZE", sc(NR_fallocate, g, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, PG, 0));
    unsigned char c0 = 1, c1 = 0;
    sc(NR_pread64, g, (i64)&c0, 1, 10, 0);
    sc(NR_pread64, g, (i64)&c1, 1, PG + 10, 0);
    line("a punched hole reads zero, the rest stays", c0 == 0 && c1 == 'Z');
    line("fallocate ZERO_RANGE on a memfd", sc(NR_fallocate, g, FALLOC_FL_ZERO_RANGE, 0, PG, 0));
    line("fallocate length 0", sc(NR_fallocate, g, 0, 0, 0, 0));
    sc(NR_pwrite64, g, (i64)"e", 1, 5 * PG + 7, 0);
    line("memfd size after a write past the end", fsize(g));
    c0 = 1;
    sc(NR_pread64, g, (i64)&c0, 1, 3 * PG, 0);
    line("the hole before it reads zero", c0);
    int pfd[2];
    sc(NR_pipe2, (i64)pfd, 0, 0, 0, 0);
    line("fallocate on a pipe", sc(NR_fallocate, pfd[0], 0, 0, PG, 0));
    sc(NR_close, pfd[0], 0, 0, 0, 0);
    sc(NR_close, pfd[1], 0, 0, 0, 0);
    sc(NR_close, g, 0, 0, 0, 0);
    i64 nx = sc(NR_memfd_create, (i64)"nx", MFD_NOEXEC_SEAL, 0, 0, 0);
    line("NOEXEC_SEAL: fchmod +x", sc(NR_fchmod, nx, 0777, 0, 0, 0));
    sc(NR_close, nx, 0, 0, 0, 0);

    /* /dev/zero: private, anonymous memory; shared, shared anonymous memory. */
    i64 zf = sc6(NR_openat, AT_FDCWD, (i64)"/dev/zero", O_RDWR, 0, 0, 0);
    unsigned char *zp = (void *)MMAP(0, 2 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, zf, 0);
    line("/dev/zero private map", (i64)zp > 0 && zp[100] == 0);
    unsigned char *zs = (void *)MMAP(0, 2 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, zf, 0);
    line("/dev/zero shared map", (i64)zs > 0 && zs[100] == 0);
    sc(NR_close, zf, 0, 0, 0, 0);
    line("fork: child's write to shared /dev/zero kept", (i64)zs > 0 && fork_wait(child_writes, zs) == 0 &&
                                                            zs[0] == 0x55 && zs[PG] == 0x66);
}

/* An unlinked file reopened through /proc/self/fd (a magic link: its text
 * names nothing any more). */
static void check_unlinked(void)
{
    char pbuf[64], gbuf[64], dname[80];
    const char *path = uniq(pbuf, "/dev/shm/shmtest-gone");
    i64 fd = sc6(NR_openat, AT_FDCWD, (i64)path, O_RDWR | O_CREAT, 0600, 0, 0);
    sc(NR_pwrite64, fd, (i64)"still", 5, 0, 0);
    sc(NR_unlinkat, AT_FDCWD, (i64)path, 0, 0, 0);
    char p[64] = "/proc/self/fd/";
    fmtnum(p + 14, fd);
    i64 r = sc6(NR_openat, AT_FDCWD, (i64)p, O_RDONLY, 0, 0, 0);
    char b[6] = {0};
    sc(NR_pread64, r, (i64)b, 5, 0, 0);
    line("an unlinked file reopened through /proc/self/fd reads", r >= 0 && !scmp(b, "still"));
    sc(NR_close, r, 0, 0, 0, 0);
    sc(NR_close, fd, 0, 0, 0, 0);

    /* shm_unlink while mapped: the mapping goes on, and maps says the file
     * is deleted ("/dev/shm/NAME (deleted)" on Linux, "/NAME (deleted)"
     * here once its last descriptor closed). */
    const char *gone = uniq(gbuf, "/dev/shm/shmtest-del");
    cat2(dname, gone + 9, " (deleted)");
    fd = sc6(NR_openat, AT_FDCWD, (i64)gone, O_RDWR | O_CREAT, 0600, 0, 0);
    sc(NR_ftruncate, fd, PG, 0, 0, 0);
    char *m = (char *)MMAP(0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    sc(NR_unlinkat, AT_FDCWD, (i64)gone, 0, 0, 0);
    sc(NR_close, fd, 0, 0, 0, 0);
    if ((i64)m > 0)
        m[7] = 'd';
    i64 n = slurp("/proc/self/maps", g_buf, sizeof(g_buf));
    line("a deleted file still mapped: maps says (deleted)", (i64)m > 0 && m[7] == 'd' &&
                                                                 has(g_buf, (u64)n, dname));
    if ((i64)m > 0)
        sc(NR_munmap, (i64)m, PG, 0, 0, 0);

    /* msync and mincore on memory the program may not read: the loader
     * calls it unmapped (libunwind asks them before it reads an address,
     * and a read that faults ends the game on the console). */
    i64 none = MMAP(0, 2 * PG, 0, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned char vec[2];
    line("msync on a PROT_NONE mapping (Linux 0; loader -12)", sc(NR_msync, none, 2 * PG, MS_SYNC, 0, 0));
    line("mincore on a PROT_NONE mapping (Linux 0; loader -12)", sc(NR_mincore, none, 2 * PG, (i64)vec, 0, 0));
    sc(NR_munmap, none, 2 * PG, 0, 0, 0);
    i64 rw = MMAP(0, 2 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ((char *)rw)[0] = 1;
    ((char *)rw)[PG] = 1;
    vec[0] = vec[1] = 0;
    line("mincore on readable memory", sc(NR_mincore, rw, 2 * PG, (i64)vec, 0, 0));
    line("mincore says both pages are in memory", vec[0] & vec[1] & 1);
    line("mincore with a bad vector", sc(NR_mincore, rw, 2 * PG, 16, 0, 0));
    sc(NR_munmap, rw, 2 * PG, 0, 0, 0);
}

static void check_sysv_more(void)
{
    line("shmget size 0", sc(NR_shmget, IPC_PRIVATE, 0, IPC_CREAT | 0600, 0, 0));
    i64 id = sc(NR_shmget, IPC_PRIVATE, 3 * PG, IPC_CREAT | 0600, 0, 0);
    static i64 ds[14];
    sc(NR_shmctl, id, IPC_STAT, (i64)ds, 0, 0);
    ((u32 *)ds)[5] = 0640;
    line("IPC_SET", sc(NR_shmctl, id, IPC_SET, (i64)ds, 0, 0));
    sc(NR_shmctl, id, IPC_STAT, (i64)ds, 0, 0);
    line("mode after IPC_SET", ((u32 *)ds)[5] & 07777);
    line("SHM_LOCK", sc(NR_shmctl, id, SHM_LOCK, 0, 0, 0));
    sc(NR_shmctl, id, IPC_STAT, (i64)ds, 0, 0);
    line("SHM_LOCK shows in the mode", (((u32 *)ds)[5] & 02000) != 0);
    line("SHM_UNLOCK", sc(NR_shmctl, id, SHM_UNLOCK, 0, 0, 0));
    i64 top = sc(NR_shmctl, 0, IPC_INFO, (i64)g_buf, 0, 0), found = 0;
    for (i64 i = 0; i <= top && !found; i++)
        found = sc(NR_shmctl, i, SHM_STAT, (i64)ds, 0, 0) == id;
    line("SHM_STAT finds it by its index", found);
    char *s1 = (char *)sc(NR_shmat, id, 0, 0, 0, 0);
    line("shmat where it is attached already", sc(NR_shmat, id, (i64)s1, 0, 0, 0));
    i64 x = sc(NR_shmat, id, 0, SHM_EXEC, 0, 0);
    line("shmat SHM_EXEC (Linux 0; loader -13)", x > 0 ? 0 : x);
    if (x > 0)
        sc(NR_shmdt, x, 0, 0, 0, 0);
    sc(NR_shmdt, (i64)s1, 0, 0, 0, 0);
    sc(NR_shmctl, id, IPC_RMID, 0, 0, 0);
    i64 n = slurp("/proc/sys/kernel/shmmni", g_buf, sizeof(g_buf));
    line("/proc/sys/kernel/shmmni", n > 0 && !scmp(g_buf, "4096\n"));
}

/* No namespaces under the loader (bubblewrap then says so, and glycin runs
 * without its sandbox). qemu-user forks for clone's namespace flags: those
 * lines are the loader's only. */
static int child_exits(void *arg)
{
    (void)arg;
    return 0;
}

static void check_ns(void)
{
    i64 pid = sc(NR_clone, CLONE_NEWUSER | SIGCHLD, 0, 0, 0, 0);
    if (pid == 0)
        sc(NR_exit_group, child_exits(0), 0, 0, 0, 0);
    if (pid > 0)
        sc(NR_wait4, pid, 0, 0, 0, 0);
    line("clone CLONE_NEWUSER (loader only)", pid > 0 ? 1 : pid);
    line("unshare CLONE_NEWNS (loader only)", sc(NR_unshare, CLONE_NEWNS, 0, 0, 0, 0));
    line("unshare 0", sc(NR_unshare, 0, 0, 0, 0, 0));
    line("setns on a bad fd", sc(NR_setns, -1, 0, 0, 0, 0));
    i64 n = slurp("/proc/sys/kernel/overflowuid", g_buf, sizeof(g_buf));
    line("/proc/sys/kernel/overflowuid", n > 0 && !scmp(g_buf, "65534\n"));
}

/* A pool that grows while another mapping still shows it (a Wayland
 * client's pool, which the compositor resizes): Linux moves the remapped
 * view; here the pages have one address and grow in place, into the
 * headroom kept after them (memory taken meanwhile went elsewhere). */
static void check_grow(void)
{
    i64 fd = sc(NR_memfd_create, (i64)"pool", 0, 0, 0, 0);
    sc(NR_ftruncate, fd, 16 * PG, 0, 0, 0);
    char *a = (char *)MMAP(0, 16 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    char *b = (char *)MMAP(0, 16 * PG, PROT_READ, MAP_SHARED, fd, 0);
    a[0] = 'p';
    for (int i = 0; i < 32; i++) {
        char *x = (char *)MMAP(0, 16 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if ((i64)x > 0)
            x[0] = 1;
    }
    sc(NR_ftruncate, fd, 32 * PG, 0, 0, 0);
    i64 g = sc(NR_mremap, (i64)a, 16 * PG, 32 * PG, MREMAP_MAYMOVE, 0);
    line("a pool grows to twice its size while another mapping shows it", g > 0 && ((char *)g)[0] == 'p' && b[0] == 'p');
    if (g > 0) {
        ((char *)g)[31 * PG] = 'q';
        char c = 0;
        sc(NR_pread64, fd, (i64)&c, 1, 31 * PG, 0);
        line("its new pages are the file's", c == 'q');
        sc(NR_munmap, g, 32 * PG, 0, 0, 0);
    }
    sc(NR_munmap, (i64)b, 16 * PG, 0, 0, 0);
    sc(NR_close, fd, 0, 0, 0, 0);
}

/* ---- helpers for the other suites -------------------------------------------- */

static i64 num(const char *s)
{
    i64 v = 0;
    while (*s >= '0' && *s <= '9')
        v = v * 10 + (*s++ - '0');
    return v;
}

/* ---- what reviews found: removed segments, nested forks, past the end ------ */

#define SHM_REMAP 040000
#define NR_renameat 38

static i64 g_edge_fd;

static int edge_exits(void *arg)
{
    (void)arg;
    return 0;
}

/* A fork child maps its parent's memfd writable, and a fork child of its
 * own comes and goes: the child's mapping still counts (F_SEAL_WRITE is
 * EBUSY while it lives). */
static int edge_child(void *arg)
{
    (void)arg;
    i64 b = MMAP(0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, g_edge_fd, 0);
    line("nested fork: the child's writable shared mapping", b > 0);
    line("nested fork: its own child exits", fork_wait(edge_exits, 0));
    line("nested fork: F_SEAL_WRITE while the child's writable mapping lives",
         sc(NR_fcntl, g_edge_fd, F_ADD_SEALS, F_SEAL_WRITE, 0, 0));
    line("nested fork: the seals then", sc(NR_fcntl, g_edge_fd, F_GET_SEALS, 0, 0, 0));
    return 0;
}

static i64 blocks(i64 fd)
{
    i64 st[16];
    return sc(NR_fstat, fd, (i64)st, 0, 0, 0) ? -1 : st[8];
}

static void check_edges(void)
{
    /* SHM_REMAP over a removed segment's last attachment, at its own
     * address: the segment stays (Linux holds it across the new mapping). */
    static i64 ds[14];
    i64 id = sc(NR_shmget, IPC_PRIVATE, 2 * PG, IPC_CREAT | 0600, 0, 0);
    char *a = (char *)sc(NR_shmat, id, 0, 0, 0, 0);
    if ((i64)a > 0)
        a[0] = 'S';
    sc(NR_shmctl, id, IPC_RMID, 0, 0, 0);
    i64 b = sc(NR_shmat, id, (i64)a, SHM_REMAP, 0, 0);
    line("SHM_REMAP over a removed segment's own attach", b == (i64)a ? 1 : b);
    line("IPC_STAT after it", sc(NR_shmctl, id, IPC_STAT, (i64)ds, 0, 0));
    line("nattch after it", ds[11]);
    line("its data stays", (i64)a > 0 && a[0] == 'S');
    for (int i = 0; i < 16; i++) {
        i64 j = sc(NR_shmget, IPC_PRIVATE, PG, IPC_CREAT | 0600, 0, 0);
        sc(NR_shmctl, j, IPC_RMID, 0, 0, 0);
    }
    line("shmdt of it", sc(NR_shmdt, (i64)a, 0, 0, 0, 0));
    line("IPC_STAT once it is detached", sc(NR_shmctl, id, IPC_STAT, (i64)ds, 0, 0));

    /* A nested fork child's exit undoes nothing of its parent's (a fork
     * child's) mapping. The parent maps it read-only only. */
    g_edge_fd = sc(NR_memfd_create, (i64)"nest", MFD_ALLOW_SEALING, 0, 0, 0);
    sc(NR_ftruncate, g_edge_fd, PG, 0, 0, 0);
    char p[40] = "/proc/self/fd/";
    fmtnum(p + 14, g_edge_fd);
    i64 ro = sc6(NR_openat, AT_FDCWD, (i64)p, O_RDONLY, 0, 0, 0);
    i64 r = MMAP(0, PG, PROT_READ, MAP_SHARED, ro, 0);
    line("nested fork: the parent's read-only shared mapping", r > 0);
    line("nested fork: child status", fork_wait(edge_child, 0));
    line("nested fork: F_SEAL_WRITE once the child is gone", sc(NR_fcntl, g_edge_fd, F_ADD_SEALS, F_SEAL_WRITE, 0, 0));
    if (r > 0)
        sc(NR_munmap, r, PG, 0, 0, 0);
    sc(NR_close, ro, 0, 0, 0, 0);
    sc(NR_close, g_edge_fd, 0, 0, 0, 0);

    /* Pages past the end go as Linux's do: shrunk while mapped (they stay
     * for the mapping, out of st_blocks, and go with it), fallocate's past
     * the end (until a truncation or a hole), a mapping's past the end. */
    i64 fd = sc(NR_memfd_create, (i64)"b1", 0, 0, 0, 0);
    sc(NR_ftruncate, fd, 64 * PG, 0, 0, 0);
    unsigned char *q = (void *)MMAP(0, 64 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    for (int i = 0; (i64)q > 0 && i < 64; i++)
        q[i * PG] = 1;
    line("past the end: blocks of 64 written pages", blocks(fd));
    i64 s0 = shmem_kb();
    sc(NR_ftruncate, fd, PG, 0, 0, 0);
    line("past the end: blocks once shrunk to a page, still mapped", blocks(fd));
    sc(NR_munmap, (i64)q, 64 * PG, 0, 0, 0);
    line("past the end: blocks once unmapped too", blocks(fd));
    line("past the end: Shmem kB freed by the shrink and the unmap (loader only)", s0 - shmem_kb());
    sc(NR_ftruncate, fd, PG, 0, 0, 0);
    line("past the end: blocks after another ftruncate to a page", blocks(fd));
    sc(NR_close, fd, 0, 0, 0, 0);

    fd = sc(NR_memfd_create, (i64)"b2", 0, 0, 0, 0);
    line("past the end: fallocate KEEP_SIZE of 16 pages", sc(NR_fallocate, fd, FALLOC_FL_KEEP_SIZE, 0, 16 * PG, 0));
    line("past the end: their blocks", blocks(fd));
    sc(NR_ftruncate, fd, 0, 0, 0, 0);
    line("past the end: blocks after ftruncate to the same size", blocks(fd));
    sc(NR_close, fd, 0, 0, 0, 0);

    fd = sc(NR_memfd_create, (i64)"b3", 0, 0, 0, 0);
    static unsigned char xs[16 * PG];
    fill(xs, 'x', sizeof(xs));
    sc(NR_pwrite64, fd, (i64)xs, sizeof(xs), 0, 0);
    sc(NR_fallocate, fd, FALLOC_FL_KEEP_SIZE, 16 * PG, 16 * PG, 0);
    line("past the end: blocks of 16 written and 16 kept pages", blocks(fd));
    unsigned char *m3 = (void *)MMAP(0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if ((i64)m3 > 0)
        sc(NR_munmap, (i64)m3, PG, 0, 0, 0);
    line("past the end: the kept ones stay when a mapping goes", blocks(fd));
    sc(NR_ftruncate, fd, 8 * PG, 0, 0, 0);
    line("past the end: blocks after ftruncate to 8 pages", blocks(fd));
    sc(NR_close, fd, 0, 0, 0, 0);

    fd = sc(NR_memfd_create, (i64)"b4", 0, 0, 0, 0);
    sc(NR_fallocate, fd, FALLOC_FL_KEEP_SIZE, 0, 8 * PG, 0);
    line("past the end: a hole punched in kept pages",
         sc(NR_fallocate, fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, 8 * PG, 0));
    line("past the end: blocks after the hole", blocks(fd));
    sc(NR_close, fd, 0, 0, 0, 0);

    fd = sc(NR_memfd_create, (i64)"b5", 0, 0, 0, 0);
    sc(NR_ftruncate, fd, PG, 0, 0, 0);
    unsigned char *m5 = (void *)MMAP(0, 16 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if ((i64)m5 > 0)
        m5[0] = 1;
    line("past the end: blocks of a 1-page memfd mapped 16 pages", blocks(fd));
    sc(NR_munmap, (i64)m5, 16 * PG, 0, 0, 0);
    line("past the end: blocks once that mapping went", blocks(fd));
    line("fallocate past the largest offset", sc(NR_fallocate, fd, 0, 0x7fffffffffffff00L, 0x1000, 0));
    sc(NR_close, fd, 0, 0, 0, 0);
    char pbuf[64];
    const char *path = uniq(pbuf, "/dev/shm/shmtest-big");
    fd = sc6(NR_openat, AT_FDCWD, (i64)path, O_RDWR | O_CREAT | O_TRUNC, 0600, 0, 0);
    line("fallocate of a file past the largest offset", sc(NR_fallocate, fd, 0, 0x7fffffffffffff00L, 0x1000, 0));
    line("its size stays", fsize(fd));
    sc(NR_close, fd, 0, 0, 0, 0);
    sc(NR_unlinkat, AT_FDCWD, (i64)path, 0, 0, 0);
}

/* ---- write-back (hostfs-test, storage-quit-test) ------------------------------ */

/* A page of c at path; the descriptor, or < 0. */
static i64 page_file(const char *path, int c)
{
    static unsigned char b[PG];
    fill(b, c, PG);
    i64 fd = sc6(NR_openat, AT_FDCWD, (i64)path, O_RDWR | O_CREAT | O_TRUNC, 0644, 0, 0);
    if (fd >= 0)
        sc(NR_pwrite64, fd, (i64)b, PG, 0, 0);
    return fd;
}

/* The first 8 bytes of path, as text ('.' where there is none). */
static void first8(const char *path, char *got)
{
    for (int i = 0; i < 9; i++)
        got[i] = 0;
    i64 fd = sc6(NR_openat, AT_FDCWD, (i64)path, O_RDONLY, 0, 0, 0);
    if (fd >= 0) {
        sc(NR_pread64, fd, (i64)got, 8, 0, 0);
        sc(NR_close, fd, 0, 0, 0, 0);
    }
    for (int i = 0; i < 8; i++)
        if (!got[i])
            got[i] = '.';
}

static int replaced_mode(const char *file, const char *how, const char *sync)
{
    char other[300];
    cat2(other, file, ".new");
    i64 fd = page_file(file, 'a');
    unsigned char *m = (void *)MMAP(0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    sc(NR_close, fd, 0, 0, 0, 0);
    line("replaced: map", (i64)m > 0);
    if ((i64)m < 0)
        return 1;
    if (!scmp(how, "unlink")) {
        line("replaced: unlink", sc(NR_unlinkat, AT_FDCWD, (i64)file, 0, 0, 0));
        sc(NR_close, page_file(file, 'n'), 0, 0, 0, 0);
    } else {
        sc(NR_close, page_file(other, 'n'), 0, 0, 0, 0);
        line("replaced: rename over it", sc6(NR_renameat, AT_FDCWD, (i64)other, AT_FDCWD, (i64)file, 0, 0));
    }
    for (int i = 0; i < 8; i++)
        m[i] = (unsigned char)"CORRUPT!"[i];
    if (!scmp(sync, "msync"))
        line("replaced: msync of the old mapping", sc(NR_msync, (i64)m, PG, MS_SYNC, 0, 0));
    sc(NR_munmap, (i64)m, PG, 0, 0, 0);
    msleep(1500);   /* (the write-back after munmap, on the loader's flusher) */
    char got[9];
    first8(file, got);
    out("replaced: the file at the name starts with ");
    out(got);
    out("\n");
    return 0;
}

static int aba_mode(const char *file)
{
    i64 fd = page_file(file, '0');
    unsigned char *m = (void *)MMAP(0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    line("aba: map", (i64)m > 0);
    if ((i64)m < 0)
        return 1;
    sc(NR_pwrite64, fd, (i64)"1", 1, 0, 0);
    line("aba: the mapping sees the write", m[0] == '1');
    m[0] = '0';   /* back to what the file had when it was mapped */
    line("aba: msync", sc(NR_msync, (i64)m, PG, MS_SYNC, 0, 0));
    sc(NR_munmap, (i64)m, PG, 0, 0, 0);
    sc(NR_close, fd, 0, 0, 0, 0);
    out("aba: done\n");
    return 0;
}

static int window_mode(const char *file, i64 mb)
{
    i64 fd = sc6(NR_openat, AT_FDCWD, (i64)file, O_RDWR | O_CREAT | O_TRUNC, 0644, 0, 0);
    sc(NR_ftruncate, fd, mb << 20, 0, 0, 0);
    i64 c0 = meminfo_kb("Cached:");
    char *m = (char *)MMAP(0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (mb << 20) / 2);
    line("window: map a page in the middle", (i64)m > 0);
    if ((i64)m < 0)
        return 1;
    line("window: Cached kB grew by", meminfo_kb("Cached:") - c0);
    m[7] = 'w';
    line("window: msync", sc(NR_msync, (i64)m, PG, MS_SYNC, 0, 0));
    sc(NR_munmap, (i64)m, PG, 0, 0, 0);
    char c = 0;
    sc(NR_pread64, fd, (i64)&c, 1, (mb << 20) / 2 + 7, 0);
    line("window: the store is the file's", c == 'w');
    sc(NR_close, fd, 0, 0, 0, 0);
    return 0;
}

/* (Mapped while empty, then grown: nothing to read in, so the time goes in
 * msync's write-back; with "munmap", the mapping goes instead, and the
 * program ends at once: the write-back is the loader's, after it.) */
static int dirty_mode(const char *file, i64 mb, const char *then)
{
    i64 fd = sc6(NR_openat, AT_FDCWD, (i64)file, O_RDWR | O_CREAT | O_TRUNC, 0644, 0, 0);
    char *m = (char *)MMAP(0, mb << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if ((i64)m < 0) {
        out("dirty: cannot map\n");
        return 3;
    }
    sc(NR_ftruncate, fd, mb << 20, 0, 0, 0);
    for (i64 i = 0; i < mb << 20; i += PG)
        m[i] = 'd';
    if (!scmp(then, "munmap")) {
        line("dirty: munmap", sc(NR_munmap, (i64)m, mb << 20, 0, 0, 0));
        return 0;
    }
    out("dirty: msync starts\n");
    line("dirty: msync", sc(NR_msync, (i64)m, mb << 20, MS_SYNC, 0, 0));
    return 0;
}

/* shmtest bigmap FILE: all of FILE mapped MAP_SHARED (its pages read in
 * then); prints "bigmap: mmap starts" first (storage-quit-test). */
static int bigmap_mode(const char *file)
{
    i64 fd = sc6(NR_openat, AT_FDCWD, (i64)file, O_RDWR, 0, 0, 0);
    i64 size = fsize(fd);
    out("bigmap: mmap starts\n");
    i64 m = MMAP(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    line("bigmap: mmap", m > 0 ? 1 : m);
    return 0;
}

/* A read-only window of a big file mapped MAP_SHARED: what the page caches
 * grew by, and whether the mapping shows the file. */
static int rwindow_mode(const char *file)
{
    static unsigned char b[PG];
    i64 fd = sc6(NR_openat, AT_FDCWD, (i64)file, O_RDONLY, 0, 0, 0);
    i64 size = fsize(fd), off = (size / 2) & ~(i64)(PG - 1);
    i64 c0 = meminfo_kb("Cached:");
    unsigned char *m = (void *)MMAP(0, PG, PROT_READ, MAP_SHARED, fd, off);
    line("rwindow: map a page in the middle", (i64)m > 0);
    if ((i64)m < 0)
        return 1;
    line("rwindow: Cached kB grew by", meminfo_kb("Cached:") - c0);
    sc(NR_pread64, fd, (i64)b, PG, off, 0);
    int same = 1;
    for (int i = 0; i < PG; i++)
        same &= b[i] == m[i];
    line("rwindow: the mapping shows the file", same);
    sc(NR_munmap, (i64)m, PG, 0, 0, 0);
    sc(NR_close, fd, 0, 0, 0, 0);
    return 0;
}

static int store_mode(const char *file, i64 off, const char *text, const char *mode)
{
    i64 fd = sc6(NR_openat, AT_FDCWD, (i64)file, O_RDWR | O_CREAT, 0644, 0, 0);
    if (fd < 0) {
        out("store: cannot open\n");
        return 2;
    }
    i64 len = (i64)slen(text), end = off + len;
    if (fsize(fd) < end)
        sc(NR_ftruncate, fd, end, 0, 0, 0);
    i64 maplen = (end + PG - 1) & ~(i64)(PG - 1);
    char *p = (char *)MMAP(0, maplen, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if ((i64)p < 0) {
        out("store: cannot map\n");
        return 3;
    }
    for (i64 i = 0; i < len; i++)
        p[off + i] = text[i];
    int sync = !scmp(mode, "msync") || !scmp(mode, "msync-hold");
    if (sync && sc(NR_msync, (i64)p, maplen, MS_SYNC, 0, 0)) {
        out("store: msync failed\n");
        return 4;
    }
    if (!scmp(mode, "hold") || !scmp(mode, "msync-hold")) {
        out(sync ? "synced\n" : "stored\n");
        for (;;)
            msleep(1000);
    }
    sc(NR_munmap, (i64)p, maplen, 0, 0, 0);
    sc(NR_close, fd, 0, 0, 0, 0);
    out(sync ? "synced\n" : "stored\n");
    return 0;
}

static int coherent_mode(const char *file)
{
    i64 fd = sc6(NR_openat, AT_FDCWD, (i64)file, O_RDWR | O_CREAT, 0644, 0, 0);
    i64 fd2 = sc6(NR_openat, AT_FDCWD, (i64)file, O_RDWR, 0, 0, 0);
    sc(NR_ftruncate, fd, 2 * PG, 0, 0, 0);
    char *p = (char *)MMAP(0, 2 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    line("coherent: map", (i64)p > 0);
    if ((i64)p < 0)
        return 1;
    p[100] = 'M';
    char c = 0;
    sc(NR_pread64, fd2, (i64)&c, 1, 100, 0);
    line("coherent: another fd's read sees a store through the mapping", c == 'M');
    sc(NR_pwrite64, fd2, (i64)"W", 1, PG + 5, 0);
    line("coherent: the mapping sees a write through another fd", p[PG + 5] == 'W');
    sc(NR_munmap, (i64)p, 2 * PG, 0, 0, 0);
    sc(NR_close, fd2, 0, 0, 0, 0);
    sc(NR_close, fd, 0, 0, 0, 0);
    out("coherent: done\n");
    return 0;
}

static int cache_mode(int n, char **files)
{
    static unsigned char rb[65536];
    u64 sums[8];
    if (n > 8)
        n = 8;
    for (int i = 0; i < n; i++) {
        i64 fd = sc6(NR_openat, AT_FDCWD, (i64)files[i], O_RDONLY, 0, 0, 0);
        i64 size = fd < 0 ? -1 : fsize(fd);
        unsigned char *p = (void *)(size > 0 ? MMAP(0, size, PROT_READ, MAP_SHARED, fd, 0) : -1);
        if ((i64)p < 0) {
            out("cache: cannot map\n");
            return 2;
        }
        u64 h = 0;
        for (i64 k = 0; k < size; k++)
            h = h * 31 + p[k];
        sums[i] = h;
        sc(NR_munmap, (i64)p, size, 0, 0, 0);
        sc(NR_close, fd, 0, 0, 0, 0);
        char name[40] = "cache: pages of file ";
        fmtnum(name + slen(name), i + 1);
        line(name, (size + PG - 1) / PG);
    }
    msleep(1500);   /* (the loader's flusher trims the caches nothing maps) */
    line("cache: Cached kB", meminfo_kb("Cached:"));
    int same = 1;
    for (int i = 0; i < n; i++) {
        i64 fd = sc6(NR_openat, AT_FDCWD, (i64)files[i], O_RDONLY, 0, 0, 0);
        u64 h = 0;
        for (;;) {
            i64 r = sc(NR_read, fd, (i64)rb, sizeof(rb), 0, 0);
            if (r <= 0)
                break;
            for (i64 k = 0; k < r; k++)
                h = h * 31 + rb[k];
        }
        sc(NR_close, fd, 0, 0, 0, 0);
        same &= h == sums[i];
    }
    line("cache: read() gives what the mappings showed", same);
    return 0;
}

static void check_peer(const char *self)
{
    /* Another process gets the memfd through SCM_RIGHTS on a socketpair,
     * maps it and answers through it (glycin's way). Under the loader the
     * child calls execve first: a fork child runs in its parent's memory,
     * with the parent held, until it does. */
    i64 fd = sc(NR_memfd_create, (i64)"peer", 0, 0, 0, 0);
    sc(NR_ftruncate, fd, PG, 0, 0, 0);
    struct page0 *p = (void *)MMAP(0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int sv[2];
    sc(NR_socketpair, 1 /*AF_UNIX*/, 1 /*SOCK_STREAM*/, 0, (i64)sv, 0);
    i64 pid = sc(NR_clone, SIGCHLD, 0, 0, 0, 0);
    if (pid == 0) {
        sc(NR_close, sv[0], 0, 0, 0, 0);
        if (under_loader()) {
            char num[24];
            fmtnum(num, sv[1]);
            const char *argv[] = {"shmtest", "peer", num, 0};
            const char *envp[] = {0};
            sc(NR_execve, (i64)self, (i64)argv, (i64)envp, 0, 0);
            sc(NR_exit_group, 5, 0, 0, 0, 0);
        }
        sc(NR_exit_group, peer(sv[1]), 0, 0, 0, 0);
    }
    sc(NR_close, sv[1], 0, 0, 0, 0);
    char one = 'x';
    struct cmsg1 cm = {20, 1 /*SOL_SOCKET*/, 1 /*SCM_RIGHTS*/, (int)fd, 0};
    struct iov1 iov = {&one, 1};
    struct msghdr1 msg = {0, 0, 0, &iov, 1, &cm, sizeof(cm), 0, 0};
    line("SCM_RIGHTS sendmsg", sc(NR_sendmsg, sv[0], (i64)&msg, 0, 0, 0));
    /* Wait (futex in the shared page) for the peer, at most 20 s. */
    struct {
        i64 s, ns;
    } ts = {1, 0};
    for (int i = 0; i < 20 && !__atomic_load_n(&p->ready, __ATOMIC_SEQ_CST); i++)
        sc(NR_futex, (i64)&p->ready, FUTEX_WAIT, 0, (i64)&ts, 0);
    line("peer process wrote through its mapping", p->value == 0x5eed);
    line("peer mapped it at our address (Linux 0; loader 1)", p->peer_addr == (u64)p);
    int st = 0;
    sc(NR_wait4, pid, (i64)&st, 0, 0, 0);
    line("peer status", st);
}

/* A memfd run as a program, as fexecve does when execveat is missing (and
 * systemd's, runc's): execve of /proc/self/fd/N, the magic link to the
 * memfd itself. Plain qemu-aarch64 cannot execve an aarch64 program here
 * (no binfmt_misc): the child only says so, and the line is the loader's
 * alone. */
static void check_exec_memfd(const char *self)
{
    i64 src = sc6(NR_openat, AT_FDCWD, (i64)self, O_RDONLY, 0, 0, 0);
    i64 fd = sc(NR_memfd_create, (i64)"exe", 0, 0, 0, 0);
    i64 total = 0;
    for (i64 r; src >= 0 && (r = sc(NR_read, src, (i64)g_buf, sizeof(g_buf), 0, 0)) > 0; total += r)
        sc(NR_write, fd, (i64)g_buf, r, 0, 0);
    sc(NR_close, src, 0, 0, 0, 0);
    char path[40] = "/proc/self/fd/";
    fmtnum(path + 14, fd);
    i64 pid = sc(NR_clone, SIGCHLD, 0, 0, 0, 0);
    if (pid == 0) {
        /* (On the stack, so that no pointer needs a relocation: nothing
         * relocates this program.) */
        char a0[] = "shmtest", a1[] = "exitcode";
        const char *argv[] = {a0, a1, 0};
        const char *envp[] = {0};
        if (under_loader())
            sc(NR_execve, (i64)path, (i64)argv, (i64)envp, 0, 0);
        sc(NR_exit_group, 99, 0, 0, 0, 0);
    }
    int st = 0;
    sc(NR_wait4, pid, (i64)&st, 0, 0, 0);
    line("exec of a memfd through /proc/self/fd (loader only)", total > 0 && st == 7 << 8);
    sc(NR_close, fd, 0, 0, 0, 0);
}

int main_(i64 *sp)
{
    i64 argc = sp[0];
    char **argv = (char **)(sp + 1);
    if (argc >= 3 && !scmp(argv[1], "peer")) {
        i64 fd = 0;
        for (char *q = argv[2]; *q; q++)
            fd = fd * 10 + (*q - '0');
        return peer(fd);
    }
    if (argc >= 6 && !scmp(argv[1], "store"))
        return store_mode(argv[2], num(argv[3]), argv[4], argv[5]);
    if (argc >= 3 && !scmp(argv[1], "coherent"))
        return coherent_mode(argv[2]);
    if (argc >= 5 && !scmp(argv[1], "replaced"))
        return replaced_mode(argv[2], argv[3], argv[4]);
    if (argc >= 3 && !scmp(argv[1], "aba"))
        return aba_mode(argv[2]);
    if (argc >= 4 && !scmp(argv[1], "window"))
        return window_mode(argv[2], num(argv[3]));
    if (argc >= 4 && !scmp(argv[1], "dirty"))
        return dirty_mode(argv[2], num(argv[3]), argc >= 5 ? argv[4] : "msync");
    if (argc >= 3 && !scmp(argv[1], "bigmap"))
        return bigmap_mode(argv[2]);
    if (argc >= 3 && !scmp(argv[1], "rwindow"))
        return rwindow_mode(argv[2]);
    if (argc >= 3 && !scmp(argv[1], "cache"))
        return cache_mode((int)argc - 2, argv + 2);
    if (argc >= 2 && !scmp(argv[1], "exitcode"))
        return 7;   /* (check_exec_memfd's program) */
    tags_init();
    line("under the loader", under_loader());
    check_memfd();
    check_fork();
    check_fork_dup();
    check_fixed();
    check_sysv();
    check_posix();
    check_file();
    check_more();
    check_unlinked();
    check_sysv_more();
    check_ns();
    check_grow();
    check_edges();
    check_peer(argc >= 2 ? argv[1] : "/mnt/sd/shmtest");
    check_exec_memfd(argc >= 2 ? argv[1] : "/mnt/sd/shmtest");
    line("Shmem in /proc/meminfo", shmem_kb() >= 0);
    out("shmtest: done\n");
    return 0;
}

__asm__(".text\n"
        ".global _start\n"
        "_start:\n"
        "    mov x0, sp\n"
        "    bl main_\n"
        "    mov x8, #94\n"
        "    svc #0\n");
