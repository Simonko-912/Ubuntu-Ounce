/* SPDX-License-Identifier: MIT
 *
 * The probe's tests on the PC, under qemu-aarch64, with backend_host.c.
 *
 *   probe-host <dir>   (dir holds payload.so, libz.so.1,
 *                       ld-linux-aarch64.so.1 and libc.so.6)
 */
#define _GNU_SOURCE
#include "../source/ptests.h"
#include "backend.h"
#include "ao_ctx.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern uint64_t ao_host_ctx_table[];

static const char *g_dir;

void pt_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

void pt_progress(const char *step) { (void)step; }

int pt_query(uintptr_t addr, char *out, size_t n)
{
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512];
    snprintf(out, n, "unmapped");
    while (f && fgets(line, sizeof(line), f)) {
        unsigned long lo, hi;
        char perm[8];
        if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perm) == 3 && addr >= lo && addr < hi) {
            snprintf(out, n, "perm %.3s", perm);
            break;
        }
    }
    if (f)
        fclose(f);
    return 0;
}

int pt_set_perm(uintptr_t addr, size_t size, int perm)
{
    int p = perm == 0 ? PROT_NONE : perm == 1 ? PROT_READ : PROT_READ | PROT_WRITE;
    return mprotect((void *)addr, size, p) ? 0xd801 : 0;
}

int pt_read_file(const char *name, uint8_t **data, size_t *size)
{
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", g_dir, name);
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    *data = malloc(n);
    *size = fread(*data, 1, n, f);
    fclose(f);
    return *size == (size_t)n ? 0 : -1;
}

static void *test_thread(void *arg)
{
    int *failures = arg;
    ao_thread *t = calloc(1, sizeof(*t));
    size_t hs = 256 << 10;
    t->host_stack = malloc(hs);
    t->host_sp = ((uint64_t)(uintptr_t)t->host_stack + hs) & ~15ULL;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(t->host_tp));
    t->tid = gettid();
    ao_host_ctx_table[t->tid & (AO_HOST_CTX_SLOTS - 1)] = (uint64_t)(uintptr_t)t;
    pt_thread_init(t);

    static const struct {
        const char *name;
        int (*fn)(void);
    } tests[] = {
        {"1 synthetic: code and data side by side in the image region", pt_test_synthetic},
        {"2 region: permissions on the data", pt_test_region_perm},
        {"3 payload: a linked library and its patched instructions", pt_test_payload},
        {"4 zlib: Ubuntu's libz.so.1, natively", pt_test_zlib},
        {"5 glibc: Ubuntu's ld.so and libc.so.6 mapped", pt_test_glibc_map},
        {"6 scale: 256 images", pt_test_scale},
    };
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        pt_log("== %s", tests[i].name);
        if (tests[i].fn())
            (*failures)++;
    }
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <dir with payload.so libz.so.1 ld-linux-aarch64.so.1 libc.so.6>\n", argv[0]);
        return 2;
    }
    g_dir = argv[1];
    if (be_init(256 << 20)) {
        fprintf(stderr, "backend init failed\n");
        return 1;
    }
    uintptr_t lo, hi;
    be_region_bounds(&lo, &hi);
    pt_log("ubuntu-ounce probe on the %s backend; image region %#lx-%#lx", be_name(), (unsigned long)lo,
           (unsigned long)hi);
    int failures = 0;
    pthread_t th;
    pthread_create(&th, NULL, test_thread, &failures);
    pthread_join(th, NULL);
    pt_log("== %s: %d test(s) failed", failures ? "FAILED" : "all passed", failures);
    return failures ? 1 : 0;
}
