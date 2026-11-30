/* SPDX-License-Identifier: MIT
 *
 * Edge cases of the file system calls that Linux programs rely on and the
 * smoke tests do not reach, checked the same way under plain qemu-aarch64
 * (Linux's own answers) and under the loader (tests/fs-edge-test.sh). No
 * libc: raw system calls, so that the answers are the kernel's or the
 * loader's, not a libc's.
 *
 *   fs-edge DIR     makes DIR/fs-edge-link and DIR/fs-edge-file, checks, removes them
 *
 * Prints "fs-edge: all ok" and exits 0, or a line per difference and exits 1.
 *
 * readlinkat with an empty path: systemd reads symlinks through an O_PATH,
 * O_NOFOLLOW descriptor and readlinkat(fd, ""), which the loader answered
 * with ENOENT (so systemd-tmpfiles failed on every L line).
 */
typedef unsigned long u64;
typedef long i64;

#define NR_unlinkat 35
#define NR_symlinkat 36
#define NR_openat 56
#define NR_close 57
#define NR_write 64
#define NR_readlinkat 78
#define NR_exit_group 94

#define AT_FDCWD (-100)
#define O_WRONLY 1
#define O_CREAT 0100
#define O_NOFOLLOW 0100000 /* arm64 */
#define O_CLOEXEC 02000000
#define O_PATH 010000000
#define ENOENT 2
#define EINVAL 22

static i64 sc(i64 n, i64 a, i64 b, i64 c, i64 d)
{
    register i64 x8 __asm__("x8") = n;
    register i64 x0 __asm__("x0") = a;
    register i64 x1 __asm__("x1") = b;
    register i64 x2 __asm__("x2") = c;
    register i64 x3 __asm__("x3") = d;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory", "cc");
    return x0;
}

static u64 len(const char *s)
{
    u64 n = 0;
    while (s[n])
        n++;
    return n;
}

static void put(const char *s) { sc(NR_write, 1, (i64)s, (i64)len(s), 0); }

static void put_num(i64 v)
{
    char b[24];
    int i = 23;
    int neg = v < 0;
    u64 u = neg ? (u64)-v : (u64)v;
    b[i] = 0;
    do {
        b[--i] = (char)('0' + u % 10);
        u /= 10;
    } while (u);
    if (neg)
        b[--i] = '-';
    put(b + i);
}

static int same(const char *a, const char *b, u64 n)
{
    for (u64 i = 0; i < n; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

static void join(char *out, const char *dir, const char *name)
{
    u64 d = len(dir), n = len(name);
    for (u64 i = 0; i < d; i++)
        out[i] = dir[i];
    out[d] = '/';
    for (u64 i = 0; i <= n; i++)
        out[d + 1 + i] = name[i];
}

static int failures;

/* What a readlinkat should return: a length and the bytes, or -errno. */
static void expect(const char *what, i64 got, i64 want, const char *buf, const char *text)
{
    int good = got == want && (got <= 0 || same(buf, text, (u64)got));
    if (good)
        return;
    failures++;
    put("FAIL ");
    put(what);
    put(": got ");
    put_num(got);
    put(", wanted ");
    put_num(want);
    put("\n");
}

#define TARGET "fs-edge-target-text"

__attribute__((used)) void cmain(u64 *sp)
{
    i64 argc = (i64)sp[0];
    char **argv = (char **)(sp + 1);
    if (argc < 2) {
        put("usage: fs-edge DIR\n");
        sc(NR_exit_group, 2, 0, 0, 0);
    }
    static char link[512], file[512], buf[256];
    join(link, argv[1], "fs-edge-link");
    join(file, argv[1], "fs-edge-file");
    sc(NR_unlinkat, AT_FDCWD, (i64)link, 0, 0);
    sc(NR_unlinkat, AT_FDCWD, (i64)file, 0, 0);
    if (sc(NR_symlinkat, (i64)TARGET, AT_FDCWD, (i64)link, 0) != 0) {
        put("fs-edge: cannot make the symlink\n");
        sc(NR_exit_group, 2, 0, 0, 0);
    }
    i64 f = sc(NR_openat, AT_FDCWD, (i64)file, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (f < 0) {
        put("fs-edge: cannot make the file\n");
        sc(NR_exit_group, 2, 0, 0, 0);
    }
    sc(NR_close, f, 0, 0, 0);
    i64 tl = (i64)len(TARGET);

    /* The ordinary way. */
    expect("readlinkat(AT_FDCWD, link)", sc(NR_readlinkat, AT_FDCWD, (i64)link, (i64)buf, sizeof(buf)), tl, buf, TARGET);

    /* The link itself, opened with O_PATH and O_NOFOLLOW, and an empty path. */
    i64 lfd = sc(NR_openat, AT_FDCWD, (i64)link, O_PATH | O_NOFOLLOW | O_CLOEXEC, 0);
    expect("openat(link, O_PATH|O_NOFOLLOW) succeeds", lfd >= 0 ? 0 : lfd, 0, buf, "");
    if (lfd >= 0) {
        expect("readlinkat(link fd, \"\")", sc(NR_readlinkat, lfd, (i64)"", (i64)buf, sizeof(buf)), tl, buf, TARGET);
        expect("readlinkat(link fd, \"\", 4 bytes)", sc(NR_readlinkat, lfd, (i64)"", (i64)buf, 4), 4, buf, TARGET);
        expect("readlinkat(link fd, \"\", 0 bytes)", sc(NR_readlinkat, lfd, (i64)"", (i64)buf, 0), -EINVAL, buf, "");
        sc(NR_close, lfd, 0, 0, 0);
    }

    /* Not a symlink: an empty path is ENOENT, a name EINVAL. */
    i64 ffd = sc(NR_openat, AT_FDCWD, (i64)file, O_PATH | O_CLOEXEC, 0);
    if (ffd >= 0) {
        expect("readlinkat(file fd, \"\")", sc(NR_readlinkat, ffd, (i64)"", (i64)buf, sizeof(buf)), -ENOENT, buf, "");
        sc(NR_close, ffd, 0, 0, 0);
    }
    expect("readlinkat(AT_FDCWD, file)", sc(NR_readlinkat, AT_FDCWD, (i64)file, (i64)buf, sizeof(buf)), -EINVAL, buf, "");
    expect("readlinkat(AT_FDCWD, \"\")", sc(NR_readlinkat, AT_FDCWD, (i64)"", (i64)buf, sizeof(buf)), -ENOENT, buf, "");

    sc(NR_unlinkat, AT_FDCWD, (i64)link, 0, 0);
    sc(NR_unlinkat, AT_FDCWD, (i64)file, 0, 0);
    put(failures ? "fs-edge: failed\n" : "fs-edge: all ok\n");
    sc(NR_exit_group, failures ? 1 : 0, 0, 0, 0);
}

__asm__(".text\n"
        ".global _start\n"
        ".type _start, %function\n"
        "_start:\n"
        "    mov x0, sp\n"
        "    and sp, x0, #~15\n"
        "    bl cmain\n"
        "    mov x0, #3\n"
        "    mov x8, #94\n"
        "    svc #0\n"
        ".size _start, . - _start\n");
