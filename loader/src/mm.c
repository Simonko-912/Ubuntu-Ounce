/* SPDX-License-Identifier: MIT
 *
 * Guest memory.
 *
 *   VMA_ANON    pages of the arena (heap memory), at the arena's own
 *               addresses: anonymous mappings and private copies of files.
 *   VMA_ALIAS   arena pages aliased at an address of our choosing in the
 *               image region (svcMapMemory): anonymous MAP_FIXED there.
 *   VMA_RESERVE address space in the image region, reserved, unmapped:
 *               ld.so's PROT_NONE reservation for a library.
 *   VMA_IMAGE   an ELF image mapped by image.c (code RX, data RW).
 *   VMA_SLACK   reserved address space before and after ld.so's
 *               reservation for a library, which ld.so does not know of:
 *               room for the library's stub islands (image.c), given back
 *               once the library is mapped, or with the reservation. It and
 *               the reservation's pieces carry a tag (vtag: where the
 *               reservation began), since ld.so's trimming of the ends to
 *               align the library separates them.
 *   VMA_ISLAND  an image's stub island (a chunk of the image, mapped and
 *               unmapped with it): the address space it holds.
 *   VMA_SHARED  pages of a shared memory object (shm.h), at their one home:
 *               MAP_SHARED mappings (anonymous, memfds, files' page caches,
 *               /dev/zero) and SysV attachments. The object holds the pages;
 *               the VMA, a reference and a count of the mappings of this mm
 *               that show them (the same pages mapped twice are one VMA with
 *               dup 2: they have one address), of which dupw may write. A
 *               fork child that maps its parent's pieces again counts them
 *               in fdup and fdupw, by its generation (fork children inside
 *               fork children), which its mm_restore undoes. Protection is
 *               only recorded: the pages stay read-write, other processes
 *               may show them writable. Fork snapshots leave them out (the
 *               child's stores stay, as Linux's).
 *
 * ld.so maps a library as: an anonymous PROT_NONE reservation, the whole
 * file at its start (with the first segment's protection), then each later
 * segment MAP_FIXED, the .bss MAP_FIXED, and mprotect for gaps and RELRO.
 * The first file mapping of an ELF by ld.so maps the whole image at once
 * (image.c); what ld.so does to it afterwards is checked and accepted.
 * Linux's partial operations on an image (RELRO made read-only) are not
 * reproduced: those pages stay as they are.
 */
#include "kernel.h"
#include "backend.h"
#include "hooks.h"
#include "ao_elf.h"
#include "shm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PG AO_PAGE
#define PGUP(x) (((uint64_t)(x) + PG - 1) & ~(uint64_t)(PG - 1))
#define PGDOWN(x) ((uint64_t)(x) & ~(uint64_t)(PG - 1))
#define VMA_ALIAS 4
#define VMA_SLACK 6
#define VMA_ISLAND 7
#define VMA_SHARED 8   /* (9 is the GPU's VMA_GPU, 10 VMA_JIT's) */
#define ORPHAN_TAG 1   /* the tag of an island whose image is gone (released after the loop that saw it) */
/* Fork children inside fork children that each map the same piece of an
 * ancestor's again: this deep at most (a deeper one's mmap is ENOMEM). */
#define FDUP_DEPTH 4

/* Address space kept on each side of an image for its stub islands
 * (image.c). The most a library needed was 2.3% of its code (libglycin,
 * Rust; libLLVM 0.4%); a sixteenth of the span, at least 256 KiB and at most
 * 16 MiB, in whole units of align (64 KiB at least: ld.so aligns most
 * libraries so), leaves room to spare. What the islands do not take goes
 * back once the image is mapped. */
size_t mm_island_slack(size_t span, size_t align)
{
    if (align < 0x10000)
        align = 0x10000;
    size_t s = span / 16;
    if (s < ((size_t)256 << 10))
        s = (size_t)256 << 10;
    if (s > ((size_t)16 << 20))
        s = (size_t)16 << 20;
    return (s + align - 1) & ~(align - 1);
}

typedef struct vma_x {
    vma v;
    void *src;      /* VMA_ALIAS: the arena pages */
    uint32_t gen;   /* the mm's generation when it was made (fork snapshots) */
    /* VMA_SHARED: the object and its offset at v.start; the mappings of this
     * mm that show the pages (dup, dupw may write), those of them a fork
     * child made of its parent's piece (fdup, fdupw), and whether they came
     * from shmat. */
    shmobj *obj;
    uint64_t off;
    uint16_t dup, dupw, fdup, fdupw;
    uint8_t sysv;
    /* fdup and fdupw by the fork child that made them (its generation,
     * fork_child_gen), the innermost last: a child's mm_restore and munmap
     * undo its own, never those of an outer child that still maps the
     * piece. */
    uint8_t nfd;
    struct fdup_gen {
        uint32_t gen;
        uint16_t n, nw;
    } fd[FDUP_DEPTH];
} vma_x;

#define X(v) ((vma_x *)(v))

static vma *vma_new(uintptr_t start, uintptr_t end, int kind, int prot)
{
    vma_x *x = calloc(1, sizeof(*x));
    x->v.start = start;
    x->v.end = end;
    x->v.kind = (uint8_t)kind;
    x->v.prot = (uint8_t)prot;
    return &x->v;
}

static void *vsrc(vma *v) { return ((vma_x *)v)->src; }
static uintptr_t vtag(vma *v) { return (uintptr_t)((vma_x *)v)->src; }   /* VMA_RESERVE, VMA_SLACK */
static uint32_t fork_child_gen(mm *m);
static uint32_t vgen(vma *v) { return ((vma_x *)v)->gen; }
static void set_vsrc(vma *v, void *s) { ((vma_x *)v)->src = s; }

static void vma_link(mm *m, vma *n)
{
    if (!((vma_x *)n)->gen)
        ((vma_x *)n)->gen = m->gen + 1;
    vma **p = &m->list;
    while (*p && (*p)->start < n->start)
        p = &(*p)->next;
    n->next = *p;
    *p = n;
}

static void vma_unlink(mm *m, vma *n)
{
    for (vma **p = &m->list; *p; p = &(*p)->next)
        if (*p == n) {
            *p = n->next;
            return;
        }
}

static vma *vma_find(mm *m, uintptr_t a)
{
    for (vma *v = m->list; v; v = v->next)
        if (a >= v->start && a < v->end)
            return v;
    return NULL;
}

/* Splits v at a (v->start < a < v->end); returns the upper part. */
static vma *vma_split(mm *m, vma *v, uintptr_t a)
{
    vma *u = vma_new(a, v->end, v->kind, v->prot);
    ((vma_x *)u)->gen = vgen(v);
    if (v->kind == VMA_ALIAS)
        set_vsrc(u, (uint8_t *)vsrc(v) + (a - v->start));
    else if (v->kind == VMA_RESERVE || v->kind == VMA_SLACK)
        set_vsrc(u, vsrc(v));   /* the tag */
    else if (v->kind == VMA_SHARED && X(v)->obj) {
        /* Both halves show the pages as often as the whole did: the counts
         * follow the pieces ([s, e) becomes [s, a) and [a, e)). */
        vma_x *x = X(v), *y = X(u);
        int n = x->dup + x->fdup, nw = x->dupw + x->fdupw;
        y->obj = x->obj;
        y->off = x->off + (a - v->start);
        y->dup = x->dup;
        y->dupw = x->dupw;
        y->fdup = x->fdup;
        y->fdupw = x->fdupw;
        y->sysv = x->sysv;
        y->nfd = x->nfd;
        memcpy(y->fd, x->fd, sizeof(y->fd));
        shm_get(y->obj);
        shm_map_ref(x->obj, x->off, a - v->start, n, nw);
        shm_map_ref(x->obj, y->off, v->end - a, n, nw);
        shm_map_unref(x->obj, x->off, v->end - v->start, n, nw);
    }
    v->end = a;
    vma_link(m, u);
    return u;
}

static int be_prot(int lx)
{
    if (!(lx & (LX_PROT_READ | LX_PROT_WRITE)))
        return BE_PROT_NONE;
    return (lx & LX_PROT_WRITE) ? BE_PROT_RW : BE_PROT_R;
}

mm *mm_new(void)
{
    mm *m = calloc(1, sizeof(*m));
    return m;
}

/* Releases what v holds, for [a, b) within it. */
static void release_range(mm *m, vma *v, uintptr_t a, uintptr_t b)
{
    switch (v->kind) {
    case VMA_ANON:
        if (be_prot(v->prot) != BE_PROT_RW)
            be_pages_protect((void *)a, b - a, BE_PROT_RW);
        be_pages_free((void *)a, b - a);
        break;
    case VMA_ALIAS: {
        /* If the unmap fails, the pages and the addresses stay taken: the
         * arena must not hand out pages a mapping still shows. */
        void *src = (uint8_t *)vsrc(v) + (a - v->start);
        int rc = be_unmap_data((void *)a, src, b - a);
        if (rc) {
            klog("mm: %#lx-%#lx would not unmap (%#x); its pages stay out of use", (unsigned long)a,
                 (unsigned long)b, (unsigned)rc);
            break;
        }
        be_pages_free(src, b - a);
        be_span_release((void *)a, b - a);
        break;
    }
    case VMA_RESERVE:
    case VMA_SLACK:
    case VMA_ISLAND:   /* (its chunk goes with its image) */
        be_span_release((void *)a, b - a);
        break;
    case VMA_SHARED: {
        /* The pages are the object's: only the mappings go (a whole piece:
         * callers split first). */
        shmobj *o = X(v)->obj;
        X(v)->obj = NULL;
        if (o) {
            shm_map_unref(o, X(v)->off, v->end - v->start, X(v)->dup + X(v)->fdup, X(v)->dupw + X(v)->fdupw);
            shm_put(o);
        }
        (void)a;
        (void)b;
        break;
    }
    case VMA_IMAGE:
        if (a == v->start && b == v->end && v->img) {
            for (int i = 0; i < m->nimages; i++)
                if (m->images[i] == v->img) {
                    m->images[i] = m->images[--m->nimages];
                    break;
                }
            if (m->interp == v->img)
                m->interp = NULL;
            ao_image_unmap(v->img);   /* its islands' chunks too */
            /* Its islands' address space goes after the loop that is
             * releasing this (none may be freed under it): orphans. */
            for (vma *o = m->list; o; o = o->next)
                if (o->kind == VMA_ISLAND && o->img == v->img) {
                    o->kind = VMA_SLACK;
                    o->img = NULL;
                    set_vsrc(o, (void *)ORPHAN_TAG);
                }
            free(v->img);
            v->img = NULL;
            be_span_release((void *)a, b - a);
        }
        break;
    }
}

void mm_destroy(mm *m)
{
    if (!m)
        return;
    /* Every way a program's memory goes (it ended, it ran execve, the quit)
     * comes here, once no thread of it runs any more: what it left on the
     * GPU goes to the GPU thread first (gpu_nx.c). */
    gpu_mm_destroy(m);
    /* Each VMA leaves the list before it is released: release_range may
     * walk the list (an image's islands). */
    vma *v;
    while ((v = m->list)) {
        m->list = v->next;
        release_range(m, v, v->start, v->end);
        free(v);
    }
    free(m);
}

/* Releases every VMA_SLACK with this tag. */
static void release_slack(mm *m, uintptr_t tag)
{
    for (vma *v = m->list, *next; v; v = next) {
        next = v->next;
        if (v->kind == VMA_SLACK && vtag(v) == tag) {
            release_range(m, v, v->start, v->end);
            vma_unlink(m, v);
            free(v);
        }
    }
}

/* img's stub islands (image.c) become VMA_ISLAND: carved out of the slack
 * that holds them, or (exec.c's own reservations) new. */
void mm_add_islands(mm *m, ao_image *img)
{
    for (int k = 0; k < 2; k++) {
        uintptr_t a = img->isl_lo[k], b = img->isl_hi[k];
        if (a >= b)
            continue;
        vma *v = vma_find(m, a);
        if (v && v->kind == VMA_SLACK && b <= v->end) {
            if (v->start < a)
                v = vma_split(m, v, a);
            if (b < v->end)
                vma_split(m, v, b);
            v->kind = VMA_ISLAND;
            v->prot = LX_PROT_READ | LX_PROT_EXEC;
            v->img = img;
        } else {
            vma *u = vma_new(a, b, VMA_ISLAND, LX_PROT_READ | LX_PROT_EXEC);
            u->img = img;
            vma_link(m, u);
        }
    }
}

int mm_add_image(mm *m, ao_image *img)
{
    if (m->nimages == K_MAX_IMAGES)
        return -1;
    m->images[m->nimages++] = img;
    return 0;
}

ao_image *mm_image_at(mm *m, uint64_t addr)
{
    for (int i = 0; i < m->nimages; i++)
        if (addr >= m->images[i]->lo && addr < m->images[i]->hi)
            return m->images[i];
    return NULL;
}

int mm_insert_image(mm *m, ao_image *img, uintptr_t start, uintptr_t end)
{
    vma *v = vma_new(start, end, VMA_IMAGE, LX_PROT_READ | LX_PROT_EXEC);
    v->img = img;
    vma_link(m, v);
    return mm_add_image(m, img);
}

uintptr_t mm_anon(mm *m, size_t len, int prot)
{
    len = PGUP(len);
    void *p = be_pages_alloc(len);
    if (!p)
        return 0;
    if (be_prot(prot) != BE_PROT_RW)
        be_pages_protect(p, len, be_prot(prot));
    vma_link(m, vma_new((uintptr_t)p, (uintptr_t)p + len, VMA_ANON, prot));
    return (uintptr_t)p;
}

/* Is [a, b) inside one VMA of the given kind (NULL if not)? */
static vma *covered_by(mm *m, uintptr_t a, uintptr_t b, int kind)
{
    vma *v = vma_find(m, a);
    return v && v->kind == kind && b <= v->end ? v : NULL;
}

/* Maps an ELF image from a file, at addr (fixed, inside a reservation) or
 * at a new place. Returns the address of its first page. */
static long map_image(task *t, mm *m, uintptr_t addr, size_t len, int fixed, vnode *vn, const char *name)
{
    uint8_t *data;
    size_t size;
    int rc = vfs_readfile(vn, &data, &size);
    if (rc)
        return rc;
    char err[200];
    ao_layout lay;
    if (ao_image_layout(data, size, &lay, err, sizeof(err))) {
        free(data);
        klog("mmap: %s: %s", name, err);
        return -LX_ENOEXEC;
    }
    size_t span = lay.vhi - lay.vlo;
    if (len < span) {
        /* Not the whole image: map just a copy, as data. */
        free(data);
        return 1;
    }
    uintptr_t lo, s0 = 0, tag = 0;
    size_t slack = 0;
    vma *res = NULL;
    ao_island_space space = {0, 0, 0, 0};
    if (fixed) {
        res = covered_by(m, addr, addr + span, VMA_RESERVE);
        if (!res) {
            free(data);
            klog("mmap: %s: MAP_FIXED at %#lx outside a reservation", name, (unsigned long)addr);
            return -LX_ENOMEM;
        }
        lo = addr;
        /* Room for stub islands: the reservation's slack (mm_mmap). */
        tag = vtag(res);
        for (vma *v = m->list; v; v = v->next)
            if (v->kind == VMA_SLACK && vtag(v) == tag) {
                if (v->end <= lo) {
                    space.before_lo = v->start;
                    space.before_hi = v->end;
                } else if (v->start >= lo + span && !space.after_hi) {
                    space.after_lo = v->start;
                    space.after_hi = v->end;
                }
            }
    } else {
        size_t al = lay.align > 0x10000 ? lay.align : 0x10000;
        slack = mm_island_slack(span, al);
        s0 = (uintptr_t)be_span_reserve(slack + span + slack, al);
        if (!s0) {
            free(data);
            return -LX_ENOMEM;
        }
        lo = s0 + slack;
        space = (ao_island_space){s0, lo, lo + span, lo + span + slack};
    }
    ao_image *img = calloc(1, sizeof(*img));
    if (!img || ao_image_map(img, data, size, lo - lay.vlo, &space, name, err, sizeof(err))) {
        klog("mmap: %s: %s", name, img ? err : "out of memory");
        free(img);
        free(data);
        if (!fixed)
            be_span_release((void *)s0, slack + span + slack);
        return -LX_ENOMEM;
    }
    free(data);
    uintptr_t hi = lo + span;
    if (res) {
        /* The reservation keeps what is left on either side of the image;
         * the islands take what they need of the slack, the rest goes. */
        if (res->start < lo)
            res = vma_split(m, res, lo);
        if (hi < res->end)
            vma_split(m, res, hi);
        vma_unlink(m, res);
        free(res);
        mm_add_islands(m, img);
        release_slack(m, tag);
    } else {
        uintptr_t b_end = img->isl_hi[0] > img->isl_lo[0] ? img->isl_lo[0] : lo;
        if (b_end > s0)
            be_span_release((void *)s0, b_end - s0);
        uintptr_t a_beg = img->isl_hi[1] > img->isl_lo[1] ? img->isl_hi[1] : hi;
        if (hi + slack > a_beg)
            be_span_release((void *)a_beg, hi + slack - a_beg);
        mm_add_islands(m, img);
    }
    vma *v = vma_new(lo, hi, VMA_IMAGE, LX_PROT_READ | LX_PROT_EXEC);
    v->img = img;
    vma_link(m, v);
    mm_add_image(m, img);
    if (k_trace && img->n_shared)
        klog("image %s at %#lx (%u svc stubs; its %u traps share %u stubs)", name, (unsigned long)img->base,
             img->n_svc, img->n_shared, img->n_trap_stubs);
    else if (k_trace)
        klog("image %s at %#lx (%u svc, %u trap stubs)", name, (unsigned long)img->base, img->n_svc, img->n_trap);
    (void)t;
    return (long)lo;
}

static int is_elf(vnode *vn)
{
    uint8_t h[4];
    return vn->ops->pread && vn->ops->pread(vn, h, 4, 0) == 4 && !memcmp(h, "\177ELF", 4);
}

/* ---- shared memory (shm.h) ---------------------------------------------------- */

/* One more mapping of o's pages [off, off + len), which live at base: the
 * pieces of this mm that show them already count it (the same pages have one
 * address), the gaps become pieces. A fork child's mapping of its parent's
 * piece is counted apart (fdup), for mm_restore to undo. */

/* x's fdup made by fork child gen: one more (w: it may write). The caller
 * checked that there is room (fd_room). */
static void fd_add(vma_x *x, uint32_t gen, uint16_t w)
{
    if (!x->nfd || x->fd[x->nfd - 1].gen != gen)
        x->fd[x->nfd++] = (struct fdup_gen){gen, 0, 0};
    x->fd[x->nfd - 1].n++;
    x->fd[x->nfd - 1].nw += w;
    x->fdup++;
    x->fdupw += w;
}

static int fd_room(const vma_x *x, uint32_t gen)
{
    return x->nfd < FDUP_DEPTH || x->fd[x->nfd - 1].gen == gen;
}

/* Fork child gen's mappings of x (and of children inside it, which are
 * done): their counts (*n, *nw) leave x. */
static void fd_undo(vma_x *x, uint32_t gen, int *n, int *nw)
{
    *n = *nw = 0;
    while (x->nfd && x->fd[x->nfd - 1].gen >= gen) {
        x->nfd--;
        *n += x->fd[x->nfd].n;
        *nw += x->fd[x->nfd].nw;
    }
    x->fdup -= (uint16_t)*n;
    x->fdupw -= (uint16_t)*nw;
}

static long shared_insert(mm *m, shmobj *o, uintptr_t base, size_t len, uint64_t off, int prot, int maywrite,
                          int sysv)
{
    uint32_t kb = fork_child_gen(m);
    uint16_t w = maywrite ? 1 : 0;
    uintptr_t a = base, end = base + len;
    if (kb)
        for (vma *v = m->list; v && v->start < end; v = v->next)
            if (v->end > base && v->kind == VMA_SHARED && vgen(v) < kb && !fd_room(X(v), kb)) {
                klog("mmap: %s: fork children %d deep each map their parent's pages again", shm_name(o),
                     FDUP_DEPTH + 1);
                return -LX_ENOMEM;
            }
    while (a < end) {
        vma *v = vma_find(m, a);
        if (v) {
            /* (Only o's own pieces can be where o's pages are.) */
            if (v->kind != VMA_SHARED || X(v)->obj != o || X(v)->off + (a - v->start) != off + (a - base) ||
                X(v)->dup + X(v)->fdup >= 0xfffe) {
                klog("mmap: the pages of %s at %#lx are another mapping's", shm_name(o), (unsigned long)a);
                return -LX_ENOMEM;
            }
            if (v->start < a)
                v = vma_split(m, v, a);
            if (end < v->end)
                vma_split(m, v, end);
            if (kb && vgen(v) < kb) {
                fd_add(X(v), kb, w);
            } else {
                X(v)->dup++;
                X(v)->dupw += w;
                X(v)->sysv |= (uint8_t)sysv;
                v->prot |= (uint8_t)prot;   /* one piece, one protection: the more open one */
            }
            shm_map_ref(o, X(v)->off, v->end - v->start, 1, w);
            a = v->end;
            continue;
        }
        uintptr_t b = end;
        for (vma *n = m->list; n; n = n->next)
            if (n->start > a && n->start < b)
                b = n->start;
        vma *nv = vma_new(a, b, VMA_SHARED, prot);
        X(nv)->obj = o;
        X(nv)->off = off + (a - base);
        X(nv)->dup = 1;
        X(nv)->dupw = w;
        X(nv)->sysv = (uint8_t)sysv;
        shm_get(o);
        shm_map_ref(o, X(nv)->off, b - a, 1, w);
        vma_link(m, nv);
        a = b;
    }
    return 0;
}

static long map_object(mm *m, shmobj *o, uintptr_t addr, size_t len, int prot, int fixed, uint64_t off,
                       int maywrite, int sysv)
{
    uintptr_t base, end = addr + len;
    long r;
    if (!fixed) {
        r = shm_map_base(o, off, len, &base);
        if (!r)
            r = shared_insert(m, o, base, len, off, prot, maywrite, sysv);
        return r ? r : (long)base;
    }
    int busy = 0;
    for (vma *v = m->list; v && v->start < end; v = v->next)
        busy |= v->end > addr;
    if (busy && fixed == 2)
        return -LX_EEXIST;
    /* Where the pages are, or can go (next to mapped ones, onto free arena
     * pages). Then only o's own pieces can be there, which MAP_FIXED
     * replaces: one mapping of them goes, the new one comes. */
    if (!shm_place(o, off, len, addr, 0)) {
        if (busy)
            mm_munmap(m, addr, len);
        r = shared_insert(m, o, addr, len, off, prot, maywrite, sysv);
        return r ? r : (long)addr;
    }
    /* Anonymous memory of this mm, which MAP_FIXED gives up: its pages
     * become o's, while no mapping shows o's (and not a parent's, in a fork
     * child: the parent gets its memory back as it was). */
    vma *v = covered_by(m, addr, end, VMA_ANON);
    uint32_t kb = fork_child_gen(m);
    if (v && !(kb && vgen(v) < kb) && !shm_mapped(o, off, len)) {
        int was = v->prot;
        if (be_prot(was) != BE_PROT_RW && be_pages_protect((void *)addr, len, BE_PROT_RW))
            return -LX_ENOMEM;
        if (v->start < addr)
            v = vma_split(m, v, addr);
        if (end < v->end)
            vma_split(m, v, end);
        v->prot = LX_PROT_READ | LX_PROT_WRITE;
        r = shm_place(o, off, len, addr, 1);
        if (r) {
            if (be_prot(was) != BE_PROT_RW)
                be_pages_protect((void *)addr, len, be_prot(was));
            v->prot = (uint8_t)was;
            return r;
        }
        v->kind = VMA_SHARED;
        v->prot = (uint8_t)prot;
        X(v)->obj = o;
        X(v)->off = off;
        X(v)->dup = 1;
        X(v)->dupw = maywrite ? 1 : 0;
        X(v)->sysv = (uint8_t)sysv;
        shm_get(o);
        shm_map_ref(o, off, len, 1, maywrite ? 1 : 0);
        return (long)addr;
    }
    static int told;
    if (!told++)
        klog("mmap: shared memory (%s) at %#lx, where its pages cannot be: one page has one address here "
             "(reported once)",
             shm_name(o), (unsigned long)addr);
    return -LX_EINVAL;
}

/* Maps o's [off, off + len) into t's memory: where its pages are (fixed 0),
 * or at addr (1: MAP_FIXED, 2: MAP_FIXED_NOREPLACE), where they are or can
 * be moved to. maywrite: the mapping could be made writable (F_SEAL_WRITE
 * waits for none); sysv: an attachment (shmdt). */
long mm_map_object(task *t, shmobj *o, uintptr_t addr, size_t len, int prot, int fixed, uint64_t off, int maywrite,
                   int sysv)
{
    len = PGUP(len);
    if (!len || (off & (PG - 1)) || off + len < off || (fixed && ((addr & (PG - 1)) || addr + len < addr)))
        return -LX_EINVAL;
    if (prot & LX_PROT_EXEC)
        return -LX_EACCES;   /* heap memory never becomes executable */
    if (shm_seals(o) & (LX_F_SEAL_WRITE | LX_F_SEAL_FUTURE_WRITE)) {
        if (prot & LX_PROT_WRITE)
            return -LX_EPERM;
        maywrite = 0;
    }
    shm_get(o);   /* (the caller's may be the only reference: each piece takes its own) */
    /* A file's pages there, read in when not yet: k_lock may go meanwhile
     * (hostfs reads the card as a read() does), and another thread of the
     * process may have run execve then. */
    mm *m = t->mm;
    long r = shm_load(o, off, len, maywrite);
    if (!r && t->mm != m)
        r = -LX_EINTR;
    if (!r)
        r = map_object(m, o, addr, len, prot, fixed, off, maywrite, sysv);
    shm_put(o);
    return r;
}

/* MAP_SHARED|MAP_ANONYMOUS, or of /dev/zero: an object of its own, which a
 * fork child shares with its parent (Linux's "/dev/zero (deleted)"). */
static long map_shared_anon(task *t, uintptr_t addr, size_t len, int prot, int fixed)
{
    shmobj *o = shm_new(SHM_ANON, "dev/zero");
    if (!o)
        return -LX_ENOMEM;
    long r = shm_truncate(o, len);
    if (!r)
        r = mm_map_object(t, o, addr, len, prot, fixed, 0, 1, 0);
    shm_put(o);
    return r;
}

/* shmdt: the attachment that starts at addr (one of them, when the same
 * pages are attached twice: they have one address). */
long mm_unmap_sysv(mm *m, uintptr_t addr, shmobj **obj)
{
    vma *v = vma_find(m, addr);
    if (!v || v->start != addr || v->kind != VMA_SHARED || !X(v)->sysv || !X(v)->obj)
        return -LX_EINVAL;
    shmobj *o = X(v)->obj;
    shm_get(o);
    *obj = o;
    uint64_t off = X(v)->off;
    uintptr_t end = addr;
    for (vma *w = v; w && w->start == end && w->kind == VMA_SHARED && X(w)->obj == o && X(w)->sysv &&
                     X(w)->off == off + (w->start - addr);
         w = w->next)
        end = w->end;
    return mm_munmap(m, addr, end - addr);
}

/* mremap of a shared mapping: smaller in place; bigger in place when the
 * pages after it are the object's or free; moved only while nothing else
 * shows its pages. old_size 0 (a second view of the same pages) and
 * MREMAP_FIXED cannot be done. */
static long mremap_shared(mm *m, vma *v, uintptr_t old, size_t olen, size_t nlen, int flags)
{
    shmobj *o = X(v)->obj;
    uint64_t off = X(v)->off + (old - v->start);
    if (!o || !nlen || (flags & (LX_MREMAP_FIXED | LX_MREMAP_DONTUNMAP)))
        return -LX_EINVAL;
    if (!olen)
        return -LX_ENOMEM;
    if (nlen > olen) {
        /* The file's pages it would grow over, read in first: k_lock may go
         * meanwhile (shm_load), so the mapping is looked for again. */
        shm_get(o);
        long lr = shm_load(o, off, nlen, X(v)->dupw + X(v)->fdupw > 0);
        v = vma_find(m, old);
        int same = v && v->kind == VMA_SHARED && X(v)->obj == o && X(v)->off + (old - v->start) == off;
        shm_put(o);
        if (lr)
            return -LX_ENOMEM;
        if (!same)
            return -LX_EFAULT;
    }
    for (uintptr_t a = old; a < old + olen;) {
        vma *w = vma_find(m, a);
        if (!w || w->kind != VMA_SHARED || X(w)->obj != o || X(w)->off + (a - w->start) != off + (a - old))
            return -LX_EFAULT;
        a = w->end;
    }
    if (nlen <= olen) {
        if (nlen < olen)
            mm_munmap(m, old + nlen, olen - nlen);
        return (long)old;
    }
    int prot = v->prot, maywrite = X(v)->dupw + X(v)->fdupw > 0, sysv = X(v)->sysv;
    uintptr_t base;
    long r;
    shm_get(o);
    uint32_t kb = fork_child_gen(m);
    if (!shm_map_base(o, off, nlen, &base) && base == old) {
        r = shared_insert(m, o, old + olen, nlen - olen, off + olen, prot, maywrite, sysv);
        r = r ? r : (long)old;
    } else if (!(flags & LX_MREMAP_MAYMOVE) || (kb && vgen(v) < kb)) {
        r = -LX_ENOMEM;   /* (a fork child does not move its parent's mapping) */
    } else {
        /* Its pages move when nothing else shows them: without this mapping,
         * shm_map_base finds them a new place, or fails and they stay. */
        mm_munmap(m, old, olen);
        if (!shm_map_base(o, off, nlen, &base) && !shared_insert(m, o, base, nlen, off, prot, maywrite, sysv)) {
            r = (long)base;
        } else {
            if (!shm_map_base(o, off, olen, &base))
                shared_insert(m, o, base, olen, off, prot, maywrite, sysv);
            r = -LX_ENOMEM;
        }
    }
    shm_put(o);
    return r;
}

/* Is v's memory read and written in place by the system calls, by its
 * recorded protection (anonymous memory, a device's, shared memory; the
 * GPU's VMA_GPU belongs here too)? */
static int vma_direct(const vma *v)
{
    return v->kind == VMA_ANON || v->kind == VMA_DEVICE || v->kind == VMA_SHARED;
}

static int is_dev_zero(kfile *f)
{
    if (!f->vn || (f->vn->mode & LX_S_IFMT) != LX_S_IFCHR)
        return 0;
    lx_stat st;
    vn_stat(f->vn, &st);
    return st.st_rdev == ((1 << 8) | 5);
}

/* The flags MAP_SHARED_VALIDATE accepts on a file here: Linux's legacy set
 * (MAP_SYNC is for DAX devices only: EOPNOTSUPP). */
#define SHARED_VALIDATE_OK 0x417f933

long mm_mmap(task *t, uintptr_t addr, size_t len, int prot, int flags, int fd, uint64_t off, int from_rtld)
{
    mm *m = t->mm;
    int fixed = (flags & (LX_MAP_FIXED | LX_MAP_FIXED_NOREPLACE)) != 0;
    if (!len || (off & (PG - 1)) || (fixed && (addr & (PG - 1))))
        return -LX_EINVAL;
    len = PGUP(len);
    uintptr_t end = addr + len;

    /* Shared, private, or shared with its flags checked. */
    int type = flags & LX_MAP_TYPE;
    if (type != LX_MAP_SHARED && type != LX_MAP_PRIVATE && type != LX_MAP_SHARED_VALIDATE)
        return -LX_EINVAL;
    int shared = type != LX_MAP_PRIVATE;
    int fixmode = (flags & LX_MAP_FIXED) ? 1 : fixed ? 2 : 0;
    if (shared && (flags & LX_MAP_ANONYMOUS))
        return type == LX_MAP_SHARED ? map_shared_anon(t, addr, len, prot, fixmode) : -LX_EINVAL;
    if (flags & LX_MAP_ANONYMOUS) {
        if (fixed) {
            if (covered_by(m, addr, end, VMA_IMAGE))
                return (long)addr;                     /* an image's .bss: already zero */
            vma *v = vma_find(m, addr);
            if (v && (v->kind == VMA_ANON || v->kind == VMA_ALIAS) && end <= v->end) {
                /* Anonymous memory again: zero, with the new protection. */
                if (be_prot(v->prot) == BE_PROT_RW || v->kind == VMA_ALIAS)
                    memset((void *)addr, 0, len);
                long r = mm_mprotect(m, addr, len, LX_PROT_READ | LX_PROT_WRITE);
                if (r)
                    return r;
                memset((void *)addr, 0, len);
                return mm_mprotect(m, addr, len, prot) ? -LX_ENOMEM : (long)addr;
            }
            vma *r = covered_by(m, addr, end, VMA_RESERVE);
            if (r) {
                void *src = be_pages_alloc(len);
                if (!src)
                    return -LX_ENOMEM;
                int rc = be_map_data((void *)addr, src, len);
                if (rc) {
                    be_pages_free(src, len);
                    return -LX_ENOMEM;
                }
                if (r->start < addr)
                    r = vma_split(m, r, addr);
                if (end < r->end)
                    vma_split(m, r, end);
                r->kind = VMA_ALIAS;
                r->prot = (uint8_t)prot;
                set_vsrc(r, src);
                return (long)addr;
            }
            return -LX_ENOMEM;   /* no other address can be chosen */
        }
        if (prot == LX_PROT_NONE && from_rtld) {
            /* ld.so's reservation for a library, with slack on both sides
             * for the library's stub islands (map_image keeps what they
             * take). 64 KiB-aligned: then ld.so need not trim it to align
             * the library (glibc's _dl_map_segment), which would part the
             * slack from it (the tag keeps them together). */
            size_t slack = mm_island_slack(len, 0x10000);
            uintptr_t s0 = (uintptr_t)be_span_reserve(slack + len + slack, 0x10000);
            if (!s0)
                return -LX_ENOMEM;
            uintptr_t s = s0 + slack;
            vma *b = vma_new(s0, s, VMA_SLACK, LX_PROT_NONE);
            vma *r = vma_new(s, s + len, VMA_RESERVE, LX_PROT_NONE);
            vma *a = vma_new(s + len, s + len + slack, VMA_SLACK, LX_PROT_NONE);
            set_vsrc(b, (void *)s);
            set_vsrc(r, (void *)s);
            set_vsrc(a, (void *)s);
            vma_link(m, b);
            vma_link(m, r);
            vma_link(m, a);
            return (long)s;
        }
        if (prot & LX_PROT_EXEC)
            return -LX_EACCES;   /* heap memory never becomes executable */
        uintptr_t p = mm_anon(m, len, prot);
        return p ? (long)p : -LX_ENOMEM;
    }

    kfile *f = fd_get(t, fd);
    if (!f)
        return -LX_EBADF;
    if (f->ops && f->ops->mmap) {
        /* A device's own memory (/dev/fb0): shared, never freed here. */
        uintptr_t dev = 0;
        long r = fixed ? -LX_EINVAL : f->ops->mmap(f, off, len, prot, &dev);
        kfile_put(f);
        if (r)
            return r;
        if (!dev || (dev & (PG - 1)))
            return -LX_ENODEV;
        vma_link(m, vma_new(dev, dev + len, VMA_DEVICE, prot));
        return (long)dev;
    }
    if (is_dev_zero(f)) {
        /* /dev/zero: anonymous memory (shared: an object of its own). */
        kfile_put(f);
        return shared ? map_shared_anon(t, addr, len, prot, fixmode)
                      : mm_mmap(t, addr, len, prot, (flags & ~LX_MAP_TYPE) | LX_MAP_PRIVATE | LX_MAP_ANONYMOUS, -1, 0,
                                from_rtld);
    }
    vnode *vn = vn_get(f->vn);
    int acc = f->flags & LX_O_ACCMODE;
    int readable = acc != LX_O_WRONLY;
    kfile_put(f);
    if (!vn)
        return -LX_ENODEV;
    if (shared) {
        /* The file's own pages, which every mapping and read() see. In
         * Linux's order: flags, write access (a mapping that may write
         * needs O_RDWR, PROT_WRITE or not), read access. */
        long r = 0;
        if (type == LX_MAP_SHARED_VALIDATE && (flags & ~SHARED_VALIDATE_OK))
            r = -LX_EOPNOTSUPP;
        else if (((prot & LX_PROT_WRITE) && acc != LX_O_RDWR) || !readable)
            r = -LX_EACCES;
        else if (!LX_S_ISREG(vn->mode))
            r = -LX_ENODEV;
        else if (prot & LX_PROT_EXEC)
            r = -LX_EACCES;   /* heap memory never becomes executable */
        if (!r) {
            shmobj *so = shm_of_file(vn);
            r = so ? mm_map_object(t, so, addr, len, prot, fixmode, off, acc == LX_O_RDWR, 0)
                   : vn->ops->pread ? -LX_ENOMEM : -LX_ENODEV;
        }
        vn_put(vn);
        return r;
    }
    if (!LX_S_ISREG(vn->mode) || !readable || !vn->ops->pread) {
        vn_put(vn);
        return LX_S_ISREG(vn->mode) && !readable ? -LX_EACCES : -LX_ENODEV;   /* (/proc's files: no pread) */
    }
    long r;
    if (from_rtld && off == 0 && is_elf(vn) && !covered_by(m, addr, end, VMA_IMAGE)) {
        char name[256];
        if (vfs_path_of(vn, name, sizeof(name)) < 0)
            snprintf(name, sizeof(name), "?");
        r = map_image(t, m, addr, len, fixed, vn, name);
        if (r != 1) {
            vn_put(vn);
            return r;
        }
    }
    if (fixed && covered_by(m, addr, end, VMA_IMAGE)) {
        vn_put(vn);
        return (long)addr;   /* a later segment of an image mapped already */
    }
    if (prot & LX_PROT_EXEC) {
        vn_put(vn);
        klog("mmap: executable mapping of a file that is not an ELF image loaded by ld.so");
        return -LX_EACCES;
    }
    /* A private copy of the file. */
    uintptr_t p;
    if (fixed) {
        r = mm_mmap(t, addr, len, LX_PROT_READ | LX_PROT_WRITE, LX_MAP_PRIVATE | LX_MAP_ANONYMOUS | LX_MAP_FIXED, -1, 0, from_rtld);
        if (r < 0) {
            vn_put(vn);
            return r;
        }
        p = addr;
    } else {
        p = mm_anon(m, len, LX_PROT_READ | LX_PROT_WRITE);
        if (!p) {
            vn_put(vn);
            return -LX_ENOMEM;
        }
    }
    long got = vn->ops->pread(vn, (void *)p, len, off);
    vn_put(vn);
    if (got < 0) {
        mm_munmap(m, p, len);
        return got;
    }
    if (prot != (LX_PROT_READ | LX_PROT_WRITE))
        mm_mprotect(m, p, len, prot);
    return (long)p;
}

long mm_munmap(mm *m, uintptr_t addr, size_t len)
{
    if ((addr & (PG - 1)) || !len)
        return -LX_EINVAL;
    uintptr_t end = addr + PGUP(len);
    /* A fork child runs in its parent's memory until execve or exit: what
     * the parent had mapped stays mapped (the parent comes back to it; su's
     * child dlcloses the PAM modules its parent still calls), and only the
     * child's own mappings go. */
    uint32_t keep_below = fork_child_gen(m);
    uintptr_t tags[8];   /* reservations a piece of which goes (their slack may go too, below) */
    int ntags = 0;
    for (vma *v = m->list, *next; v; v = next) {
        next = v->next;
        if (v->end <= addr || v->start >= end)
            continue;
        if (keep_below && vgen(v) < keep_below && v->kind == VMA_SHARED && X(v)->nfd &&
            X(v)->fd[X(v)->nfd - 1].gen >= keep_below) {
            /* The child's own mapping of its parent's shared pages goes;
             * the piece stays (the parent's: below), and so do an outer
             * fork child's mappings of it. */
            if (v->start < addr) {
                v = vma_split(m, v, addr);
                next = v->next;
            }
            if (end < v->end) {
                vma_split(m, v, end);
                next = v->next;
            }
            struct fdup_gen *g = &X(v)->fd[X(v)->nfd - 1];
            uint16_t w = g->nw ? 1 : 0;
            g->n--;
            g->nw -= w;
            if (!g->n)
                X(v)->nfd--;
            X(v)->fdup--;
            X(v)->fdupw -= w;
            shm_map_unref(X(v)->obj, X(v)->off, v->end - v->start, 1, w);
        }
        if (keep_below && vgen(v) < keep_below)
            continue;
        if (v->kind == VMA_ISLAND || v->kind == VMA_SLACK)
            continue;   /* ld.so knows of neither: they go with their image or reservation */
        if (v->kind == VMA_RESERVE && ntags < 8) {
            int seen = 0;
            for (int i = 0; i < ntags; i++)
                seen |= tags[i] == vtag(v);
            if (!seen)
                tags[ntags++] = vtag(v);
        }
        if (v->kind == VMA_IMAGE) {
            if (addr <= v->start && end >= v->end) {
                release_range(m, v, v->start, v->end);
                vma_unlink(m, v);
                free(v);
            }
            continue;   /* part of an image: left as it is */
        }
        if (v->start < addr) {
            v = vma_split(m, v, addr);
            next = v->next;
        }
        if (end < v->end) {
            vma_split(m, v, end);
            next = v->next;
        }
        if (v->kind == VMA_SHARED && X(v)->dup > 1) {
            /* Another mapping of this mm shows the same pages: one goes (one
             * that may write first, so that F_SEAL_WRITE does not wait for
             * ever on a mapping no one can name any more). */
            uint16_t w = X(v)->dupw ? 1 : 0;
            X(v)->dup--;
            X(v)->dupw -= w;
            shm_map_unref(X(v)->obj, X(v)->off, v->end - v->start, 1, w);
            continue;
        }
        release_range(m, v, v->start, v->end);
        vma_unlink(m, v);
        free(v);
    }
    /* The islands of images that went, and the slack of reservations that
     * went whole (ld.so gave up on the library before mapping it). */
    release_slack(m, ORPHAN_TAG);
    for (int i = 0; i < ntags; i++) {
        int left = 0;
        for (vma *v = m->list; v && !left; v = v->next)
            left = v->kind == VMA_RESERVE && vtag(v) == tags[i];
        if (!left)
            release_slack(m, tags[i]);
    }
    return 0;
}

long mm_mprotect(mm *m, uintptr_t addr, size_t len, int prot)
{
    if (addr & (PG - 1))
        return -LX_EINVAL;
    uintptr_t end = addr + PGUP(len);
    for (uintptr_t a = addr; a < end;) {
        vma *v = vma_find(m, a);
        if (!v)
            return -LX_ENOMEM;
        if (v->kind == VMA_IMAGE || v->kind == VMA_ALIAS || v->kind == VMA_DEVICE || v->kind == VMA_ISLAND) {
            a = v->end;   /* kept as mapped */
            continue;
        }
        if (v->kind == VMA_RESERVE || v->kind == VMA_SLACK) {
            if (prot != LX_PROT_NONE)
                return -LX_ENOMEM;
            a = v->end;
            continue;
        }
        if (prot & LX_PROT_EXEC)
            return -LX_EACCES;
        if (v->kind == VMA_SHARED) {
            /* Recorded only: the pages stay read-write for every mapping.
             * Write needs a mapping that may write (not sealed, not of a
             * read-only file, not SHM_RDONLY). */
            if ((prot & LX_PROT_WRITE) && !X(v)->dupw && !X(v)->fdupw)
                return -LX_EACCES;
            if (v->start < a)
                v = vma_split(m, v, a);
            if (end < v->end)
                vma_split(m, v, end);
            v->prot = (uint8_t)prot;
            a = v->end;
            continue;
        }
        if (v->start < a)
            v = vma_split(m, v, a);
        if (end < v->end)
            vma_split(m, v, end);
        if (be_prot(v->prot) != be_prot(prot)) {
            int rc = be_pages_protect((void *)v->start, v->end - v->start, be_prot(prot));
            if (rc)
                return -LX_ENOMEM;
        }
        v->prot = (uint8_t)prot;
        a = v->end;
    }
    return 0;
}

long mm_mremap(mm *m, uintptr_t old, size_t olen, size_t nlen, int flags)
{
    olen = PGUP(olen);
    nlen = PGUP(nlen);
    vma *v = vma_find(m, old);
    if (v && v->kind == VMA_SHARED)
        return mremap_shared(m, v, old, olen, nlen, flags);
    if (!v || v->kind != VMA_ANON || old + olen > v->end || !nlen)
        return -LX_EFAULT;
    if (nlen <= olen) {
        if (nlen < olen)
            mm_munmap(m, old + nlen, olen - nlen);
        return (long)old;
    }
    if (!(flags & LX_MREMAP_MAYMOVE))
        return -LX_ENOMEM;
    uintptr_t p = mm_anon(m, nlen, v->prot | LX_PROT_READ | LX_PROT_WRITE);
    if (!p)
        return -LX_ENOMEM;
    memcpy((void *)p, (void *)old, olen);
    int prot = v->prot;
    mm_munmap(m, old, olen);
    if (prot != (LX_PROT_READ | LX_PROT_WRITE))
        mm_mprotect(m, p, nlen, prot);
    return (long)p;
}

/* madvise's rules for shared memory: MADV_REMOVE frees what a range of a
 * shared mapping that may write shows (here: zeroes it; any other mapping
 * gives EINVAL, a read-only one EACCES), MADV_FREE is for private anonymous
 * memory only (EINVAL), and MADV_DONTNEED keeps its data (the pages are the
 * object's: the caller below leaves them alone). 1: go on as for any
 * memory; 0 or -LX_errno: the answer. */
static long madvise_shared(mm *m, uintptr_t addr, size_t len, int advice)
{
    if (advice != LX_MADV_REMOVE && advice != LX_MADV_FREE)
        return 1;
    uintptr_t end = addr + PGUP(len);
    int shared = 0;
    for (vma *v = m->list; v; v = v->next)
        if (v->end > addr && v->start < end) {
            if (advice == LX_MADV_FREE && v->kind == VMA_SHARED)
                return -LX_EINVAL;
            if (advice == LX_MADV_REMOVE && v->kind != VMA_SHARED)
                return -LX_EINVAL;
            if (advice == LX_MADV_REMOVE && !X(v)->dupw && !X(v)->fdupw)
                return -LX_EACCES;
            shared |= v->kind == VMA_SHARED;
        }
    if (!shared)
        return 1;
    for (vma *v = m->list; v; v = v->next)
        if (v->end > addr && v->start < end) {
            uintptr_t a = v->start > addr ? v->start : addr, b = v->end < end ? v->end : end;
            shm_zero(X(v)->obj, X(v)->off + (a - v->start), b - a);
        }
    return 0;
}

/* msync's word to the owners of the files mapped in [addr, end) (shm.h):
 * stores made through mappings may have changed them. With MS_SYNC it is
 * dealt with before msync returns (rootfs has the file saved within a
 * second, hostfs writes the pages back to the card), else soon. As Linux,
 * the mapped part is synced even when the range has a gap (ENOMEM). */
static void msync_files(mm *m, uintptr_t addr, uintptr_t end, int flags)
{
    shmobj *objs[16];
    int n = 0;
    for (vma *v = m->list; v && v->start < end; v = v->next) {
        shmobj *o = v->kind == VMA_SHARED && v->end > addr ? X(v)->obj : NULL;
        if (!o || shm_kind(o) != SHM_FILE)
            continue;
        int seen = 0;
        for (int i = 0; i < n; i++)
            seen |= objs[i] == o;
        if (seen)
            ;
        else if (n == 16)
            shm_flush_later(o);   /* (that many files in one range: the rest soon) */
        else {
            shm_get(o);
            objs[n++] = o;
        }
    }
    /* (The flushes may let k_lock go: the VMAs are not looked at again.) */
    for (int i = 0; i < n; i++) {
        if (flags & LX_MS_SYNC)
            shm_flush(objs[i], SHM_FLUSH_SYNC);
        else
            shm_flush_later(objs[i]);
        shm_put(objs[i]);
    }
}

long mm_madvise(mm *m, uintptr_t addr, size_t len, int advice)
{
    long rs = madvise_shared(m, addr, len, advice);
    if (rs <= 0)
        return rs;
    if (advice != LX_MADV_DONTNEED)
        return 0;
    uintptr_t end = addr + PGUP(len);
    for (vma *v = m->list; v; v = v->next) {
        if (v->end <= addr || v->start >= end || (v->kind != VMA_ANON && v->kind != VMA_ALIAS))
            continue;
        uintptr_t a = v->start > addr ? v->start : addr, b = v->end < end ? v->end : end;
        if (be_prot(v->prot) == BE_PROT_RW || v->kind == VMA_ALIAS)
            memset((void *)a, 0, b - a);
    }
    return 0;
}

/* msync and mincore report whether a range is mapped: ENOMEM when any page
 * of it is not. Here a page counts only when the program may read it (what
 * mm_check allows), which is stricter than Linux for PROT_NONE and
 * write-only mappings: libunwind's validate_mem asks msync or mincore
 * before it reads an address in a backtrace (Xorg links it), and a read
 * that faults ends the game on the console. Nothing is ever paged out, so
 * every such page is resident. */
long mm_msync(mm *m, uintptr_t addr, size_t len, int flags)
{
    if ((addr & (PG - 1)) || (flags & ~(LX_MS_ASYNC | LX_MS_INVALIDATE | LX_MS_SYNC)) ||
        ((flags & LX_MS_ASYNC) && (flags & LX_MS_SYNC)))
        return -LX_EINVAL;
    len = PGUP(len);
    if (addr + len < addr)
        return -LX_ENOMEM;
    msync_files(m, addr, addr + len, flags);   /* stores through shared mappings of files */
    return len && mm_check(m, addr, len, 0) ? -LX_ENOMEM : 0;
}

long mm_mincore(mm *m, uintptr_t addr, size_t len, uint64_t uvec)
{
    if (addr & (PG - 1))
        return -LX_EINVAL;
    size_t pages = PGUP(len) / PG;
    if (!pages)
        return 0;
    if (addr + pages * PG < addr || mm_check(m, addr, pages * PG, 0))
        return -LX_ENOMEM;
    uint8_t one[512];
    memset(one, 1, sizeof(one));
    for (size_t i = 0; i < pages; i += sizeof(one)) {
        size_t n = pages - i < sizeof(one) ? pages - i : sizeof(one);
        if (copy_to_user(uvec + i, one, n))
            return -LX_EFAULT;
    }
    return 0;
}

/* Is [addr, addr + len) guest memory that may be read (or written)? */
int mm_check(mm *m, uintptr_t addr, size_t len, int write)
{
    if (!len)
        return 0;
    uintptr_t end = addr + len;
    if (end < addr)
        return -1;
    for (uintptr_t a = addr; a < end;) {
        vma *v = vma_find(m, a);
        if (!v)
            return -1;
        uintptr_t stop = v->end < end ? v->end : end;
        if (v->kind == VMA_IMAGE) {
            ao_image *img = v->img;
            for (uintptr_t p = a; p < stop;) {
                int ok = 0;
                for (int i = 0; i < img->nchunks; i++) {
                    ao_chunk *c = &img->chunk[i];
                    if (p >= c->dst && p < c->dst + c->size && (!write || !c->code)) {
                        p = c->dst + c->size;
                        ok = 1;
                        break;
                    }
                }
                if (!ok)
                    return -1;
            }
        } else if (v->kind == VMA_RESERVE || v->kind == VMA_SLACK || v->kind == VMA_ISLAND) {
            return -1;
        } else if (vma_direct(v)) {
            if (!(v->prot & (write ? LX_PROT_WRITE : LX_PROT_READ)))
                return -1;
        }
        a = stop;
    }
    return 0;
}

/* A shared mapping's line, as Linux writes it: its offset, the object's
 * device and inode, and its name from column 74 (memfds and the like are
 * "(deleted)": they have no name in a directory). */
static size_t describe_shared(vma *v, char *buf, size_t len)
{
    uint64_t dev, ino;
    shm_ident(X(v)->obj, &dev, &ino);
    char name[300];
    shm_path(X(v)->obj, name, sizeof(name));
    int n = snprintf(buf, len, "%08lx-%08lx %c%c%cs %08llx %02x:%02x %llu ", (unsigned long)v->start,
                     (unsigned long)v->end, (v->prot & LX_PROT_READ) ? 'r' : '-', (v->prot & LX_PROT_WRITE) ? 'w' : '-',
                     (v->prot & LX_PROT_EXEC) ? 'x' : '-', (unsigned long long)X(v)->off, (unsigned)(dev >> 8) & 0xfff,
                     (unsigned)dev & 0xff, (unsigned long long)ino);
    if (n < 0 || (size_t)n >= len)
        return 0;
    while (n < 73 && (size_t)n + 1 < len)
        buf[n++] = ' ';
    int k = snprintf(buf + n, len - (size_t)n, "%s\n", name);
    return k < 0 || (size_t)k >= len - (size_t)n ? 0 : (size_t)n + (size_t)k;
}

void mm_describe(mm *m, char *buf, size_t len)
{
    size_t pos = 0;
    buf[0] = 0;
    for (vma *v = m->list; v && pos + 160 < len; v = v->next) {
        if (v->kind == VMA_SHARED && X(v)->obj) {
            size_t n = describe_shared(v, buf + pos, len - pos);
            if (!n)
                break;
            pos += n;
            continue;
        }
        if (v->kind == VMA_IMAGE && v->img) {
            ao_image *img = v->img;
            for (int i = 0; i < img->nchunks && pos + 160 < len; i++) {
                ao_chunk *c = &img->chunk[i];
                pos += (size_t)snprintf(buf + pos, len - pos, "%lx-%lx %s 00000000 00:00 0          %s\n",
                                        (unsigned long)c->dst, (unsigned long)(c->dst + c->size),
                                        c->code ? "r-xp" : "rw-p", img->name);
            }
            continue;
        }
        if (v->kind == VMA_RESERVE || v->kind == VMA_SLACK || v->kind == VMA_ISLAND)
            continue;   /* (an island shows as one of its image's chunks) */
        pos += (size_t)snprintf(buf + pos, len - pos, "%lx-%lx %c%c%c%c 00000000 00:00 0\n", (unsigned long)v->start,
                                (unsigned long)v->end, (v->prot & LX_PROT_READ) ? 'r' : '-',
                                (v->prot & LX_PROT_WRITE) ? 'w' : '-', (v->prot & LX_PROT_EXEC) ? 'x' : '-',
                                v->kind == VMA_DEVICE ? 's' : 'p');
    }
}

/* ---- fork without copy-on-write ------------------------------------------ */

struct snapshot {
    struct piece {
        uintptr_t addr;
        size_t len;
        uint8_t *copy;
    } *p;
    int n, cap;
    uint32_t gen;   /* VMAs made from this generation on are the child's */
};

/* The generation from which VMAs are the running fork child's own; 0 when
 * the caller is not a fork child (or a vfork child: really shared). Keyed
 * on the caller's task: while the child runs, every other thread in m is
 * held (proc.c), so no other thread makes or removes a mapping there. */
static uint32_t fork_child_gen(mm *m)
{
    task *t = k_task();
    return t && t->fork_parent && t->fork_snap && t->mm == m ? t->fork_snap->gen : 0;
}

/* -1 when memory is short: the console's heap is the loader's, and a big
 * process's writable memory may not fit in what is left of it. */
static int snap_add(snapshot *s, uintptr_t a, size_t len)
{
    if (!len)
        return 0;
    if (s->n == s->cap) {
        int cap = s->cap ? s->cap * 2 : 32;
        struct piece *p = realloc(s->p, (size_t)cap * sizeof(*p));
        if (!p)
            return -1;
        s->p = p;
        s->cap = cap;
    }
    uint8_t *c = malloc(len);
    if (!c)
        return -1;
    memcpy(c, (void *)a, len);
    s->p[s->n++] = (struct piece){a, len, c};
    return 0;
}

static void snap_free(snapshot *s)
{
    for (int i = 0; i < s->n; i++)
        free(s->p[i].copy);
    free(s->p);
    free(s);
}

snapshot *mm_snapshot(mm *m, uintptr_t sp)
{
    snapshot *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    int bad = 0;
    for (vma *v = m->list; v && !bad; v = v->next) {
        if (v->kind == VMA_IMAGE) {
            for (int i = 0; i < v->img->nchunks && !bad; i++)
                if (!v->img->chunk[i].code)
                    bad = snap_add(s, v->img->chunk[i].dst, v->img->chunk[i].size);
        } else if (v->kind == VMA_ALIAS || (v->kind == VMA_ANON && (v->prot & LX_PROT_WRITE))) {
            uintptr_t a = v->start;
            /* The forking thread's stack: below sp is dead for the parent. */
            if (sp >= v->start && sp < v->end)
                a = PGDOWN(sp > 4096 ? sp - 4096 : sp);
            if (a < v->start)
                a = v->start;
            bad = snap_add(s, a, v->end - a);
        }
    }
    if (bad) {
        snap_free(s);
        return NULL;
    }
    /* Only now: the generation is the child's from here on (no VMA was
     * made meanwhile, every other thread in m being held: proc.c). */
    s->gen = ++m->gen + 1;
    return s;
}

/* A snapshot no child ran with (the fork failed after it): no VMA is of its
 * generation, so the mm's goes back as mm_restore leaves it. */
void mm_snapshot_free(mm *m, snapshot *s)
{
    if (!s)
        return;
    m->gen = s->gen - 2;
    snap_free(s);
}

void mm_restore(mm *m, snapshot *s)
{
    /* The child's own mappings of its parent's shared pages go (a writable
     * one left counted would keep F_SEAL_WRITE away for ever); an outer fork
     * child's, made before this child's generation, stay. */
    for (vma *v = m->list; v; v = v->next)
        if (v->kind == VMA_SHARED && X(v)->fdup && vgen(v) < s->gen) {
            int n, nw;
            fd_undo(X(v), s->gen, &n, &nw);
            shm_map_unref(X(v)->obj, X(v)->off, v->end - v->start, n, nw);
        }
    /* Mappings the child made are dropped first. */
    for (vma *v = m->list, *next; v; v = next) {
        next = v->next;
        if (vgen(v) >= s->gen) {
            release_range(m, v, v->start, v->end);
            vma_unlink(m, v);
            free(v);
        }
    }
    m->gen = s->gen - 2;
    for (int i = 0; i < s->n; i++)
        if (!mm_check(m, s->p[i].addr, s->p[i].len, 1))
            memcpy((void *)s->p[i].addr, s->p[i].copy, s->p[i].len);
    snap_free(s);
}
