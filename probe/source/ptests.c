/* SPDX-License-Identifier: MIT
 *
 * arch-ounce-probe's tests, the same on the console and on the PC.
 *
 * What they establish, in order of risk:
 *  1 synthetic  - code mapped by RO's MapJitCode and data mapped by
 *                 svcMapMemory sit next to each other in the stack region,
 *                 and code reaches the data with adrp (the technique the
 *                 whole loader rests on);
 *  2 region     - which permissions svcSetMemoryPermission accepts there;
 *  3 payload    - a real linker's layout: relocations, .data, .bss, and the
 *                 patched instructions: cntvct, svc through a stub with every
 *                 register kept, brk through a trap stub;
 *  4 zlib       - Arch Linux ARM's own libz.so.1 runs: crc32, adler32,
 *                 compress2 and uncompress;
 *  5 glibc      - Arch's ld.so and libc.so.6 map, with their 471 svc stubs;
 *  6 scale      - 256 images mapped and unmapped, and how long it takes.
 */
#include "ptests.h"
#include "backend.h"
#include "image.h"
#include "minireloc.h"
#include "ao_ctx.h"

#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PASS(...) pt_log("  [PASS] " __VA_ARGS__)
#define FAILED(...) (pt_log("  [FAIL] " __VA_ARGS__), 1)

typedef struct pt_state {
    jmp_buf jb;
    int trapped;
    uint64_t trap_pc;
    unsigned calls;
} pt_state;

static ao_thread *g_t;
static pt_state g_st;

void pt_thread_init(ao_thread *t)
{
    g_t = t;
    t->user = &g_st;
}

/* The "kernel" of the probe: getpid answers 4242, call 999 answers
 * 0x5a5a5a5a, a trap goes back to the test that ran it. */
void ao_dispatch(ao_thread *t)
{
    pt_state *st = t->user;
    st->calls++;
    if (t->regs.pc & 1) {
        st->trap_pc = t->regs.pc & ~1ULL;
        st->trapped = 1;
        longjmp(st->jb, 1);
    }
    uint64_t nr = t->regs.x[8];
    t->regs.x[0] = nr == 172 ? 4242 : nr == 999 ? 0x5a5a5a5a : (uint64_t)-38;
    t->resume_kind = AO_RESUME_STUB;
    t->resume_stub = t->stub_ret;
}

/* The counter that EL0 may read: CNTPCT_EL0 on the console, CNTVCT_EL0 on
 * Linux (the PC build). */
static uint64_t cntpct(void)
{
    uint64_t v;
#ifdef AO_HOST
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
#else
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
#endif
    return v;
}

/* ---- 1 ---------------------------------------------------------------- */

static int synthetic_once(int data_first)
{
    const size_t pg = AO_PAGE;
    uint8_t *span = be_span_reserve(2 * pg, pg);
    if (!span)
        return FAILED("no span in the region");
    uint32_t *text = be_pages_alloc(pg);
    uint64_t *data = be_pages_alloc(pg);
    if (!text || !data)
        return FAILED("arena");
    /* adrp x1, <next page>; ldr x0, [x1]; add x0, x0, #1; str x0, [x1]; ret */
    text[0] = 0xb0000001;
    text[1] = 0xf9400020;
    text[2] = 0x91000400;
    text[3] = 0xf9000020;
    text[4] = 0xd65f03c0;
    data[0] = 41;
    be_clean_dcache(text, pg);
    int rc_code, rc_data;
    pt_progress(data_first ? "1 synthetic: map data then code" : "1 synthetic: map code then data");
    if (data_first) {
        rc_data = be_map_data(span + pg, data, pg);
        rc_code = be_map_code(span, text, pg);
    } else {
        rc_code = be_map_code(span, text, pg);
        rc_data = be_map_data(span + pg, data, pg);
    }
    char q1[96] = "", q2[96] = "";
    pt_query((uintptr_t)span, q1, sizeof(q1));
    pt_query((uintptr_t)span + pg, q2, sizeof(q2));
    pt_log("  code at %p: rc %#x, %s", (void *)span, (unsigned)rc_code, q1);
    pt_log("  data at %p: rc %#x, %s", (void *)(span + pg), (unsigned)rc_data, q2);
    int bad = 0;
    if (rc_code || rc_data) {
        bad = FAILED("mapping refused (code %#x, data %#x)", (unsigned)rc_code, (unsigned)rc_data);
    } else if (!strstr(q1, "perm r-x") || !strstr(q2, "perm rw-")) {
        bad = FAILED("unexpected permissions; not calling the code");
    } else {
        be_sync_icache(span, pg);
        uint64_t (*fn)(void) = (uint64_t (*)(void))span;
        pt_progress("1 synthetic: calling the mapped code");
        uint64_t r1 = fn();
        uint64_t seen = *(volatile uint64_t *)(span + pg);
        *(volatile uint64_t *)(span + pg) = 100;
        uint64_t r2 = fn();
        if (r1 == 42 && seen == 42 && r2 == 101)
            PASS("code reached its data through adrp: %llu, %llu (%s first)", (unsigned long long)r1,
                 (unsigned long long)r2, data_first ? "data" : "code");
        else
            bad = FAILED("got %llu / %llu / %llu, wanted 42 / 42 / 101", (unsigned long long)r1,
                         (unsigned long long)seen, (unsigned long long)r2);
    }
    if (!rc_data && be_unmap_data(span + pg, data, pg))
        bad = FAILED("data unmap");
    if (!rc_code && be_unmap_code(span, text, pg))
        bad = FAILED("code unmap");
    if (!rc_data && data[0] != 101 && !bad)
        bad = FAILED("the data pages did not keep what the code wrote (%llu)", (unsigned long long)data[0]);
    be_pages_free(text, pg);
    be_pages_free(data, pg);
    be_span_release(span, 2 * pg);
    return bad;
}

int pt_test_synthetic(void)
{
    int bad = synthetic_once(0);
    if (!bad)
        bad = synthetic_once(1);
    return bad;
}

/* ---- 2 ---------------------------------------------------------------- */

int pt_test_region_perm(void)
{
    const size_t pg = AO_PAGE;
    uint8_t *span = be_span_reserve(2 * pg, pg);
    uint8_t *src = be_pages_alloc(2 * pg);
    if (!span || !src)
        return FAILED("no span or arena");
    int rc = be_map_data(span, src, 2 * pg);
    if (rc)
        return FAILED("map %#x", (unsigned)rc);
    char q[96];
    int r_ro = pt_set_perm((uintptr_t)span, pg, 1);
    pt_query((uintptr_t)span, q, sizeof(q));
    pt_log("  stack-region data made R:    rc %#x (%s)", (unsigned)r_ro, q);
    int r_none = pt_set_perm((uintptr_t)span + pg, pg, 0);
    pt_query((uintptr_t)span + pg, q, sizeof(q));
    pt_log("  stack-region data made none: rc %#x (%s)", (unsigned)r_none, q);
    if (!r_ro)
        pt_set_perm((uintptr_t)span, pg, 3);
    if (!r_none)
        pt_set_perm((uintptr_t)span + pg, pg, 3);
    be_unmap_data(span, src, 2 * pg);
    be_pages_free(src, 2 * pg);
    be_span_release(span, 2 * pg);
    pt_log("  (informational: RELRO and guard pages are kept RW when the kernel refuses)");
    return 0;
}

/* ---- 3 ---------------------------------------------------------------- */

typedef struct {
    ao_image img;
    uint8_t *file;
    size_t size;
    void *span;
    size_t span_size;
} loaded;

static int load(loaded *l, const char *name, ao_resolver res, int relocate)
{
    char err[160];
    ao_layout lay;
    memset(l, 0, sizeof(*l));
    if (pt_read_file(name, &l->file, &l->size))
        return FAILED("cannot read %s", name);
    if (ao_image_layout(l->file, l->size, &lay, err, sizeof(err)))
        return FAILED("%s: %s", name, err);
    l->span_size = lay.vhi - lay.vlo;
    l->span = be_span_reserve(l->span_size, lay.align);
    if (!l->span)
        return FAILED("%s: no room for %zu KiB in the region", name, l->span_size >> 10);
    uint64_t t0 = be_monotonic_ns();
    if (ao_image_map(&l->img, l->file, l->size, (uintptr_t)l->span - lay.vlo, NULL, name, err, sizeof(err))) {
        be_span_release(l->span, l->span_size);
        return FAILED("%s: %s", name, err);
    }
    uint64_t t1 = be_monotonic_ns();
    pt_log("  %s: %zu KiB at %#lx, %d runs, %u svc + %u trap stubs, %u cntvct, mapped in %llu us", name,
           l->span_size >> 10, (unsigned long)l->img.base, l->img.nchunks, l->img.n_svc, l->img.n_trap,
           l->img.n_cntvct, (unsigned long long)((t1 - t0) / 1000));
    if (relocate && ao_minireloc(&l->img, res, NULL, err, sizeof(err)))
        return FAILED("%s: relocation: %s", name, err);
    return 0;
}

static void unload(loaded *l)
{
    ao_image_unmap(&l->img);
    if (l->span)
        be_span_release(l->span, l->span_size);
    free(l->file);
    memset(l, 0, sizeof(*l));
}

static uint64_t PAT(int n) { return 0x5a00000000000000ULL | ((uint64_t)n << 8) | (uint64_t)n; }

int pt_test_payload(void)
{
    loaded l;
    if (load(&l, "payload.so", NULL, 1))
        return 1;
    int bad = 0;
#define SYM(type, name) ((type)ao_minisym(&l.img, l.file, l.size, name))
    long (*counter)(void) = SYM(long (*)(void), "pl_counter");
    const char *(*message)(void) = SYM(const char *(*)(void), "pl_message");
    long (*tables)(void) = SYM(long (*)(void), "pl_tables");
    uint64_t (*cntvct)(void) = SYM(uint64_t (*)(void), "pl_cntvct");
    long (*getpid_)(void) = SYM(long (*)(void), "pl_getpid");
    void (*regtest)(uint64_t, uint64_t *) = SYM(void (*)(uint64_t, uint64_t *), "pl_regtest");
    void (*brk_)(void) = SYM(void (*)(void), "pl_brk");
    if (!counter || !message || !tables || !cntvct || !getpid_ || !regtest || !brk_) {
        unload(&l);
        return FAILED("payload symbols missing");
    }

    pt_progress("3 payload: data");
    long c1 = counter(), c2 = counter();
    const char *m = message();
    long t1 = tables(), t2 = tables();
    if (c1 == 1 && c2 == 2 && m && strcmp(m, "payload data reached through adrp") == 0 && t1 == 1012 &&
        t2 == 1000 + 7 + 7 + 5)
        PASS(".data, .bss, a relocated pointer and a counter work");
    else
        bad = FAILED("counter %ld %ld, message %s, tables %ld %ld", c1, c2, m ? m : "(null)", t1, t2);

    pt_progress("3 payload: cntvct (patched to cntpct)");
    uint64_t a = cntpct(), v = cntvct(), b = cntpct();
    if (a <= v && v <= b)
        PASS("mrs cntvct_el0 ran as cntpct_el0: %llu within [%llu, %llu]", (unsigned long long)v,
             (unsigned long long)a, (unsigned long long)b);
    else
        bad = FAILED("counter %llu outside [%llu, %llu]", (unsigned long long)v, (unsigned long long)a,
                     (unsigned long long)b);

    pt_progress("3 payload: svc stub");
    unsigned calls0 = g_st.calls;
    long pid = getpid_();
    if (pid == 4242 && g_st.calls == calls0 + 1)
        PASS("svc #0 went through its stub to the dispatcher and back (%ld)", pid);
    else
        bad = FAILED("getpid gave %ld, %u calls", pid, g_st.calls - calls0);

    pt_progress("3 payload: svc keeps registers");
    static uint64_t out[96];
    memset(out, 0, sizeof(out));
    regtest(999, out);
    int wrong = 0;
    for (int n = 1; n <= 30; n++) {
        uint64_t want = n == 8 ? 999 : PAT(n);
        if (out[n] != want) {
            if (wrong++ < 4)
                pt_log("    x%d = %#llx, wanted %#llx", n, (unsigned long long)out[n], (unsigned long long)want);
        }
    }
    if (out[0] != 0x5a5a5a5a && wrong++ < 4)
        pt_log("    x0 = %#llx", (unsigned long long)out[0]);
    if ((out[31] & 0xf0000000) != 0xa0000000 && wrong++ < 4)
        pt_log("    nzcv = %#llx", (unsigned long long)out[31]);
    for (int n = 0; n < 32; n++) {
        if (out[32 + 2 * n] != PAT(n + 64) || out[33 + 2 * n] != PAT(n + 128)) {
            if (wrong++ < 4)
                pt_log("    q%d = %#llx:%#llx", n, (unsigned long long)out[33 + 2 * n],
                       (unsigned long long)out[32 + 2 * n]);
        }
    }
    if (!wrong)
        PASS("all of x1-x30, nzcv and q0-q31 kept across the system call; x0 = result");
    else
        bad = FAILED("%d registers changed", wrong);

    pt_progress("3 payload: brk trap stub");
    g_st.trapped = 0;
    if (!setjmp(g_st.jb)) {
        brk_();
        bad = FAILED("brk returned");
    } else if (g_st.trap_pc == (uint64_t)(uintptr_t)brk_) {
        PASS("brk reached the trap stub at %#llx; the probe took control back", (unsigned long long)g_st.trap_pc);
    } else {
        bad = FAILED("trap at %#llx, wanted %p", (unsigned long long)g_st.trap_pc, (void *)brk_);
    }
    unload(&l);
    return bad;
}

/* ---- 4 ---------------------------------------------------------------- */

static uint64_t g_canary = 0x2f8a3c1d00e5b7a9ULL;
static long unresolved(void) { return -1; }

static uint64_t zlib_resolve(const char *name, void *ctx)
{
    (void)ctx;
    static const struct {
        const char *name;
        void *fn;
    } map[] = {
        {"malloc", (void *)malloc}, {"free", (void *)free},     {"memcpy", (void *)memcpy},
        {"memmove", (void *)memmove}, {"memset", (void *)memset}, {"memchr", (void *)memchr},
        {"strlen", (void *)strlen},  {"__stack_chk_guard", &g_canary},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (!strcmp(name, map[i].name))
            return (uint64_t)(uintptr_t)map[i].fn;
    /* gz* file functions and the rest: never called by these tests. */
    return (uint64_t)(uintptr_t)unresolved;
}

int pt_test_zlib(void)
{
    loaded l;
    if (load(&l, "libz.so.1", zlib_resolve, 1))
        return 1;
    int bad = 0;
    const char *(*zver)(void) = SYM(const char *(*)(void), "zlibVersion");
    unsigned long (*crc32_)(unsigned long, const unsigned char *, unsigned) =
        SYM(unsigned long (*)(unsigned long, const unsigned char *, unsigned), "crc32");
    unsigned long (*adler32_)(unsigned long, const unsigned char *, unsigned) =
        SYM(unsigned long (*)(unsigned long, const unsigned char *, unsigned), "adler32");
    int (*compress2_)(unsigned char *, unsigned long *, const unsigned char *, unsigned long, int) =
        SYM(int (*)(unsigned char *, unsigned long *, const unsigned char *, unsigned long, int), "compress2");
    int (*uncompress_)(unsigned char *, unsigned long *, const unsigned char *, unsigned long) =
        SYM(int (*)(unsigned char *, unsigned long *, const unsigned char *, unsigned long), "uncompress");
    if (!zver || !crc32_ || !adler32_ || !compress2_ || !uncompress_) {
        unload(&l);
        return FAILED("zlib symbols missing");
    }
    pt_progress("4 zlib: crc32 and adler32");
    unsigned long c = crc32_(0, (const unsigned char *)"123456789", 9);
    unsigned long ad = adler32_(1, (const unsigned char *)"Wikipedia", 9);
    pt_log("  zlibVersion() = \"%s\"", zver());
    if (c == 0xcbf43926UL && ad == 0x11e60398UL)
        PASS("crc32 = %#lx, adler32 = %#lx (Arch's code, native)", c, ad);
    else
        bad = FAILED("crc32 %#lx (want 0xcbf43926), adler32 %#lx (want 0x11e60398)", c, ad);

    pt_progress("4 zlib: compress2 and uncompress");
    enum { N = 256 * 1024 };
    unsigned char *src = malloc(N), *z = malloc(N + N / 8 + 64), *back = malloc(N);
    uint32_t x = 12345;
    for (int i = 0; i < N; i++) {
        x = x * 1103515245u + 12345u;
        src[i] = (i % 1024 < 600) ? (unsigned char)"arch on switch 2 "[i % 17] : (unsigned char)(x >> 24);
    }
    unsigned long zl = N + N / 8 + 64, bl = N;
    uint64_t t0 = be_monotonic_ns();
    int r1 = compress2_(z, &zl, src, N, 6);
    uint64_t t1 = be_monotonic_ns();
    int r2 = uncompress_(back, &bl, z, zl);
    uint64_t t2 = be_monotonic_ns();
    if (r1 == 0 && r2 == 0 && bl == N && !memcmp(src, back, N))
        PASS("256 KiB compressed to %lu bytes in %llu us and back in %llu us", zl,
             (unsigned long long)((t1 - t0) / 1000), (unsigned long long)((t2 - t1) / 1000));
    else
        bad = FAILED("compress2 %d, uncompress %d, %lu bytes back", r1, r2, bl);
    free(src);
    free(z);
    free(back);
    unload(&l);
    return bad;
}

/* ---- 5 ---------------------------------------------------------------- */

int pt_test_glibc_map(void)
{
    loaded a, b;
    pt_progress("5 glibc: map ld.so");
    if (load(&a, "ld-linux-aarch64.so.1", NULL, 0))
        return 1;
    pt_progress("5 glibc: map libc.so.6");
    if (load(&b, "libc.so.6", NULL, 0)) {
        unload(&a);
        return 1;
    }
    /* Read one patched word and its stub through the mapping. */
    int bad = 0;
    const ao_site *s = b.img.nsites ? &b.img.sites[0] : NULL;
    if (s) {
        uint32_t w = *(volatile uint32_t *)(uintptr_t)s->addr;
        uint32_t want = ao_enc_b(s->addr, s->stub);
        if (w == want)
            PASS("libc's first svc at +%#llx now branches to its stub at +%#llx",
                 (unsigned long long)(s->addr - b.img.base), (unsigned long long)(s->stub - b.img.base));
        else
            bad = FAILED("patched word %#x, wanted %#x", w, want);
    }
    if (a.img.n_svc && b.img.n_svc && !bad)
        PASS("ld.so (%u svc) and libc (%u svc) mapped with their stubs", a.img.n_svc, b.img.n_svc);
    unload(&b);
    unload(&a);
    return bad;
}

/* ---- 6 ---------------------------------------------------------------- */

int pt_test_scale(void)
{
    enum { N = 256 };
    const size_t pg = AO_PAGE;
    static struct {
        uint8_t *span;
        void *code, *data;
    } m[N];
    int done = 0, bad = 0;
    pt_progress("6 scale");
    uint64_t t0 = be_monotonic_ns();
    for (; done < N; done++) {
        m[done].span = be_span_reserve(2 * pg, pg);
        m[done].code = be_pages_alloc(pg);
        m[done].data = be_pages_alloc(pg);
        if (!m[done].span || !m[done].code || !m[done].data)
            break;
        ((uint32_t *)m[done].code)[0] = 0xd65f03c0; /* ret */
        be_clean_dcache(m[done].code, pg);
        int rc = be_map_code(m[done].span, m[done].code, pg);
        if (rc) {
            pt_log("  image %d: code %#x", done, (unsigned)rc);
            break;
        }
        rc = be_map_data(m[done].span + pg, m[done].data, pg);
        if (rc) {
            pt_log("  image %d: data %#x", done, (unsigned)rc);
            be_unmap_code(m[done].span, m[done].code, pg);
            break;
        }
    }
    uint64_t t1 = be_monotonic_ns();
    for (int i = 0; i < done; i++) {
        be_unmap_data(m[i].span + pg, m[i].data, pg);
        be_unmap_code(m[i].span, m[i].code, pg);
    }
    uint64_t t2 = be_monotonic_ns();
    for (int i = 0; i <= done && i < N; i++) {
        if (m[i].code)
            be_pages_free(m[i].code, pg);
        if (m[i].data)
            be_pages_free(m[i].data, pg);
        if (m[i].span)
            be_span_release(m[i].span, 2 * pg);
    }
    if (done == N)
        PASS("%d code+data pairs mapped in %llu us each, unmapped in %llu us each", N,
             (unsigned long long)((t1 - t0) / 1000 / N), (unsigned long long)((t2 - t1) / 1000 / N));
    else
        bad = FAILED("stopped after %d of %d images", done, N);
    return bad;
}

/* The loader's log (image.c and the backends call it) is the probe's. */
void klog(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    pt_log("%s", line);
}
