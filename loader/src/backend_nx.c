/* SPDX-License-Identifier: MIT
 *
 * The console's backend.
 *
 * Code: kaiHEN's RO maps the program's own pages RX at an address the
 * program names (MapJitCode, command 65010, through libkaihen's provider:
 * __nx_jit_map_code). Data: svcMapMemory aliases heap pages RW at an
 * address the program names, but only inside the stack region. The kernel
 * lets code (AliasCode) be mapped anywhere in the process's code region
 * outside the heap and alias regions, which includes the stack region; so
 * an image's code and data can be placed next to each other there.
 * libounce's virtmem keeps its thread stacks out of the spans we reserve.
 */
#include "backend.h"
#include "arena.h"

#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

Result __nx_jit_map_code(void *rx_addr, void *src_addr, size_t size);
Result __nx_jit_unmap_code(void *rx_addr, void *src_addr, size_t size);
void klog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define MAX_SPANS 4096

static struct span {
    uintptr_t addr;
    size_t size;
    VirtmemReservation *rv;
} g_spans[MAX_SPANS];
static Mutex g_span_lock;
static uintptr_t g_region_lo, g_region_hi;

const char *be_name(void) { return "console"; }

/* The heap shared with the GPU (be_share_heap): OunceVK allocates from it
 * too. */
static size_t g_extra_reserve;
static int g_heap_shared;
static size_t g_loader_reserve;   /* be_init: what the loader keeps for itself */

/* Chunks for the arena: page-aligned blocks of the program's heap. With
 * the heap shared, none that would leave less than the loader's reserve:
 * the arena's limit counted on the GPU taking no more than gpu_mem_mb, and
 * past the reserve a failed malloc of the loader's own ends the game (a
 * failed chunk is only a failed mmap for a Linux program). */
static void *chunk_alloc(size_t bytes)
{
    if (g_heap_shared && (size_t)heapGetFreeSize() < bytes + g_loader_reserve)
        return NULL;
    return memalign(AO_PAGE, bytes);
}

/* Makes [base, base + bytes) of the heap plain read-write memory again, as
 * the arena (which zeroes what it hands out) and the heap need it. A page
 * that is still a mapping's source (borrowed: an unmap failed or never
 * happened) cannot be, and would be a fault waiting wherever it is reused:
 * -1 then, and the caller keeps the range out of use. svcSetMemoryPermission
 * takes only a range with one permission now, so the range is walked block
 * by block. */
static int pages_plain(void *base, size_t bytes)
{
    uintptr_t a = (uintptr_t)base, end = a + bytes;
    int rc = 0;
    while (a < end) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, a)))
            return -1;
        uintptr_t b = mi.addr + mi.size < end ? mi.addr + mi.size : end;
        if (mi.attr || mi.type == MemType_Unmapped)
            rc = -1;
        else if (mi.perm != Perm_Rw && R_FAILED(svcSetMemoryPermission((void *)a, b - a, Perm_Rw)))
            rc = -1;
        a = b;
    }
    return rc;
}

static size_t g_quarantined;   /* bytes kept out of use: see pages_plain */

/* Before a chunk goes back to the heap, every page in it must be read-write
 * again: hbloader starts the next program on the same heap and resets no
 * permission. A chunk with a borrowed page stays allocated (a leak, not a
 * fault in the homebrew menu). */
static void chunk_free(void *base, size_t bytes)
{
    if (pages_plain(base, bytes)) {
        klog("memory: a chunk at %p still has pages in use by a mapping; not given back", base);
        return;
    }
    free(base);
}

static size_t g_heap_avail;

/* Every code and data mapping the loader made. svcUnmapMemory does not
 * check that the source it is given is the one mapped at the destination:
 * a wrong pair would unmap the destination and unlock other pages, leaving
 * the true source borrowed until the heap reuses it and faults. So an unmap
 * must match a record (or a part of one) here, or it is refused; and
 * be_shutdown unmaps whatever is left. */
typedef struct {
    uintptr_t dst, src;
    size_t size;
    int code;
} bmap;
static bmap *g_maps;
static size_t g_nmaps, g_capmaps;
static Mutex g_map_lock;

static int maps_add(uintptr_t dst, uintptr_t src, size_t size, int code)
{
    if (g_nmaps == g_capmaps) {
        size_t cap = g_capmaps ? g_capmaps * 2 : 256;
        bmap *n = realloc(g_maps, cap * sizeof(*n));
        if (!n)
            return -1;
        g_maps = n;
        g_capmaps = cap;
    }
    g_maps[g_nmaps++] = (bmap){dst, src, size, code};
    return 0;
}

/* The record that holds [dst, dst + size) with src at the same offset. */
static long maps_find(uintptr_t dst, uintptr_t src, size_t size, int code)
{
    for (size_t i = 0; i < g_nmaps; i++) {
        const bmap *m = &g_maps[i];
        if (m->code == code && dst >= m->dst && dst + size <= m->dst + m->size && src - m->src == dst - m->dst)
            return (long)i;
    }
    return -1;
}

/* [dst, dst + size) of record i is gone; what is left on either side stays. */
static void maps_cut(size_t i, uintptr_t dst, size_t size)
{
    bmap m = g_maps[i];
    g_maps[i] = g_maps[--g_nmaps];
    if (dst > m.dst)
        maps_add(m.dst, m.src, dst - m.dst, m.code);
    if (dst + size < m.dst + m.size)
        maps_add(dst + size, m.src + (dst + size - m.dst), m.dst + m.size - (dst + size), m.code);
}

static Result raw_unmap(const bmap *m)
{
    return m->code ? __nx_jit_unmap_code((void *)m->dst, (void *)m->src, m->size)
                   : svcUnmapMemory((void *)m->dst, (void *)m->src, m->size);
}

static int map_one(void *dst, void *src, size_t size, int code)
{
    mutexLock(&g_map_lock);
    Result rc = code ? __nx_jit_map_code(dst, src, size) : svcMapMemory(dst, src, size);
    if (R_SUCCEEDED(rc) && maps_add((uintptr_t)dst, (uintptr_t)src, size, code)) {
        bmap m = {(uintptr_t)dst, (uintptr_t)src, size, code};
        raw_unmap(&m);
        rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    }
    mutexUnlock(&g_map_lock);
    return (int)rc;
}

/* The record that starts at dst, with src at the same offset as base's,
 * inside [base_dst, end): -1 if none. */
static long maps_at(uintptr_t dst, uintptr_t base_dst, uintptr_t base_src, uintptr_t end, int code)
{
    for (size_t i = 0; i < g_nmaps; i++) {
        const bmap *m = &g_maps[i];
        if (m->code == code && m->dst == dst && m->dst + m->size <= end && m->src - base_src == dst - base_dst)
            return (long)i;
    }
    return -1;
}

/* Does [dst, dst + size) consist of whole records, one after another? A
 * range mapped in one piece is one record; code pages written while the
 * program runs (ksignal.c's injection slots) were unmapped and mapped again
 * on their own, and their chunk is several records then. Each goes back
 * with its own unmap, as kaiHEN mapped it. */
static int maps_tiled(uintptr_t dst, uintptr_t src, size_t size, int code)
{
    for (uintptr_t at = dst; at < dst + size;) {
        long i = maps_at(at, dst, src, dst + size, code);
        if (i < 0)
            return 0;
        at += g_maps[i].size;
    }
    return 1;
}

static int unmap_one(void *dst, void *src, size_t size, int code)
{
    mutexLock(&g_map_lock);
    long i = maps_find((uintptr_t)dst, (uintptr_t)src, size, code);
    Result rc;
    if (i < 0 && maps_tiled((uintptr_t)dst, (uintptr_t)src, size, code)) {
        rc = 0;
        for (uintptr_t at = (uintptr_t)dst; at < (uintptr_t)dst + size && R_SUCCEEDED(rc);) {
            long k = maps_at(at, (uintptr_t)dst, (uintptr_t)src, (uintptr_t)dst + size, code);
            bmap m = g_maps[k];
            rc = raw_unmap(&m);
            if (R_SUCCEEDED(rc))
                maps_cut((size_t)k, m.dst, m.size);
            else
                klog("memory: unmapping %s %p (%zu KiB) from %p failed: %#x", code ? "code" : "data", (void *)m.dst,
                     m.size >> 10, (void *)m.src, rc);
            at += m.size;
        }
    } else if (i < 0) {
        klog("memory: refused to unmap %s %p (%zu KiB) from %p: no such mapping", code ? "code" : "data", dst,
             size >> 10, src);
        rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
    } else {
        bmap part = {(uintptr_t)dst, (uintptr_t)src, size, code};
        rc = raw_unmap(&part);
        if (R_SUCCEEDED(rc))
            maps_cut((size_t)i, (uintptr_t)dst, size);
        else
            klog("memory: unmapping %s %p (%zu KiB) from %p failed: %#x", code ? "code" : "data", dst, size >> 10,
                 src, rc);
    }
    mutexUnlock(&g_map_lock);
    return (int)rc;
}

size_t be_heap_available(void) { return g_heap_avail; }
size_t be_loader_reserve(void) { return g_loader_reserve; }

void be_share_heap(size_t extra_bytes)
{
    g_heap_shared = 1;
    g_extra_reserve = extra_bytes;
}

/* arena_bytes 0: all the heap the game may use, less a reserve for the
 * loader's own memory (open files' contents, pipes, the file system) and
 * the extra reserve (be_share_heap: the GPU's). */
int be_init(size_t arena_bytes)
{
    u64 addr = 0, size = 0;
    if (R_FAILED(svcGetInfo(&addr, InfoType_StackRegionAddress, CUR_PROCESS_HANDLE, 0)) ||
        R_FAILED(svcGetInfo(&size, InfoType_StackRegionSize, CUR_PROCESS_HANDLE, 0)))
        return -1;
    g_region_lo = addr;
    g_region_hi = addr + size;
    mutexInit(&g_span_lock);
    mutexInit(&g_map_lock);

    /* mimalloc's count of whole free 64 KiB units: nearly all of the heap
     * the game may use, at start-up. (Trying ever bigger mallocs to find it
     * does not work: the compiler drops a malloc whose block is only freed.) */
    g_heap_avail = (size_t)heapGetFreeSize();
    g_loader_reserve = g_heap_avail / 10 > ((size_t)768 << 20) ? g_heap_avail / 10 : ((size_t)768 << 20);
    if (!arena_bytes) {
        size_t reserve = g_loader_reserve + g_extra_reserve;
        arena_bytes = g_heap_avail > reserve + ((size_t)256 << 20) ? g_heap_avail - reserve : ((size_t)256 << 20);
    }
    return arena_init(arena_bytes, (size_t)256 << 20, chunk_alloc, chunk_free) ? -2 : 0;
}

/* Everything back as the loader found it: the arena's chunks (read-write)
 * and the reservations in the stack region. */
void be_shutdown(void)
{
    mutexLock(&g_map_lock);
    size_t left = g_nmaps, failed = 0;
    for (size_t i = 0; i < g_nmaps; i++)
        failed += R_FAILED(raw_unmap(&g_maps[i]));
    g_nmaps = 0;
    mutexUnlock(&g_map_lock);
    if (left)
        klog("memory: %zu mapping(s) were still there at shutdown; %zu would not unmap", left, failed);
    if (g_quarantined)
        klog("memory: %zu KiB were kept out of use (pages a mapping still held)", g_quarantined >> 10);
    arena_shutdown(NULL);
    mutexLock(&g_span_lock);
    virtmemLock();
    for (int i = 0; i < MAX_SPANS; i++)
        if (g_spans[i].size) {
            virtmemRemoveReservation(g_spans[i].rv);
            g_spans[i].size = 0;
        }
    virtmemUnlock();
    mutexUnlock(&g_span_lock);
}

void be_region_bounds(uintptr_t *lo, uintptr_t *hi)
{
    *lo = g_region_lo;
    *hi = g_region_hi;
}

static int add_span(uintptr_t addr, size_t size, VirtmemReservation *rv)
{
    for (int i = 0; i < MAX_SPANS; i++) {
        if (!g_spans[i].size) {
            g_spans[i] = (struct span){addr, size, rv};
            return 0;
        }
    }
    return -1;
}

void *be_span_reserve(size_t size, size_t align)
{
    if (align < AO_PAGE)
        align = AO_PAGE;
    size = (size + AO_PAGE - 1) & ~(AO_PAGE - 1);
    mutexLock(&g_span_lock);
    virtmemLock();
    uintptr_t p = (uintptr_t)virtmemFindStack(size + align, 0x4000);
    void *out = NULL;
    if (p) {
        uintptr_t a = (p + align - 1) & ~(align - 1);
        VirtmemReservation *rv = virtmemAddReservation((void *)a, size);
        if (rv && add_span(a, size, rv) == 0)
            out = (void *)a;
        else if (rv)
            virtmemRemoveReservation(rv);
    }
    virtmemUnlock();
    mutexUnlock(&g_span_lock);
    return out;
}

int be_span_reserve_at(void *addr, size_t size)
{
    uintptr_t a = (uintptr_t)addr;
    if ((a | size) & (AO_PAGE - 1) || a < g_region_lo || a + size > g_region_hi)
        return -1;
    /* Each page must be unmapped now; the caller keeps its own spans apart. */
    for (uintptr_t p = a; p < a + size;) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, p)) || mi.type != MemType_Unmapped)
            return -1;
        p = mi.addr + mi.size;
    }
    mutexLock(&g_span_lock);
    virtmemLock();
    VirtmemReservation *rv = virtmemAddReservation(addr, size);
    int rc = (rv && add_span(a, size, rv) == 0) ? 0 : -1;
    if (rc && rv)
        virtmemRemoveReservation(rv);
    virtmemUnlock();
    mutexUnlock(&g_span_lock);
    return rc;
}

/* Releases [addr, addr + size), which may be part of a span (ld.so gives
 * back the ends of its reservations): what is left on either side stays
 * reserved. */
void be_span_release(void *addr, size_t size)
{
    uintptr_t a = (uintptr_t)addr, b = a + ((size + AO_PAGE - 1) & ~(AO_PAGE - 1));
    mutexLock(&g_span_lock);
    virtmemLock();
    for (int i = 0; i < MAX_SPANS; i++) {
        struct span s = g_spans[i];
        if (!s.size || a < s.addr || b > s.addr + s.size)
            continue;
        virtmemRemoveReservation(s.rv);
        g_spans[i].size = 0;
        if (a > s.addr) {
            VirtmemReservation *rv = virtmemAddReservation((void *)s.addr, a - s.addr);
            if (rv)
                add_span(s.addr, a - s.addr, rv);
        }
        if (b < s.addr + s.size) {
            VirtmemReservation *rv = virtmemAddReservation((void *)b, s.addr + s.size - b);
            if (rv)
                add_span(b, s.addr + s.size - b, rv);
        }
        break;
    }
    virtmemUnlock();
    mutexUnlock(&g_span_lock);
}

int be_map_code(void *dst, void *src, size_t size) { return map_one(dst, src, size, 1); }
int be_unmap_code(void *dst, void *src, size_t size) { return unmap_one(dst, src, size, 1); }
int be_map_data(void *dst, void *src, size_t size) { return map_one(dst, src, size, 0); }
int be_unmap_data(void *dst, void *src, size_t size) { return unmap_one(dst, src, size, 0); }

void be_clean_dcache(void *addr, size_t size) { armDCacheFlush(addr, size); }
void be_sync_icache(void *addr, size_t size) { armICacheInvalidate(addr, size); }

void *be_pages_alloc(size_t size) { return arena_alloc(size); }
/* Free arena pages are plain read-write heap pages (be_pages_free makes
 * them so before it frees them): a claim needs no SVC. */
int be_pages_claim(void *addr, size_t size) { return arena_claim(addr, size); }
void be_pages_soft(const void *owner, void *addr, size_t size) { arena_soft(owner, addr, size); }
/* Pages back to the arena, which hands them out again zeroed: they must be
 * plain read-write memory. Any that cannot be made so stay out of use. */
void be_pages_free(void *addr, size_t size)
{
    if (pages_plain(addr, size)) {
        mutexLock(&g_map_lock);
        g_quarantined += size;
        mutexUnlock(&g_map_lock);
        klog("memory: %zu KiB at %p are still in use by a mapping; kept out of use", size >> 10, addr);
        return;
    }
    arena_free(addr, size);
}

int be_pages_protect(void *addr, size_t size, int prot)
{
    u32 perm = prot == BE_PROT_NONE ? Perm_None : prot == BE_PROT_R ? Perm_R : Perm_Rw;
    return (int)svcSetMemoryPermission(addr, size, perm);
}

void be_arena_stats(size_t *total, size_t *used) { arena_stats(total, used); }

uint64_t be_monotonic_ns(void) { return armTicksToNs(armGetSystemTick()); }

uint64_t be_realtime_ns(void)
{
    static uint64_t base_ns, base_mono;
    if (!base_ns) {
        u64 t = 0;
        if (R_SUCCEEDED(timeGetCurrentTime(TimeType_Default, &t)))
            base_ns = t * 1000000000ULL;
        else
            base_ns = 1;
        base_mono = be_monotonic_ns();
    }
    return base_ns + (be_monotonic_ns() - base_mono);
}

void be_random(void *buf, size_t len) { randomGet(buf, len); }
