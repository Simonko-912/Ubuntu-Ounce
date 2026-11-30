/* SPDX-License-Identifier: MIT
 *
 * The PC backend, for tests under qemu-aarch64. It keeps the console's
 * rules where they matter:
 *   - images live in one 2 GiB region, reserved PROT_NONE;
 *   - code is mapped only onto unmapped pages of that region, RX, from
 *     arena pages that are inaccessible while it is mapped;
 *   - data is the same, RW, and what was written through it is in the
 *     arena pages again after the unmap (the console aliases them);
 *   - nothing in the arena ever becomes executable.
 */
#define _GNU_SOURCE
#include "backend.h"
#include "arena.h"
#include "ao_lock.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <time.h>

#define REGION_SIZE (2ULL << 30)

static uintptr_t g_lo, g_hi;
static uint8_t *g_reserved;   /* per page: reserved by a span */
static uint8_t *g_mapped;     /* per page: 0 free, 1 code, 2 data */
static uintptr_t *g_src;      /* per mapped page: its source page */
static ao_lock_t g_lock;

const char *be_name(void) { return "pc"; }

static void *chunk_alloc(size_t bytes)
{
    void *a = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return a == MAP_FAILED ? NULL : a;
}

static void chunk_free(void *base, size_t bytes) { munmap(base, bytes); }

size_t be_heap_available(void) { return (size_t)4 << 30; }

/* The PC has no GPU to leave memory to: the arena stays as it is. */
void be_share_heap(size_t extra_bytes) { (void)extra_bytes; }
size_t be_loader_reserve(void) { return 0; }

int be_init(size_t arena_bytes)
{
    void *r = mmap(NULL, REGION_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (r == MAP_FAILED)
        return -1;
    g_lo = (uintptr_t)r;
    g_hi = g_lo + REGION_SIZE;
    size_t pages = REGION_SIZE / AO_PAGE;
    g_reserved = calloc(pages, 1);
    g_mapped = calloc(pages, 1);
    g_src = calloc(pages, sizeof(*g_src));
    ao_lock_init(&g_lock);
    if (!g_reserved || !g_mapped || !g_src)
        return -2;
    if (!arena_bytes)
        arena_bytes = be_heap_available();
    return arena_init(arena_bytes, (size_t)256 << 20, chunk_alloc, chunk_free) ? -2 : 0;
}

/* As on the console: whatever is still mapped is a bookkeeping slip (the
 * console's backend unmaps it here and says so). */
void be_shutdown(void)
{
    size_t left = 0;
    for (size_t k = 0; k < REGION_SIZE / AO_PAGE; k++)
        left += g_mapped[k] != 0;
    if (left)
        fprintf(stderr, "memory: %zu page(s) were still mapped at shutdown\n", left);
    arena_shutdown(NULL);
}

void be_region_bounds(uintptr_t *lo, uintptr_t *hi)
{
    *lo = g_lo;
    *hi = g_hi;
}

static size_t pg(uintptr_t a) { return (a - g_lo) / AO_PAGE; }

void *be_span_reserve(size_t size, size_t align)
{
    if (align < AO_PAGE)
        align = AO_PAGE;
    size_t n = (size + AO_PAGE - 1) / AO_PAGE;
    ao_lock(&g_lock);
    /* First fit, from the bottom, with one free page on each side. */
    for (uintptr_t a = (g_lo + AO_PAGE + align - 1) & ~(align - 1); a + (n + 1) * AO_PAGE <= g_hi; a += align) {
        size_t i = pg(a), k;
        if (g_reserved[i - 1])
            continue;
        for (k = 0; k <= n; k++)
            if (g_reserved[i + k] || g_mapped[i + k])
                break;
        if (k <= n)
            continue;
        memset(g_reserved + i, 1, n);
        ao_unlock(&g_lock);
        return (void *)a;
    }
    ao_unlock(&g_lock);
    return NULL;
}

int be_span_reserve_at(void *addr, size_t size)
{
    uintptr_t a = (uintptr_t)addr;
    size_t n = (size + AO_PAGE - 1) / AO_PAGE;
    if ((a & (AO_PAGE - 1)) || a < g_lo || a + n * AO_PAGE > g_hi)
        return -1;
    ao_lock(&g_lock);
    for (size_t k = 0; k < n; k++)
        if (g_reserved[pg(a) + k] || g_mapped[pg(a) + k]) {
            ao_unlock(&g_lock);
            return -1;
        }
    memset(g_reserved + pg(a), 1, n);
    ao_unlock(&g_lock);
    return 0;
}

void be_span_release(void *addr, size_t size)
{
    size_t n = (size + AO_PAGE - 1) / AO_PAGE;
    ao_lock(&g_lock);
    memset(g_reserved + pg((uintptr_t)addr), 0, n);
    ao_unlock(&g_lock);
}

/* The console's kernel refuses to map onto mapped pages, and outside the
 * region; so does this. */
static int check_free(uintptr_t a, size_t size)
{
    if ((a | size) & (AO_PAGE - 1) || !size || a < g_lo || a + size > g_hi)
        return 0xdc01; /* InvalidMemoryRange */
    for (size_t k = 0; k < size / AO_PAGE; k++)
        if (g_mapped[pg(a) + k])
            return 0xd401; /* InvalidCurrentMemory */
    return 0;
}

static int map_common(void *dst, void *src, size_t size, int kind)
{
    ao_lock(&g_lock);
    int rc = check_free((uintptr_t)dst, size);
    if (!rc && !arena_contains(src, size))
        rc = 0xcc01; /* the source must be heap memory: InvalidAddress */
    if (!rc) {
        if (mmap(dst, size, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED)
            rc = 0xd801;
    }
    if (!rc) {
        memcpy(dst, src, size);
        if (kind == 1)
            mprotect(dst, size, PROT_READ | PROT_EXEC);
        mprotect(src, size, PROT_NONE);
        memset(g_mapped + pg((uintptr_t)dst), kind, size / AO_PAGE);
        for (size_t k = 0; k < size / AO_PAGE; k++)
            g_src[pg((uintptr_t)dst) + k] = (uintptr_t)src + k * AO_PAGE;
    }
    ao_unlock(&g_lock);
    return rc;
}

static int unmap_common(void *dst, void *src, size_t size, int kind)
{
    ao_lock(&g_lock);
    if ((uintptr_t)dst < g_lo || (uintptr_t)dst + size > g_hi) {
        ao_unlock(&g_lock);
        return 0xdc01;
    }
    /* The console's kernel would take any borrowed source here and unlock
     * it; the loader's own records (backend_nx.c) refuse a pair that was
     * never mapped together, and so does this. */
    for (size_t k = 0; k < size / AO_PAGE; k++)
        if (g_mapped[pg((uintptr_t)dst) + k] != kind || g_src[pg((uintptr_t)dst) + k] != (uintptr_t)src + k * AO_PAGE) {
            ao_unlock(&g_lock);
            fprintf(stderr, "memory: refused to unmap %s %p (%zu KiB) from %p: no such mapping\n",
                    kind == 1 ? "code" : "data", dst, size >> 10, src);
            return 0xd401;
        }
    mprotect(src, size, PROT_READ | PROT_WRITE);
    if (kind == 2)
        memcpy(src, dst, size);
    mmap(dst, size, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    memset(g_mapped + pg((uintptr_t)dst), 0, size / AO_PAGE);
    ao_unlock(&g_lock);
    return 0;
}

int be_map_code(void *dst, void *src, size_t size) { return map_common(dst, src, size, 1); }
int be_unmap_code(void *dst, void *src, size_t size) { return unmap_common(dst, src, size, 1); }
int be_map_data(void *dst, void *src, size_t size) { return map_common(dst, src, size, 2); }
int be_unmap_data(void *dst, void *src, size_t size) { return unmap_common(dst, src, size, 2); }

void be_clean_dcache(void *addr, size_t size) { (void)addr; (void)size; }
void be_sync_icache(void *addr, size_t size)
{
    __builtin___clear_cache((char *)addr, (char *)addr + size);
}

void *be_pages_alloc(size_t size) { return arena_alloc(size); }
void be_pages_free(void *addr, size_t size) { arena_free(addr, size); }
int be_pages_claim(void *addr, size_t size) { return arena_claim(addr, size); }
void be_pages_soft(const void *owner, void *addr, size_t size) { arena_soft(owner, addr, size); }

int be_pages_protect(void *addr, size_t size, int prot)
{
    int p = prot == BE_PROT_NONE ? PROT_NONE : prot == BE_PROT_R ? PROT_READ : PROT_READ | PROT_WRITE;
    return mprotect(addr, size, p) ? 0xd801 : 0;
}

void be_arena_stats(size_t *total, size_t *used) { arena_stats(total, used); }

uint64_t be_monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

uint64_t be_realtime_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

void be_random(void *buf, size_t len)
{
    uint8_t *p = buf;
    while (len) {
        ssize_t r = getrandom(p, len, 0);
        if (r <= 0)
            break;
        p += r;
        len -= r;
    }
}
