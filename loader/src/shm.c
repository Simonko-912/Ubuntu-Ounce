/* SPDX-License-Identifier: MIT
 *
 * Shared memory objects (see shm.h for the model): their pages, the counts
 * of the mappings that show them, memfd_create and its seals, fallocate,
 * and the flusher, which tells the owners of files' page caches about
 * stores made through mappings.
 *
 * Pages. An object's pages are extents of arena pages, sorted by offset;
 * a hole reads as zero. Pages move only while no mapping shows them, and
 * always by copying into pages the object then owns (claimed free arena
 * pages, a new run, or the caller's own anonymous pages when MAP_FIXED
 * gives them up). Runs of 64 KiB or more start 64 KiB-aligned. A page the
 * arena hands out is the object's alone: no other mapping can be where
 * the object's pages are, except the object's own.
 *
 * Past the end. Pages past the end of an object go as Linux's do: at a
 * truncation, at a punched hole, and (those a mapping past the end made
 * for itself) once no mapping shows them. Those fallocate(KEEP_SIZE) put
 * there stay until a truncation or a hole takes them, as on Linux, and
 * only pages before the end or kept so count in st_blocks.
 *
 * A file's page cache may hold only part of its file: its owner loads the
 * pages a mapping needs (the owner's load) and reads the rest from the file
 * itself, so that a hole there is a page not loaded rather than zeros.
 *
 * Counts. Each mapping of [off, off + len) (a piece of one: Linux's VMA) is
 * counted in a range record {off, len, n, nw}; mm.c adds and removes them as
 * mappings come, split and go. A page is mapped while a range covers it.
 * The pages writable mappings showed are kept as one span for the owner,
 * which looks only there for stores (shm_take_wspan).
 */
#include "kernel.h"
#include "shm.h"
#include "hooks.h"
#include "backend.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* hostfs.c (weak: a build may leave it out). */
int hostfs_is(vnode *v) __attribute__((weak));
shmobj *hostfs_pagecache(vnode *v, int make) __attribute__((weak));

#define PG AO_PAGE
#define PGUP(x) (((uint64_t)(x) + PG - 1) & ~(uint64_t)(PG - 1))
#define PGDOWN(x) ((uint64_t)(x) & ~(uint64_t)(PG - 1))
#define ALIGN_RUN 0x10000UL                      /* see shm.h: the GPU's import alignment */
#define SCAN_NS (30ULL * 1000000000ULL)          /* the flusher's scan of writable file mappings */

typedef struct ext {
    uint64_t off;          /* object offset, page-aligned */
    size_t len;            /* whole pages */
    uint8_t *addr;         /* where page off lives */
    struct ext *next;      /* by offset, never overlapping */
} ext;

typedef struct mrange {
    uint64_t off;
    size_t len;
    int n, nw;             /* mappings showing [off, off + len), and those that may write */
    struct mrange *next;
} mrange;

struct shmobj {
    int refs;
    int kind;
    uint64_t size;
    ext *ext;
    ext *hint;             /* the extent found last: lookups mostly go in order */
    size_t bytes;          /* of pages in ext */
    mrange *maps;
    int nmaps, nmaps_w;    /* sums over maps */
    uint32_t seals;
    uint64_t dev, ino;
    const shm_owner_ops *ops;
    void *owner;
    int pending;           /* the flusher is to call the owner's flush */
    int pins;              /* shm_pin: the GPU uses the pages where they are */
    uint8_t *soft_at;      /* the headroom kept after its mapped pages (soft_update) */
    size_t soft_len;
    uint64_t falloc_end;   /* fallocate(KEEP_SIZE) keeps the pages past the end up to here (trim_past_end) */
    uint64_t wlo, whi;     /* the pages writable mappings showed since the owner last looked (shm_take_wspan) */
    shmobj *fnext, *fprev; /* g_files */
    int told;              /* a count went below zero: said once */
    char name[264];        /* "memfd:" and up to 249 bytes, "SYSV%08x", "dev/zero" */
};

static uint64_t g_next_ino = 0x1000;
static size_t g_bytes[SHM_FILE + 1];   /* pages, by kind */
static const uint8_t g_zero[PG];

size_t shm_total_bytes(void) { return g_bytes[SHM_ANON] + g_bytes[SHM_MEMFD] + g_bytes[SHM_SYSV]; }
size_t shm_file_bytes(void) { return g_bytes[SHM_FILE]; }

shmobj *shm_new(int kind, const char *name)
{
    shmobj *o = calloc(1, sizeof(*o));
    if (!o)
        return NULL;
    o->refs = 1;
    o->kind = kind;
    o->dev = 1;   /* 0:1: Linux's shmem */
    o->ino = g_next_ino++;
    snprintf(o->name, sizeof(o->name), "%s", name);
    return o;
}

void shm_get(shmobj *o) { o->refs++; }

uint64_t shm_size(shmobj *o) { return o->size; }
size_t shm_bytes(shmobj *o) { return o->bytes; }
uint32_t shm_seals(shmobj *o) { return o->seals; }
int shm_kind(shmobj *o) { return o->kind; }
const char *shm_name(shmobj *o) { return o->name; }
void shm_set_name(shmobj *o, const char *name) { snprintf(o->name, sizeof(o->name), "%s", name); }
int shm_nmaps(shmobj *o) { return o->nmaps; }
int shm_nmaps_w(shmobj *o) { return o->nmaps_w; }
void *shm_owner(shmobj *o) { return o->owner; }

void shm_ident(shmobj *o, uint64_t *dev, uint64_t *ino)
{
    *dev = o->dev;
    *ino = o->ino;
}

void shm_set_ident(shmobj *o, uint64_t dev, uint64_t ino)
{
    o->dev = dev;
    o->ino = ino;
}

/* ---- pages ------------------------------------------------------------------- */

/* bytes of zeroed arena pages; 64 KiB-aligned when that big. */
static uint8_t *pages_alloc(size_t bytes)
{
    if (bytes < ALIGN_RUN)
        return be_pages_alloc(bytes);
    size_t over = bytes + ALIGN_RUN - PG;
    uint8_t *p = be_pages_alloc(over);
    if (!p)
        return NULL;
    uint8_t *a = (uint8_t *)(((uintptr_t)p + ALIGN_RUN - 1) & ~(uintptr_t)(ALIGN_RUN - 1));
    if (a > p)
        be_pages_free(p, (size_t)(a - p));
    if (p + over > a + bytes)
        be_pages_free(a + bytes, (size_t)(p + over - (a + bytes)));
    return a;
}

/* The extent holding page p, or NULL (a hole). */
static ext *ext_at(shmobj *o, uint64_t p)
{
    ext *e = o->hint && o->hint->off <= p ? o->hint : o->ext;
    for (; e && e->off <= p; e = e->next)
        if (p < e->off + e->len)
            return o->hint = e;
    return NULL;
}

/* Where page p lives (NULL: a hole). */
static uint8_t *home(shmobj *o, uint64_t p)
{
    ext *e = ext_at(o, p);
    return e ? e->addr + (p - e->off) : NULL;
}

/* Splits the extent holding offset at (inside it) in two. -1 when memory
 * is short (nothing changed then). */
static int ext_split(shmobj *o, uint64_t at)
{
    ext *e = ext_at(o, at);
    if (!e || e->off == at)
        return 0;
    ext *u = malloc(sizeof(*u));
    if (!u)
        return -1;
    u->off = at;
    u->len = e->len - (size_t)(at - e->off);
    u->addr = e->addr + (at - e->off);
    u->next = e->next;
    e->len = (size_t)(at - e->off);
    e->next = u;
    return 0;
}

/* [off, off + len) at addr becomes an extent, joined to its neighbours when
 * they continue it. spare: a node for it (taken, or freed). */
static void ext_add(shmobj *o, uint64_t off, size_t len, uint8_t *addr, ext *spare)
{
    o->hint = NULL;
    o->bytes += len;
    g_bytes[o->kind] += len;
    ext *prev = NULL, *e = o->ext;
    while (e && e->off < off) {
        prev = e;
        e = e->next;
    }
    if (prev && prev->off + prev->len == off && prev->addr + prev->len == addr) {
        prev->len += len;
        if (e && prev->off + prev->len == e->off && prev->addr + prev->len == e->addr) {
            prev->len += e->len;
            prev->next = e->next;
            free(e);
        }
        free(spare);
        return;
    }
    if (e && off + len == e->off && addr + len == e->addr) {
        e->off = off;
        e->addr = addr;
        e->len += len;
        free(spare);
        return;
    }
    spare->off = off;
    spare->len = len;
    spare->addr = addr;
    spare->next = e;
    if (prev)
        prev->next = spare;
    else
        o->ext = spare;
}

/* The same, finding the node itself: -1 when memory is short. */
static int ext_insert(shmobj *o, uint64_t off, size_t len, uint8_t *addr)
{
    ext *spare = malloc(sizeof(*spare));
    if (!spare)
        return -1;
    ext_add(o, off, len, addr, spare);
    return 0;
}

/* Takes [a, b) out of the extents; free: and gives its pages back. -1 when
 * memory is short for a split (nothing is taken out then). */
static int ext_remove(shmobj *o, uint64_t a, uint64_t b, int free_pages)
{
    if (ext_split(o, a) || ext_split(o, b))
        return -1;
    o->hint = NULL;
    for (ext **pp = &o->ext, *e; (e = *pp);) {
        if (e->off >= b)
            break;
        if (e->off < a) {
            pp = &e->next;
            continue;
        }
        *pp = e->next;
        o->bytes -= e->len;
        g_bytes[o->kind] -= e->len;
        if (free_pages)
            be_pages_free(e->addr, e->len);
        free(e);
    }
    return 0;
}

static void soft_update(shmobj *o);

/* (A pinned object's pages count as mapped: none moves or goes.) */
static int page_mapped(shmobj *o, uint64_t p)
{
    if (o->pins)
        return 1;
    for (mrange *m = o->maps; m; m = m->next)
        if (p >= m->off && p < m->off + m->len)
            return 1;
    return 0;
}

int shm_mapped(shmobj *o, uint64_t off, size_t len)
{
    if (o->pins)
        return 1;
    for (mrange *m = o->maps; m; m = m->next)
        if (m->off < off + len && off < m->off + m->len)
            return 1;
    return 0;
}

void shm_pin(shmobj *o, int on)
{
    if (on)
        o->pins++;
    else if (o->pins)
        o->pins--;
    soft_update(o);
}

void *shm_page_addr(shmobj *o, uint64_t off) { return home(o, PGDOWN(off)); }

/* Headroom (arena.c's arena_soft): while an object that may grow is mapped
 * writable, the free arena pages after its last mapped page are kept back
 * for it, as many as it has (HEADROOM_MAX at most), so that it grows in
 * place: a Wayland client's pool that the compositor resizes, a bigger
 * mremap, while another mapping (the other side) still shows the pages.
 * They are handed out last, when the arena is full. 0 turns it off. */
#define HEADROOM_MAX (16u << 20)

static void soft_update(shmobj *o)
{
    uint64_t end = 0;
    for (mrange *m = o->maps; m; m = m->next)
        if (m->off + m->len > end)
            end = m->off + m->len;
    uint8_t *h = end && o->nmaps_w && o->kind != SHM_SYSV && !(o->seals & LX_F_SEAL_GROW) && !o->pins
                     ? home(o, end - PG) : NULL;
    uint64_t size = PGUP(o->size) > end ? PGUP(o->size) : end;
    size_t want = !h ? 0 : size < HEADROOM_MAX ? (size_t)size : HEADROOM_MAX;
    uint8_t *at = want ? h + PG : NULL;
    if (at == o->soft_at && want == o->soft_len)
        return;
    be_pages_soft(o, at, want);
    o->soft_at = at;
    o->soft_len = want;
}

/* New pages for the holes in [a, b): what write() and fallocate need, at
 * any address. Right after or before the pages next to the hole when those
 * arena pages are free (a file written in order stays in one piece), else
 * a run of their own. */
static int fill_holes(shmobj *o, uint64_t a, uint64_t b)
{
    for (uint64_t p = a; p < b;) {
        if (home(o, p)) {
            p += PG;
            continue;
        }
        uint64_t q = p + PG;
        while (q < b && !home(o, q))
            q += PG;
        size_t n = (size_t)(q - p);
        uint8_t *before = p ? home(o, p - PG) : NULL, *after = home(o, q), *r = NULL;
        if (before && !be_pages_claim(before + PG, n))
            r = before + PG;
        else if (after && (uintptr_t)after > n && !be_pages_claim(after - n, n))
            r = after - n;
        else
            r = pages_alloc(n);
        if (!r)
            return -LX_ENOSPC;
        if (ext_insert(o, p, n, r)) {
            be_pages_free(r, n);
            return -LX_ENOSPC;
        }
        p = q;
    }
    return 0;
}

/* Every page of [off, end) at b + (page - off): there already, or moved
 * there onto free arena pages (claimed). A page a mapping shows does not
 * move: -1 if one is not there. Part of the pages may have moved when it
 * fails (all of them still the object's). */
static int place_at(shmobj *o, uint64_t off, uint64_t end, uint8_t *b)
{
    for (uint64_t p = off; p < end;) {
        uint8_t *t = b + (p - off);
        if (home(o, p) == t) {
            p += PG;
            continue;
        }
        /* The run of pages from p that must come to their targets. */
        uint64_t q = p;
        while (q < end && home(o, q) != b + (q - off)) {
            if (page_mapped(o, q))
                return -1;
            q += PG;
        }
        size_t n = (size_t)(q - p);
        ext *spare = malloc(sizeof(*spare));
        if (!spare || be_pages_claim(t, n)) {
            free(spare);
            return -1;
        }
        for (uint64_t r = p; r < q; r += PG) {
            uint8_t *h = home(o, r);
            if (h)
                memcpy(t + (r - p), h, PG);
        }
        if (ext_remove(o, p, q, 1)) {
            be_pages_free(t, n);
            free(spare);
            return -1;
        }
        ext_add(o, p, n, t, spare);
        p = q;
    }
    return 0;
}

int shm_map_base(shmobj *o, uint64_t off, size_t len, uintptr_t *base)
{
    uint64_t end = off + PGUP(len);
    if (!len || end <= off)
        return -LX_EINVAL;
    /* Mapped pages fix the base: each mapped range is in one line already,
     * so one page of each says where. */
    uintptr_t b = 0;
    int fixed = 0;
    for (mrange *m = o->maps; m; m = m->next) {
        uint64_t s = m->off > off ? m->off : off, t = m->off + m->len < end ? m->off + m->len : end;
        if (s >= t)
            continue;
        uint8_t *h = home(o, s);
        uintptr_t c = h ? (uintptr_t)h - (uintptr_t)(s - off) : 0;
        if (!h || (fixed && c != b))
            return -LX_ENOMEM;   /* mapped pages that are not in one line */
        b = c;
        fixed = 1;
    }
    if (fixed) {
        if (place_at(o, off, end, (uint8_t *)b))
            return -LX_ENOMEM;
        *base = b;
        return 0;
    }
    /* Nothing of it is mapped: in the line its first page sets, when the
     * rest is there or free arena pages are... */
    for (uint64_t p = off; p < end; p += PG) {
        uint8_t *h = home(o, p);
        if (!h)
            continue;
        b = (uintptr_t)h - (uintptr_t)(p - off);
        if ((uintptr_t)h >= (uintptr_t)(p - off) && !place_at(o, off, end, (uint8_t *)b)) {
            *base = b;
            return 0;
        }
        break;
    }
    if (o->pins)
        return -LX_ENOMEM;   /* (they may not move) */
    /* ...else in one new run, the pages copied in. */
    size_t n = (size_t)(end - off);
    uint8_t *r = pages_alloc(n);
    ext *spare = malloc(sizeof(*spare));
    if (!r || !spare) {
        if (r)
            be_pages_free(r, n);
        free(spare);
        return -LX_ENOMEM;
    }
    for (uint64_t p = off; p < end; p += PG) {
        uint8_t *h = home(o, p);
        if (h)
            memcpy(r + (p - off), h, PG);
    }
    if (ext_remove(o, off, end, 1)) {
        be_pages_free(r, n);
        free(spare);
        return -LX_ENOMEM;
    }
    ext_add(o, off, n, r, spare);
    *base = (uintptr_t)r;
    return 0;
}

int shm_place(shmobj *o, uint64_t off, size_t len, uintptr_t addr, int adopt)
{
    uint64_t end = off + PGUP(len);
    if (!len || end <= off || (addr & (PG - 1)))
        return -LX_EINVAL;
    if (!adopt)
        return place_at(o, off, end, (uint8_t *)addr) ? -LX_EINVAL : 0;
    /* The caller's pages become these: the contents go there first. */
    if (shm_mapped(o, off, (size_t)(end - off)))
        return -LX_EINVAL;
    ext *spare = malloc(sizeof(*spare));
    if (!spare || ext_split(o, off) || ext_split(o, end)) {
        free(spare);
        return -LX_ENOMEM;
    }
    uint8_t *t = (uint8_t *)addr;
    for (uint64_t p = off; p < end; p += PG) {
        uint8_t *h = home(o, p);
        memcpy(t + (p - off), h ? h : g_zero, PG);
    }
    ext_remove(o, off, end, 1);   /* (cannot fail: split already) */
    ext_add(o, off, (size_t)(end - off), t, spare);
    return 0;
}

/* ---- contents ------------------------------------------------------------------ */

long shm_pread(shmobj *o, void *buf, size_t len, uint64_t off)
{
    if (off >= o->size)
        return 0;
    if (len > o->size - off)
        len = (size_t)(o->size - off);
    uint8_t *d = buf;
    for (size_t done = 0; done < len;) {
        uint64_t p = PGDOWN(off + done);
        size_t in = (size_t)(off + done - p), n = PG - in < len - done ? PG - in : len - done;
        uint8_t *h = home(o, p);
        if (h)
            memcpy(d + done, h + in, n);
        else
            memset(d + done, 0, n);   /* never written: zero */
        done += n;
    }
    return (long)len;
}

long shm_pwrite(shmobj *o, const void *buf, size_t len, uint64_t off)
{
    if (o->seals & (LX_F_SEAL_WRITE | LX_F_SEAL_FUTURE_WRITE))
        return -LX_EPERM;
    if (!len)
        return 0;
    uint64_t end = off + len;
    if (end < off || end > ((uint64_t)1 << 62))
        return -LX_EFBIG;
    if (end > o->size && (o->seals & LX_F_SEAL_GROW))
        return -LX_EPERM;
    int rc = fill_holes(o, PGDOWN(off), PGUP(end));
    if (rc)
        return rc;
    const uint8_t *s = buf;
    for (size_t done = 0; done < len;) {
        uint64_t p = PGDOWN(off + done);
        size_t in = (size_t)(off + done - p), n = PG - in < len - done ? PG - in : len - done;
        memcpy(home(o, p) + in, s + done, n);
        done += n;
    }
    if (end > o->size)
        o->size = end;
    return (long)len;
}

long shm_update(shmobj *o, const void *buf, size_t len, uint64_t off)
{
    uint64_t end = off + len;
    if (end < off)
        return -LX_EFBIG;
    const uint8_t *s = buf;
    for (size_t done = 0; done < len;) {
        uint64_t p = PGDOWN(off + done);
        size_t in = (size_t)(off + done - p), n = PG - in < len - done ? PG - in : len - done;
        uint8_t *h = home(o, p);
        if (h)
            memcpy(h + in, s + done, n);
        done += n;
    }
    if (end > o->size)
        o->size = end;
    return (long)len;
}

int shm_fill(shmobj *o, uint64_t off, uint64_t len)
{
    uint64_t end = off + len;
    if (end < off)
        return -LX_EINVAL;
    return fill_holes(o, PGDOWN(off), PGUP(end));
}

/* Where the object's last page ends (0: it has none). */
static uint64_t ext_end(shmobj *o)
{
    ext *e = o->ext;
    while (e && e->next)
        e = e->next;
    return e ? e->off + e->len : 0;
}

/* Whole pages of [a, b) go, or are zeroed while a mapping shows them
 * (zero_mapped; else those stay as they are). */
static void drop_pages(shmobj *o, uint64_t a, uint64_t b, int zero_mapped)
{
    for (uint64_t p = a; p < b;) {
        uint8_t *h = home(o, p);
        if (!h) {
            /* A hole: on to the next extent (a file's page cache may hold a
             * few pages of a big file). */
            ext *e = o->ext;
            while (e && e->off + e->len <= p)
                e = e->next;
            p = e ? e->off : b;
            continue;
        }
        uint64_t q = p + PG;
        int mapped = page_mapped(o, p);
        while (q < b && home(o, q) && page_mapped(o, q) == mapped)
            q += PG;
        if ((mapped || ext_remove(o, p, q, 1)) && (zero_mapped || !mapped)) {
            for (uint64_t r = p; r < q; r += PG)
                memset(home(o, r), 0, PG);
        }
        p = q;
    }
}

static void drop_or_zero(shmobj *o, uint64_t a, uint64_t b) { drop_pages(o, a, b, 1); }

/* The pages past the end that a mapping past it made for itself, once no
 * mapping shows them: Linux never has them (it sends SIGBUS there). Those
 * fallocate(KEEP_SIZE) put there stay. */
static void trim_past_end(shmobj *o)
{
    uint64_t from = PGUP(o->size) > o->falloc_end ? PGUP(o->size) : o->falloc_end, to = ext_end(o);
    if (from < to)
        drop_pages(o, from, to, 0);
}

int shm_truncate(shmobj *o, uint64_t len)
{
    if (len < o->size && (o->seals & LX_F_SEAL_SHRINK))
        return -LX_EPERM;
    if (len > o->size && (o->seals & LX_F_SEAL_GROW))
        return -LX_EPERM;
    if (len > ((uint64_t)1 << 62))
        return -LX_EFBIG;
    if (len <= o->size) {
        /* The rest of the last page reads as zero; every page past it goes,
         * fallocate's too (Linux's shmem truncates them even when the size
         * stays), unless a mapping shows it (those stay, zeroed: no SIGBUS
         * here; they go with their last mapping). */
        uint8_t *h = (len & (PG - 1)) ? home(o, PGDOWN(len)) : NULL;
        if (h)
            memset(h + (len & (PG - 1)), 0, PG - (len & (PG - 1)));
        uint64_t to = ext_end(o);
        if (PGUP(len) < to)
            drop_or_zero(o, PGUP(len), to);
        o->falloc_end = 0;
    }
    o->size = len;
    if (o->nmaps_w)
        soft_update(o);
    return 0;
}

size_t shm_size_bytes(shmobj *o)
{
    uint64_t end = PGUP(o->size) > o->falloc_end ? PGUP(o->size) : o->falloc_end;
    size_t n = 0;
    for (ext *e = o->ext; e && e->off < end; e = e->next)
        n += e->off + e->len <= end ? e->len : (size_t)(end - e->off);
    return n;
}

void shm_zero(shmobj *o, uint64_t off, uint64_t len)
{
    /* (Pages past the end too: a hole punched there frees fallocate's.) */
    uint64_t end = off + len, last = ext_end(o);
    if (last < PGUP(o->size))
        last = PGUP(o->size);
    if (end < off || end > last)
        end = last;
    for (uint64_t a = off; a < end;) {
        uint64_t p = PGDOWN(a);
        if (a == p && end - a >= PG) {
            /* Whole pages: a run of them at once. */
            uint64_t q = PGDOWN(end);
            drop_or_zero(o, p, q);
            a = q;
            continue;
        }
        size_t in = (size_t)(a - p), n = PG - in < end - a ? PG - in : (size_t)(end - a);
        uint8_t *h = home(o, p);
        if (h)
            memset(h + in, 0, n);
        a += n;
    }
}

long shm_fallocate(shmobj *o, int mode, uint64_t off, uint64_t len)
{
    if (mode & ~(LX_FALLOC_FL_KEEP_SIZE | LX_FALLOC_FL_PUNCH_HOLE))
        return -LX_EOPNOTSUPP;   /* as tmpfs: no zero, collapse or insert range */
    if (mode & LX_FALLOC_FL_PUNCH_HOLE) {
        if (o->seals & (LX_F_SEAL_WRITE | LX_F_SEAL_FUTURE_WRITE))
            return -LX_EPERM;
        shm_zero(o, off, len);
        return 0;
    }
    if (off + len > o->size && (o->seals & LX_F_SEAL_GROW))
        return -LX_EPERM;
    if (off + len > ((uint64_t)1 << 62))
        return -LX_EFBIG;
    int rc = fill_holes(o, PGDOWN(off), PGUP(off + len));
    if (rc)
        return rc;
    if (!(mode & LX_FALLOC_FL_KEEP_SIZE) && off + len > o->size)
        o->size = off + len;
    else if (PGUP(off + len) > PGUP(o->size) && PGUP(off + len) > o->falloc_end)
        o->falloc_end = PGUP(off + len);   /* (kept past the end: trim_past_end) */
    return 0;
}

/* ---- hashes ----------------------------------------------------------------------- */

#define H_SEED 0x9e3779b97f4a7c15ULL

/* n bytes more; n is a multiple of 8 except for the last piece. */
static uint64_t hash_feed(uint64_t h, const uint8_t *p, size_t n)
{
    while (n >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        h = (h ^ w) * 0xff51afd7ed558ccdULL;
        h ^= h >> 33;
        p += 8;
        n -= 8;
    }
    if (n) {
        uint64_t w = 0;
        memcpy(&w, p, n);
        h = (h ^ w ^ ((uint64_t)n << 59)) * 0xc4ceb9fe1a85ec53ULL;
        h ^= h >> 33;
    }
    return h;
}

static uint64_t hash_end(uint64_t h, uint64_t len)
{
    h = (h ^ len) * 0xc4ceb9fe1a85ec53ULL;
    return h ^ (h >> 33);
}

uint64_t shm_hash_bytes(const void *p, size_t len) { return hash_end(hash_feed(H_SEED, p, len), len); }

uint64_t shm_hash(shmobj *o)
{
    uint64_t h = H_SEED;
    for (uint64_t p = 0; p < o->size; p += PG) {
        uint8_t *s = home(o, p);
        h = hash_feed(h, s ? s : g_zero, o->size - p < PG ? (size_t)(o->size - p) : PG);
    }
    return hash_end(h, o->size);
}

uint64_t shm_page_hash(shmobj *o, uint64_t off)
{
    uint8_t *s = home(o, PGDOWN(off));
    return hash_end(hash_feed(H_SEED, s ? s : g_zero, PG), PG);
}

/* ---- owners and the flusher -------------------------------------------------------- */

static shmobj *g_files;   /* objects whose owner flushes them */
static kcond_t g_fcv;
static int g_fl_started, g_fl_pending;

static void flusher_main(void *arg);

/* The quit (k_shutdown_run, k_stopping set): the flusher leaves its wait at
 * once rather than within a second, for kplat_join_services. A broadcast
 * needs no k_lock, which the quit may not get. */
static void fl_wake(void *arg)
{
    (void)arg;
    kcond_broadcast(&g_fcv);
}

/* (None starts once the loader is quitting: the final save has flushed
 * everything, and a service thread started after kplat_join_services would
 * outlive the NRO's code on the console.) */
static void fl_start(void)
{
    if (g_fl_started || k_stopping)
        return;
    g_fl_started = 1;
    kcond_init(&g_fcv);
    kplat_service_thread(flusher_main, NULL);
    k_on_shutdown(fl_wake, NULL);
}

void shm_set_owner(shmobj *o, const shm_owner_ops *ops, void *owner)
{
    int listed = o->ops && o->ops->flush;
    if (listed) {
        if (o->fprev)
            o->fprev->fnext = o->fnext;
        else
            g_files = o->fnext;
        if (o->fnext)
            o->fnext->fprev = o->fprev;
        o->fnext = o->fprev = NULL;
    }
    o->ops = ops;
    o->owner = owner;
    o->pending = 0;
    if (ops && ops->flush) {
        o->fprev = NULL;
        o->fnext = g_files;
        if (g_files)
            g_files->fprev = o;
        g_files = o;
        if (o->nmaps_w)
            fl_start();
    }
}

void shm_put(shmobj *o)
{
    if (!o || --o->refs > 0)
        return;
    if (o->ops)
        shm_set_owner(o, NULL, NULL);
    if (o->soft_len)
        be_pages_soft(o, NULL, 0);
    ext_remove(o, 0, (uint64_t)-1 & ~(uint64_t)(PG - 1), 1);
    for (mrange *m = o->maps, *n; m; m = n) {
        n = m->next;
        free(m);
    }
    free(o);
}

void shm_flush(shmobj *o, int why)
{
    if (!o->ops || !o->ops->flush)
        return;
    shm_get(o);   /* (the flush may let k_lock go) */
    o->pending = 0;
    o->ops->flush(o->owner, o, why);
    shm_put(o);
}

int shm_load(shmobj *o, uint64_t off, size_t len, int maywrite)
{
    return o->ops && o->ops->load ? o->ops->load(o->owner, o, off, len, maywrite) : 0;
}

void shm_flush_later(shmobj *o)
{
    if (!o->ops || !o->ops->flush)
        return;
    fl_start();
    o->pending = 1;
    g_fl_pending = 1;
    if (g_fl_started)
        kcond_broadcast(&g_fcv);
}

/* The owners' flushes: of the objects with work left for later, and (scan:
 * the 30 s scan) of those with writable mappings. Each is held while its
 * flush runs, which may let k_lock go: the list may change meanwhile, so it
 * is copied first. sync() and the quit flush every one, as themselves: work
 * a write-back that stopped part-way left, or one the flusher has under way
 * (hostfs's final save takes it over), is theirs too. Once the quit is past
 * its final save (k_stopping) the flusher's are left out: that save flushed
 * everything, and kplat_join_services waits for the flusher. */
static void run_flushes(int scan)
{
    g_fl_pending = 0;
    size_t n = 0, cap = 0;
    shmobj **v = NULL;
    for (shmobj *o = g_files; o; o = o->fnext) {
        if (!o->pending && !(scan && o->nmaps_w) && scan != SHM_FLUSH_QUIT)
            continue;
        if (n == cap) {
            size_t c = cap ? cap * 2 : 32;
            shmobj **w = realloc(v, c * sizeof(*w));
            if (!w) {
                g_fl_pending = 1;   /* the rest next time */
                break;
            }
            v = w;
            cap = c;
        }
        shm_get(o);
        v[n++] = o;
    }
    for (size_t i = 0; i < n; i++) {
        shmobj *o = v[i];
        int why = o->pending && scan != SHM_FLUSH_QUIT ? SHM_FLUSH_UNMAP : scan;
        o->pending = 0;
        if (o->ops && o->ops->flush && (!k_stopping || scan == SHM_FLUSH_QUIT))
            o->ops->flush(o->owner, o, why);
        shm_put(o);
    }
    free(v);
}

void shm_flush_all(int why) { run_flushes(why); }

/* A service thread: work left for later, and every 30 s the files mapped
 * writable (stores through mappings say nothing). Started with the first
 * writable mapping of a file; ends with the loader. */
static void flusher_main(void *arg)
{
    (void)arg;
    ao_lock(&k_lock);
    uint64_t next = k_now_ns() + SCAN_NS;
    while (!k_stopping) {
        uint64_t now = k_now_ns();
        /* (Nothing once the quit gave up on the programs: the final save
         * comes, and flushes everything.) */
        if (!k_frozen && (g_fl_pending || now >= next)) {
            int scan = now >= next;
            if (scan)
                next = now + SCAN_NS;
            run_flushes(scan ? SHM_FLUSH_SCAN : 0);
            continue;
        }
        kcond_wait(&g_fcv, 1000000000LL);
    }
    ao_unlock(&k_lock);
}

/* ---- mapping counts ----------------------------------------------------------------- */

void shm_map_ref(shmobj *o, uint64_t off, size_t len, int n, int nw)
{
    if (!n && !nw)
        return;
    mrange *m;
    for (m = o->maps; m && (m->off != off || m->len != len); m = m->next)
        ;
    if (!m) {
        m = calloc(1, sizeof(*m));
        if (!m) {
            /* (A count lost: F_SEAL_WRITE may come too early, a removed
             * SysV segment go while attached. Memory is that short.) */
            klog("shm: %s: no memory to count a mapping", o->name);
            return;
        }
        m->off = off;
        m->len = len;
        m->next = o->maps;
        o->maps = m;
    }
    m->n += n;
    m->nw += nw;
    o->nmaps += n;
    o->nmaps_w += nw;
    if (nw > 0) {
        /* (Stores through it are for the owner to look for: shm_take_wspan.) */
        if (o->wlo >= o->whi || off < o->wlo)
            o->wlo = off;
        if (off + len > o->whi)
            o->whi = off + len;
    }
    if (nw && o->ops && o->ops->flush)
        fl_start();
    soft_update(o);
}

void shm_take_wspan(shmobj *o, uint64_t *lo, uint64_t *hi)
{
    *lo = o->wlo;
    *hi = o->whi;
    /* From now on: what the writable mappings there are now show. */
    o->wlo = o->whi = 0;
    for (mrange *m = o->maps; m; m = m->next)
        if (m->nw > 0) {
            if (o->wlo >= o->whi || m->off < o->wlo)
                o->wlo = m->off;
            if (m->off + m->len > o->whi)
                o->whi = m->off + m->len;
        }
}

void shm_map_unref(shmobj *o, uint64_t off, size_t len, int n, int nw)
{
    if (!n && !nw)
        return;
    mrange **pp, *m;
    for (pp = &o->maps; (m = *pp) && (m->off != off || m->len != len); pp = &m->next)
        ;
    if (!m || m->n < n || m->nw < nw) {
        if (!o->told++)
            klog("shm: %s: mapping count of %#llx+%#zx below zero", o->name, (unsigned long long)off, len);
        if (!m)
            return;
        if (n > m->n)
            n = m->n;
        if (nw > m->nw)
            nw = m->nw;
    }
    m->n -= n;
    m->nw -= nw;
    o->nmaps -= n;
    o->nmaps_w -= nw;
    if (m->n <= 0) {
        o->nmaps_w -= m->nw;
        *pp = m->next;
        free(m);
        if (off + len > PGUP(o->size))
            trim_past_end(o);   /* (pages it made past the end) */
    }
    soft_update(o);
    /* The last mapping that may write went: stores through it are for the
     * owner to look at (soon: this may be in the middle of an munmap). */
    if (nw && !o->nmaps_w)
        shm_flush_later(o);
    if (n && !o->nmaps && o->ops && o->ops->unmapped)
        o->ops->unmapped(o->owner, o);
}

int shm_path(shmobj *o, char *buf, size_t len)
{
    if (o->kind == SHM_FILE && o->ops && o->ops->path) {
        int r = o->ops->path(o->owner, buf, len);
        if (r >= 0)
            return r;
    }
    int r = snprintf(buf, len, o->kind == SHM_FILE ? "/%s" : "/%s (deleted)", o->name);
    return r < 0 ? 0 : (size_t)r >= len ? (int)len - 1 : r;
}

/* ---- memfd ---------------------------------------------------------------------- */

typedef struct {
    vnode vn;
    shmobj *o;
    uint32_t uid, gid;
    int64_t atime, mtime, ctime;
    char link[272];   /* "memfd:NAME (deleted)", as /proc/self/fd shows it */
} mfnode;

#define MF(v) ((mfnode *)(v)->priv)

static int64_t now_s(void) { return (int64_t)(k_realtime_ns() / 1000000000ULL); }

static long mf_pread(vnode *v, void *buf, size_t len, uint64_t off) { return shm_pread(MF(v)->o, buf, len, off); }

static long mf_pwrite(vnode *v, const void *buf, size_t len, uint64_t off)
{
    long r = shm_pwrite(MF(v)->o, buf, len, off);
    if (r > 0)
        MF(v)->mtime = MF(v)->ctime = now_s();
    return r;
}

static int mf_truncate(vnode *v, uint64_t len)
{
    int r = shm_truncate(MF(v)->o, len);
    if (!r)
        MF(v)->mtime = MF(v)->ctime = now_s();
    return r;
}

static void mf_getattr(vnode *v, lx_stat *st)
{
    mfnode *m = MF(v);
    st->st_dev = v->dev;
    st->st_ino = v->ino;
    st->st_mode = v->mode;
    st->st_nlink = 0;   /* no name: an unlinked tmpfs file, as Linux's */
    st->st_uid = m->uid;
    st->st_gid = m->gid;
    st->st_size = (int64_t)m->o->size;
    st->st_blksize = 4096;
    st->st_blocks = (int64_t)(shm_size_bytes(m->o) / 512);   /* (not the pages a mapping past the end shows) */
    st->st_atime_ = m->atime;
    st->st_mtime_ = m->mtime;
    st->st_ctime_ = m->ctime;
}

static int mf_setattr(vnode *v, int what, uint32_t mode, uint32_t uid, uint32_t gid, const lx_timespec *t)
{
    mfnode *m = MF(v);
    if (what & SETATTR_MODE) {
        if ((m->o->seals & LX_F_SEAL_EXEC) && ((mode ^ v->mode) & 0111))
            return -LX_EPERM;
        v->mode = (v->mode & LX_S_IFMT) | (mode & 07777);
    }
    if (what & SETATTR_OWNER) {
        if (uid != (uint32_t)-1)
            m->uid = uid;
        if (gid != (uint32_t)-1)
            m->gid = gid;
    }
    if (what & SETATTR_TIMES) {
        const int64_t omit = (1L << 30) - 2;   /* UTIME_OMIT */
        if (t[0].tv_nsec != omit)
            m->atime = t[0].tv_sec;
        if (t[1].tv_nsec != omit)
            m->mtime = t[1].tv_sec;
    }
    m->ctime = now_s();
    return 0;
}

static void mf_release(vnode *v)
{
    mfnode *m = MF(v);
    shm_put(m->o);
    free(m);
}

/* No directory: vfs_path_of makes it "/" and the name, Linux's text. */
static vnode *mf_parent(vnode *v)
{
    (void)v;
    return NULL;
}

static const char *mf_name(vnode *v) { return MF(v)->link; }

static const vops memfd_vops = {
    .pread = mf_pread,
    .pwrite = mf_pwrite,
    .truncate = mf_truncate,
    .getattr = mf_getattr,
    .setattr = mf_setattr,
    .release = mf_release,
    .parent = mf_parent,
    .name = mf_name,
};

shmobj *shm_of_memfd(vnode *vn) { return vn && vn->ops == &memfd_vops ? MF(vn)->o : NULL; }

shmobj *shm_of_file(vnode *vn)
{
    if (!vn || !LX_S_ISREG(vn->mode))
        return NULL;
    if (vn->ops == &memfd_vops)
        return MF(vn)->o;
    if (rootfs_is(vn))
        return rootfs_pagecache(vn, 1);
    if (hostfs_is && hostfs_is(vn))
        return hostfs_pagecache(vn, 1);
    return NULL;
}

#define MFD_CLOEXEC 1u
#define MFD_ALLOW_SEALING 2u
#define MFD_HUGETLB 4u
#define MFD_NOEXEC_SEAL 8u
#define MFD_EXEC 0x10u
#define MFD_HUGE_MASK (0x3fu << 26)

long sys_memfd_create(task *T, uint64_t uname, unsigned flags)
{
    unsigned all = MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_HUGETLB | MFD_NOEXEC_SEAL | MFD_EXEC;
    if (flags & ~(all | ((flags & MFD_HUGETLB) ? MFD_HUGE_MASK : 0)))
        return -LX_EINVAL;
    if ((flags & MFD_NOEXEC_SEAL) && (flags & MFD_EXEC))
        return -LX_EINVAL;
    if (flags & MFD_HUGETLB)
        return -LX_EINVAL;   /* no hugetlbfs here */
    char name[256];
    int l = strncpy_from_user(name, uname, 250);   /* 249 bytes at most, and the NUL */
    if (l == -LX_ENAMETOOLONG)
        return -LX_EINVAL;
    if (l < 0)
        return l;
    char oname[264];
    snprintf(oname, sizeof(oname), "memfd:%s", name);
    shmobj *o = shm_new(SHM_MEMFD, oname);
    mfnode *m = calloc(1, sizeof(*m));
    kfile *f = o && m ? kfile_new(&vnode_fops, LX_O_RDWR | LX_O_LARGEFILE) : NULL;
    if (!f) {
        free(o);
        free(m);
        return -LX_ENOMEM;
    }
    /* Seals: none may be added without MFD_ALLOW_SEALING; MFD_NOEXEC_SEAL
     * allows them and seals the mode's x bits. */
    if (!(flags & (MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL)))
        o->seals = LX_F_SEAL_SEAL;
    if (flags & MFD_NOEXEC_SEAL)
        o->seals |= LX_F_SEAL_EXEC;
    m->o = o;
    m->uid = T->cred.fsuid;
    m->gid = T->cred.fsgid;
    m->atime = m->mtime = m->ctime = now_s();
    snprintf(m->link, sizeof(m->link), "%.255s (deleted)", oname);
    m->vn.refs = 1;
    m->vn.mode = LX_S_IFREG | ((flags & MFD_NOEXEC_SEAL) ? 0666 : 0777);
    m->vn.ino = o->ino;
    m->vn.dev = o->dev;
    m->vn.ops = &memfd_vops;
    m->vn.priv = m;
    f->vn = &m->vn;
    snprintf(f->path, sizeof(f->path), "/%.200s", m->link);
    return fd_install(T, f, 0, flags & MFD_CLOEXEC);
}

long shm_fcntl_seals(kfile *f, int cmd, uint64_t arg)
{
    shmobj *o = shm_of_memfd(f->vn);
    if (cmd == LX_F_GET_SEALS)
        return o ? (long)o->seals : -LX_EINVAL;
    /* As Linux: write access first, then the bits, then whether the file
     * takes seals at all (ext4's and the like: EINVAL). */
    if ((f->flags & LX_O_ACCMODE) == LX_O_RDONLY || (f->flags & LX_O_PATH))
        return -LX_EPERM;
    uint32_t s = (uint32_t)arg;
    if (arg > 0xffffffffULL || (s & ~(uint32_t)0x3f))
        return -LX_EINVAL;
    if (!o)
        return -LX_EINVAL;
    if (o->seals & LX_F_SEAL_SEAL)
        return -LX_EPERM;
    if ((s & LX_F_SEAL_WRITE) && !(o->seals & LX_F_SEAL_WRITE) && o->nmaps_w)
        return -LX_EBUSY;   /* a shared mapping may still write (glycin retries) */
    /* F_SEAL_EXEC on an executable memfd makes it W^X: no writes either
     * (added after the check above, as Linux does). */
    if ((s & LX_F_SEAL_EXEC) && (f->vn->mode & 0111))
        s |= LX_F_SEAL_SHRINK | LX_F_SEAL_GROW | LX_F_SEAL_WRITE | LX_F_SEAL_FUTURE_WRITE;
    o->seals |= s;
    soft_update(o);   /* (sealed against growth: no headroom) */
    return 0;
}

/* ---- fsync ---------------------------------------------------------------------------- */

void shm_fsync(task *T, int fd)
{
    kfile *f = fd_get(T, fd);
    if (!f)
        return;
    /* Only a page cache there is already: fsync makes none. */
    shmobj *o = NULL;
    if (f->vn && LX_S_ISREG(f->vn->mode))
        o = rootfs_is(f->vn) ? rootfs_pagecache(f->vn, 0)
          : hostfs_is && hostfs_is(f->vn) ? hostfs_pagecache(f->vn, 0) : NULL;
    if (o)
        shm_flush(o, SHM_FLUSH_SYNC);
    kfile_put(f);
}
