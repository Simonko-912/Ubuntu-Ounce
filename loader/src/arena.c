/* SPDX-License-Identifier: MIT
 *
 * The arena: the pages Linux programs get (anonymous memory, and the
 * backing of every mapped image).
 *
 * It grows in chunks taken from the host's heap as programs need memory,
 * up to a limit (on the console: all the memory the game may use, less a
 * reserve for the loader itself), and gives a chunk back when it is empty.
 * Inside a chunk a bitmap hands out pages, so that any page range can be
 * freed (Linux's munmap takes any range). Pages are cleared when handed
 * out, so anonymous memory reads as zero, as on Linux.
 *
 * Shared memory (shm.c) also takes exact pages (arena_claim): a page has
 * one home there, and a mapped object grows in place. Free pages after
 * such an object can be kept back for it (arena_soft): handed out last.
 */
#include "arena.h"
#include "backend.h"
#include "ao_lock.h"

#include <stdlib.h>
#include <string.h>

typedef struct chunk {
    uint8_t *base;
    size_t pages;
    uint64_t *bits;     /* 1 = in use */
    size_t used;        /* pages in use */
    size_t hint;
    struct chunk *next;
} chunk;

static chunk *g_chunks;
static size_t g_limit, g_chunk_bytes, g_reserved, g_used;
static arena_chunk_alloc_fn g_alloc;
static arena_chunk_free_fn g_free;
static ao_lock_t g_lock;

static int bit(const chunk *c, size_t i) { return (c->bits[i >> 6] >> (i & 63)) & 1; }

static void set_bits(chunk *c, size_t i, size_t n, int v)
{
    for (size_t k = i; k < i + n; k++) {
        if (v)
            c->bits[k >> 6] |= 1ULL << (k & 63);
        else
            c->bits[k >> 6] &= ~(1ULL << (k & 63));
    }
}

static size_t find_run(const chunk *c, size_t from, size_t to, size_t n)
{
    size_t run = 0;
    for (size_t i = from; i < to; i++) {
        if ((i & 63) == 0 && i + 64 <= to) {
            uint64_t w = c->bits[i >> 6];
            if (w == ~0ULL) {
                run = 0;
                i += 63;
                continue;
            }
            if (w == 0 && run + 64 < n) {
                run += 64;
                i += 63;
                continue;
            }
        }
        if (bit(c, i))
            run = 0;
        else if (++run == n)
            return i + 1 - n;
    }
    return (size_t)-1;
}

static chunk *chunk_new(size_t bytes)
{
    if (g_reserved + bytes > g_limit)
        return NULL;
    uint8_t *base = g_alloc(bytes);
    if (!base)
        return NULL;
    chunk *c = calloc(1, sizeof(*c));
    c->pages = bytes / AO_PAGE;
    c->bits = calloc((c->pages + 63) / 64, 8);
    if (!c->bits) {
        g_free(base, bytes);
        free(c);
        return NULL;
    }
    c->base = base;
    g_reserved += bytes;
    c->next = g_chunks;
    g_chunks = c;
    return c;
}

static void chunk_release(chunk *c)
{
    for (chunk **p = &g_chunks; *p; p = &(*p)->next)
        if (*p == c) {
            *p = c->next;
            break;
        }
    g_reserved -= c->pages * AO_PAGE;
    g_free(c->base, c->pages * AO_PAGE);
    free(c->bits);
    free(c);
}

int arena_init(size_t limit, size_t chunk_bytes, arena_chunk_alloc_fn alloc, arena_chunk_free_fn fr)
{
    ao_lock_init(&g_lock);
    g_limit = limit & ~(AO_PAGE - 1);
    g_chunk_bytes = chunk_bytes & ~(AO_PAGE - 1);
    g_alloc = alloc;
    g_free = fr;
    g_chunks = NULL;
    g_reserved = g_used = 0;
    /* One chunk up front: a limit that cannot give even that is an error. */
    return chunk_new(g_chunk_bytes < g_limit ? g_chunk_bytes : g_limit) ? 0 : -1;
}

/* Headroom: free pages kept back for one owner to grow into (shm.c: a
 * mapped shared memory object's pages cannot move, so it grows in place, by
 * arena_claim). arena_alloc hands them out last, when neither other free
 * pages nor a new chunk will do; claims take them at once. */
#define MAX_SOFT 64
static struct soft {
    const void *owner;
    uint8_t *addr;
    size_t len;
} g_soft[MAX_SOFT];
static int g_nsoft;

void arena_soft(const void *owner, void *addr, size_t bytes)
{
    ao_lock(&g_lock);
    int i;
    for (i = 0; i < g_nsoft && g_soft[i].owner != owner; i++)
        ;
    if (i < g_nsoft && !bytes)
        g_soft[i] = g_soft[--g_nsoft];
    else if (bytes && (i < g_nsoft || g_nsoft < MAX_SOFT)) {
        g_soft[i] = (struct soft){owner, addr, bytes & ~(AO_PAGE - 1)};
        if (i == g_nsoft)
            g_nsoft++;
    }
    ao_unlock(&g_lock);
}

/* A free run of n pages in c from page from on that no headroom holds. */
static size_t find_free(const chunk *c, size_t from, size_t n)
{
    while (from < c->pages) {
        size_t at = find_run(c, from, c->pages, n);
        if (at == (size_t)-1 || !g_nsoft)
            return at;
        uint8_t *a = c->base + at * AO_PAGE, *b = a + n * AO_PAGE, *skip = NULL;
        for (int i = 0; i < g_nsoft; i++)
            if (g_soft[i].addr < b && a < g_soft[i].addr + g_soft[i].len &&
                (!skip || g_soft[i].addr + g_soft[i].len > skip))
                skip = g_soft[i].addr + g_soft[i].len;
        if (!skip)
            return at;
        from = (size_t)(skip - c->base + AO_PAGE - 1) / AO_PAGE;
    }
    return (size_t)-1;
}

void *arena_alloc(size_t bytes)
{
    size_t n = (bytes + AO_PAGE - 1) / AO_PAGE;
    if (!n)
        return NULL;
    ao_lock(&g_lock);
    chunk *c;
    size_t at = (size_t)-1;
    for (c = g_chunks; c; c = c->next) {
        if (c->pages - c->used < n)
            continue;
        at = find_free(c, c->hint, n);
        if (at == (size_t)-1)
            at = find_free(c, 0, n);
        if (at != (size_t)-1)
            break;
    }
    if (!c) {
        size_t want = n * AO_PAGE > g_chunk_bytes ? n * AO_PAGE : g_chunk_bytes;
        if (g_reserved + want > g_limit && g_reserved + n * AO_PAGE <= g_limit)
            want = n * AO_PAGE;   /* the last bit below the limit */
        c = chunk_new(want);
        at = 0;
    }
    if (!c && g_nsoft) {
        /* Full: the headroom goes too. */
        for (c = g_chunks; c; c = c->next)
            if (c->pages - c->used >= n && (at = find_run(c, 0, c->pages, n)) != (size_t)-1)
                break;
    }
    if (!c) {
        ao_unlock(&g_lock);
        return NULL;
    }
    set_bits(c, at, n, 1);
    c->used += n;
    c->hint = at + n;
    g_used += n;
    ao_unlock(&g_lock);
    void *p = c->base + at * AO_PAGE;
    memset(p, 0, n * AO_PAGE);
    return p;
}

void arena_free(void *addr, size_t bytes)
{
    size_t n = (bytes + AO_PAGE - 1) / AO_PAGE;
    ao_lock(&g_lock);
    for (chunk *c = g_chunks; c; c = c->next) {
        uint8_t *p = addr;
        if (p < c->base || p >= c->base + c->pages * AO_PAGE)
            continue;
        size_t at = (size_t)(p - c->base) / AO_PAGE;
        if (at + n > c->pages)
            n = c->pages - at;
        size_t freed = 0;
        for (size_t k = at; k < at + n; k++)
            freed += bit(c, k);
        set_bits(c, at, n, 0);
        c->used -= freed;
        g_used -= freed;
        if (at < c->hint)
            c->hint = at;
        /* An empty chunk goes back to the host, but one always stays. */
        if (!c->used && (c != g_chunks || c->next))
            chunk_release(c);
        break;
    }
    ao_unlock(&g_lock);
}

/* Exactly [addr, addr + bytes), if every page there is a free arena page:
 * shared memory (shm.c) puts an object's page where a mapping needs it.
 * The pages are zeroed, as arena_alloc's. 0, or -1 (nothing taken). */
int arena_claim(void *addr, size_t bytes)
{
    size_t n = (bytes + AO_PAGE - 1) / AO_PAGE;
    uint8_t *p = addr;
    int rc = -1;
    if (!n || ((uintptr_t)p & (AO_PAGE - 1)))
        return -1;
    ao_lock(&g_lock);
    for (chunk *c = g_chunks; c; c = c->next) {
        if (p < c->base || p >= c->base + c->pages * AO_PAGE)
            continue;
        size_t at = (size_t)(p - c->base) / AO_PAGE, k;
        if (at + n > c->pages)
            break;
        for (k = at; k < at + n && !bit(c, k); k++)
            ;
        if (k < at + n)
            break;
        set_bits(c, at, n, 1);
        c->used += n;
        g_used += n;
        rc = 0;
        break;
    }
    ao_unlock(&g_lock);
    if (!rc)
        memset(addr, 0, n * AO_PAGE);
    return rc;
}

int arena_contains(const void *addr, size_t bytes)
{
    const uint8_t *p = addr;
    int r = 0;
    ao_lock(&g_lock);
    for (chunk *c = g_chunks; c && !r; c = c->next)
        r = p >= c->base && bytes <= c->pages * AO_PAGE && (size_t)(p - c->base) <= c->pages * AO_PAGE - bytes;
    ao_unlock(&g_lock);
    return r;
}

void arena_stats(size_t *total, size_t *used)
{
    *total = g_limit;
    *used = g_used * AO_PAGE;
}

void arena_shutdown(void (*before_free)(void *base, size_t bytes))
{
    ao_lock(&g_lock);
    while (g_chunks) {
        chunk *c = g_chunks;
        if (before_free)
            before_free(c->base, c->pages * AO_PAGE);
        g_used -= c->used;
        chunk_release(c);
    }
    ao_unlock(&g_lock);
}
