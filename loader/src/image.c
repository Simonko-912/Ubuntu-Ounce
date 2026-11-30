/* SPDX-License-Identifier: MIT
 *
 * ELF images mapped to run natively (image.h says how).
 */
#include "image.h"
#include "backend.h"
#include "ao_ctx.h"
#include "ao_elf.h"

void klog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PG AO_PAGE
#define PGDOWN(x) ((uint64_t)(x) & ~(uint64_t)(PG - 1))
#define PGUP(x) (((uint64_t)(x) + PG - 1) & ~(uint64_t)(PG - 1))
#define MAX_LOAD 16
#define MAX_XRANGE 64
#define B_RANGE (128ULL << 20)

#define FAIL(...)                                    \
    do {                                             \
        if (err)                                     \
            snprintf(err, errlen, __VA_ARGS__);      \
        goto fail;                                   \
    } while (0)

/* Instruction patterns. */
#define IS_SVC(w) (((w) & 0xffe0001fu) == 0xd4000001u)    /* svc #imm */
#define IS_HVC(w) (((w) & 0xffe0001fu) == 0xd4000002u)
#define IS_SMC(w) (((w) & 0xffe0001fu) == 0xd4000003u)
#define IS_BRK(w) (((w) & 0xffe0001fu) == 0xd4200000u)
#define IS_HLT(w) (((w) & 0xffe0001fu) == 0xd4400000u)
#define IS_MRS_CNTVCT(w) (((w) & 0xffffffe0u) == 0xd53be040u)
#define MRS_CNTPCT(rt) (0xd53be020u | ((rt) & 0x1f))

typedef struct {
    const Elf64_Ehdr *eh;
    Elf64_Phdr load[MAX_LOAD];
    int nload;
} elfinfo;

typedef struct {
    uint64_t vaddr, size, offset;
} xrange;

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

uint32_t ao_enc_b(uint64_t from, uint64_t to)
{
    return 0x14000000u | (uint32_t)(((int64_t)(to - from) >> 2) & 0x3ffffff);
}

void ao_write_stub(uint32_t *s, uint64_t stub_addr, uint64_t literal, uint64_t back_to)
{
    s[0] = 0xa9be47f0u; /* stp x16, x17, [sp, #-32]! */
    s[1] = 0xf9000bfeu; /* str x30, [sp, #16]        */
    s[2] = 0x580000d0u; /* ldr x16, stub+32          */
    s[3] = 0x580000f1u; /* ldr x17, stub+40          */
    s[4] = 0xd63f0220u; /* blr x17                   */
    s[5] = 0xf9400bfeu; /* ldr x30, [sp, #16]        */
    s[6] = 0xa8c247f0u; /* ldp x16, x17, [sp], #32   */
    s[7] = ao_enc_b(stub_addr + 28, back_to);
    uint64_t entry = (uint64_t)(uintptr_t)&ao_svc_entry;
    memcpy(&s[8], &literal, 8);
    memcpy(&s[10], &entry, 8);
}

static int parse(const uint8_t *file, size_t size, elfinfo *ei, char *err, size_t errlen)
{
    memset(ei, 0, sizeof(*ei));
    if (size < sizeof(Elf64_Ehdr))
        FAIL("too small for an ELF header");
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)file;
    if (memcmp(eh->e_ident, "\177ELF", 4) || eh->e_ident[4] != ELFCLASS64 || eh->e_ident[5] != ELFDATA2LSB)
        FAIL("not a 64-bit little-endian ELF");
    if (eh->e_machine != EM_AARCH64)
        FAIL("not aarch64 (machine %u)", eh->e_machine);
    if (eh->e_type != ET_DYN && eh->e_type != ET_EXEC)
        FAIL("not an executable or shared object (type %u)", eh->e_type);
    if (eh->e_phentsize != sizeof(Elf64_Phdr) || !eh->e_phnum ||
        eh->e_phoff > size || (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr) > size - eh->e_phoff)
        FAIL("bad program headers");
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(file + eh->e_phoff);
    uint64_t last_end = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD || !ph[i].p_memsz)
            continue;
        const Elf64_Phdr *l = &ph[i];
        if (ei->nload == MAX_LOAD)
            FAIL("more than %d PT_LOAD segments", MAX_LOAD);
        if (l->p_filesz > l->p_memsz || l->p_offset > size || l->p_filesz > size - l->p_offset)
            FAIL("PT_LOAD %d lies outside the file", i);
        if ((l->p_offset & (PG - 1)) != (l->p_vaddr & (PG - 1)))
            FAIL("PT_LOAD %d: offset and address disagree within a page", i);
        if (l->p_vaddr < last_end)
            FAIL("PT_LOAD segments are not in ascending order");
        last_end = l->p_vaddr + l->p_memsz;
        ei->load[ei->nload++] = *l;
    }
    if (!ei->nload)
        FAIL("no PT_LOAD segment");
    ei->eh = eh;
    return 0;
fail:
    return -1;
}

int ao_image_layout(const uint8_t *file, size_t size, ao_layout *out, char *err, size_t errlen)
{
    elfinfo ei;
    if (parse(file, size, &ei, err, errlen))
        return -1;
    out->vlo = PGDOWN(ei.load[0].p_vaddr);
    out->vhi = 0;
    out->align = PG;
    for (int i = 0; i < ei.nload; i++) {
        uint64_t end = PGUP(ei.load[i].p_vaddr + ei.load[i].p_memsz);
        if (end > out->vhi)
            out->vhi = end;
        uint64_t a = ei.load[i].p_align;
        if (a > out->align && !(a & (a - 1)))
            out->align = a;
    }
    if (out->align > 0x200000)
        out->align = 0x200000;
    out->type = ei.eh->e_type;
    return 0;
}

/* The executable bytes: SHF_EXECINSTR sections, or, without section
 * headers, the file part of the PF_X segments. Only these are patched, so
 * that read-only data in the same segment is never touched. */
static int exec_ranges(const uint8_t *file, size_t size, const elfinfo *ei, xrange *out)
{
    const Elf64_Ehdr *eh = ei->eh;
    int n = 0;
    if (eh->e_shoff && eh->e_shnum && eh->e_shentsize == sizeof(Elf64_Shdr) && eh->e_shoff <= size &&
        (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) <= size - eh->e_shoff) {
        const Elf64_Shdr *sh = (const Elf64_Shdr *)(file + eh->e_shoff);
        for (int i = 0; i < eh->e_shnum && n < MAX_XRANGE; i++) {
            if (sh[i].sh_type != SHT_PROGBITS || !sh[i].sh_size ||
                (sh[i].sh_flags & (SHF_ALLOC | SHF_EXECINSTR)) != (SHF_ALLOC | SHF_EXECINSTR))
                continue;
            if (sh[i].sh_offset > size || sh[i].sh_size > size - sh[i].sh_offset)
                continue;
            out[n++] = (xrange){sh[i].sh_addr, sh[i].sh_size, sh[i].sh_offset};
        }
        if (n)
            return n;
    }
    for (int i = 0; i < ei->nload && n < MAX_XRANGE; i++)
        if (ei->load[i].p_flags & PF_X)
            out[n++] = (xrange){ei->load[i].p_vaddr, ei->load[i].p_filesz, ei->load[i].p_offset};
    return n;
}

/* The first unmapped gap after code of needp pages, or -1. */
static long find_gap(const uint8_t *cls, size_t npages, size_t needp)
{
    for (size_t i = 1; i < npages; i++) {
        if (cls[i] || cls[i - 1] != 1)
            continue;
        size_t j = i;
        while (j < npages && !cls[j])
            j++;
        if (j - i >= needp)
            return (long)i;
        i = j;
    }
    return -1;
}

static int cmp_site(const void *a, const void *b)
{
    const ao_site *x = a, *y = b;
    return x->addr < y->addr ? -1 : x->addr > y->addr;
}

static ao_chunk *chunk_at(ao_image *img, uint64_t abs)
{
    for (int i = 0; i < img->nchunks; i++)
        if (abs >= img->chunk[i].dst && abs < img->chunk[i].dst + img->chunk[i].size)
            return &img->chunk[i];
    return NULL;
}

static uint32_t *src_word(ao_image *img, uint64_t abs)
{
    ao_chunk *c = chunk_at(img, abs);
    return c ? (uint32_t *)((uint8_t *)c->src + (abs - c->dst)) : NULL;
}

/* A chunk whose unmap fails keeps its pages: they are still what the
 * mapping shows, and the arena would hand them out again (the console
 * faults on the first write to one). */
static void unmap_chunks(ao_image *img)
{
    for (int i = 0; i < img->nchunks; i++) {
        ao_chunk *c = &img->chunk[i];
        int held = 0;
        if (c->mapped) {
            int rc = c->code ? be_unmap_code((void *)c->dst, c->src, c->size)
                             : be_unmap_data((void *)c->dst, c->src, c->size);
            if (rc) {
                klog("image at %#lx: its %s at %#lx (%zu KiB) would not unmap (%#x); its pages stay out of use",
                     (unsigned long)img->base, c->code ? "code" : "data", (unsigned long)c->dst, c->size >> 10,
                     (unsigned)rc);
                held = 1;
            }
            c->mapped = 0;
        }
        if (c->src && !held)
            be_pages_free(c->src, c->size);
        c->src = NULL;
    }
    img->nchunks = 0;
}

/* ---- where the stubs go -----------------------------------------------------
 * Each svc and trap site becomes a branch, which reaches 128 MiB either way.
 * The first plan gives every site a stub of its own: in the first unmapped
 * gap after code that holds them all, when every site reaches it; else in
 * stub islands before and after the image. Most images take it.
 *
 * Some do not: Chromium's code is 275 MB with a million traps (its CHECKs,
 * "brk #0; hlt #0" each), whose stubs would be 50 MB, and whose middle is
 * more than 128 MiB from both ends; PDFium (LibreOffice's) has 20 thousand
 * traps in 2 MB of code. For them, the svc sites keep stubs of their own
 * (they return, and are few), and the traps share: each place that can hold
 * stubs (the unmapped gaps after code, the islands) gets one trap stub per
 * signal (SIGTRAP for brk, SIGILL for the rest), and each trap branches to
 * the nearest one, or, when none is within reach, to another trap of the
 * same signal that is (a trap's word is a branch that ends in a trap stub,
 * so the second one leads there too). The program then ends with the right
 * signal, every register as it was; only the trap's own address is lost,
 * which the report says. */

#define MAX_GAPS 8
#define NCLASS 2   /* trap classes: 0 brk (SIGTRAP), 1 hlt, hvc and smc (SIGILL) */

typedef struct {
    uint64_t at;        /* its first stub, absolute */
    int isl;            /* -1: a gap in the image; 0, 1: the island before, after */
    size_t page;        /* a gap: its first page (index into cls) */
    size_t cap, n;      /* stubs it holds, and has */
    uint64_t sh[NCLASS];    /* its shared trap stubs (0: none) */
} stub_area;

typedef struct {
    int shared;                 /* traps share stubs (the second plan) */
    size_t isl_pages[2];        /* the islands: before, after */
    uintptr_t isl_at[2];
    stub_area area[MAX_GAPS + 2];
    int narea;
    unsigned nshared_sites;
    /* The injection slots (ksignal.c's asynchronous signal delivery), in
     * what the places for stubs leave (plan_slots). */
    uint64_t inj[AO_INJ_MAX];
    unsigned ninj;
} stub_plan;

/* Up to room injection slots from at, in a place for stubs: AO_INJ_SLOTS
 * there at most, AO_INJ_MAX in all. Each serves the code within a
 * branch's reach of it, so they are spread over the places there are. */
static void plan_slots(stub_plan *p, uint64_t at, size_t room)
{
    for (size_t i = 0; i < room && i < AO_INJ_SLOTS && p->ninj < AO_INJ_MAX; i++)
        p->inj[p->ninj++] = at + (uint64_t)i * AO_STUB_SIZE;
}

static int trap_class(uint32_t insn) { return IS_BRK(insn) ? 0 : 1; }

static uint64_t udist(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }

/* The first plan: a stub per site, in the first gap after code that holds
 * them all and that every site reaches; else in the islands (after the
 * image for a site that reaches it, counting it as if every stub were
 * there, else before). Each site's stub address goes in s->stub. 0, or 1
 * when the stubs do not fit or reach (the second plan is tried then). */
static int plan_own(stub_plan *p, ao_site *sites, unsigned nsites, unsigned nstub, uint8_t *cls, size_t npages,
                    const ao_layout *lay, uintptr_t base, const ao_island_space *space)
{
    size_t needp = PGUP((uint64_t)nstub * AO_STUB_SIZE) / PG;
    for (size_t i = 1; i < npages; i++) {
        if (cls[i] || cls[i - 1] != 1)
            continue;
        size_t j = i;
        while (j < npages && !cls[j])
            j++;
        if (j - i >= needp) {
            uint64_t stub = base + lay->vlo + (uint64_t)i * PG;
            unsigned k = 0, i2;
            for (i2 = 0; i2 < nsites; i2++) {
                if (!sites[i2].kind)
                    continue;
                if (udist(stub + (uint64_t)k * AO_STUB_SIZE, base + sites[i2].addr) >= B_RANGE)
                    break;   /* (Chromium: its first gap is 47 MiB in, its code 275 MB long) */
                k++;
            }
            if (i2 == nsites) {
                /* (the injection slots after the stubs: a page more for
                 * them when the gap has it, else what the last page leaves) */
                size_t usep = PGUP((uint64_t)(nstub + AO_INJ_SLOTS) * AO_STUB_SIZE) / PG;
                if (usep > j - i)
                    usep = needp;
                memset(cls + i, 1, usep);
                for (i2 = 0, k = 0; i2 < nsites; i2++)
                    if (sites[i2].kind)
                        sites[i2].stub = stub + (uint64_t)k++ * AO_STUB_SIZE;
                plan_slots(p, stub + (uint64_t)nstub * AO_STUB_SIZE, usep * PG / AO_STUB_SIZE - nstub);
                return 0;
            }
            /* This gap is too far for some site; a later one may serve. */
        }
        i = j;
    }
    uint64_t all = (uint64_t)needp * PG;
    uintptr_t a_lo = space ? space->after_lo : 0, a_hi = space ? space->after_hi : 0;
    uintptr_t b_lo = space ? space->before_lo : 0, b_hi = space ? space->before_hi : 0;
    unsigned n[2] = {0, 0};
    for (unsigned i = 0; i < nsites; i++) {
        ao_site *s = &sites[i];
        if (!s->kind)
            continue;
        uint64_t at = base + s->addr;
        int after = a_hi > a_lo && a_lo > at && a_lo + all - at < B_RANGE;
        int before = b_hi > b_lo && b_hi <= at && at - (b_hi - all) < B_RANGE;
        if (!after && !before)
            return 1;
        s->stub = after ? 1 : 0;   /* the island, until the addresses are known below */
        n[s->stub]++;
    }
    for (int k = 0; k < 2; k++)
        p->isl_pages[k] = PGUP((uint64_t)n[k] * AO_STUB_SIZE) / PG;
    if (p->isl_pages[0] * PG > b_hi - b_lo || p->isl_pages[1] * PG > a_hi - a_lo) {
        p->isl_pages[0] = p->isl_pages[1] = 0;
        return 1;
    }
    p->isl_at[0] = b_hi - p->isl_pages[0] * PG;   /* the end of the space before: nearest the image */
    p->isl_at[1] = a_lo;                          /* the start of the space after */
    unsigned ki[2] = {0, 0};
    for (unsigned i = 0; i < nsites; i++) {
        ao_site *s = &sites[i];
        if (s->kind) {
            int side = (int)s->stub;
            s->stub = p->isl_at[side] + (uint64_t)ki[side]++ * AO_STUB_SIZE;
        }
    }
    /* (the injection slots in what each island's last page leaves) */
    for (int k = 0; k < 2; k++)
        if (p->isl_pages[k])
            plan_slots(p, p->isl_at[k] + (uint64_t)n[k] * AO_STUB_SIZE, p->isl_pages[k] * PG / AO_STUB_SIZE - n[k]);
    return 0;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* The element of the sorted v[0..n) nearest to x, if within a branch's
 * reach of it (else 0). */
static uint64_t nearest(const uint64_t *v, size_t n, uint64_t x)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (v[mid] < x)
            lo = mid + 1;
        else
            hi = mid;
    }
    uint64_t best = 0;
    if (lo < n && v[lo] - x < B_RANGE)
        best = v[lo];
    if (lo > 0 && x - v[lo - 1] < B_RANGE && (!best || x - v[lo - 1] < best - x))
        best = v[lo - 1];
    return best;
}

/* Resolves the traps against the shared stubs of p's places: each to the
 * nearest one within reach, else, in rounds, to a trap of its class that
 * already leads to one. s->stub: the target; 0 for one left unresolved.
 * v[c]: room for every trap and shared stub of class c; todo: for every
 * trap. The number left unresolved (the first in *first). */
static unsigned resolve_traps(const stub_plan *p, ao_site *sites, unsigned nsites, uintptr_t base, uint64_t *v[NCLASS],
                              unsigned *todo, unsigned *first)
{
    size_t nv[NCLASS] = {0, 0};
    for (int g = 0; g < p->narea; g++)
        for (int c = 0; c < NCLASS; c++)
            if (p->area[g].sh[c])
                v[c][nv[c]++] = p->area[g].sh[c];
    for (int c = 0; c < NCLASS; c++)
        qsort(v[c], nv[c], sizeof(uint64_t), cmp_u64);
    unsigned ntodo = 0;
    for (unsigned i = 0; i < nsites; i++) {
        ao_site *s = &sites[i];
        if (s->kind != AO_SITE_TRAP)
            continue;
        int c = trap_class(s->insn);
        s->stub = nearest(v[c], nv[c], base + s->addr);
        if (!s->stub)
            todo[ntodo++] = i;
    }
    if (!ntodo)
        return 0;
    /* The relays: traps that lead to a stub (a shared stub is not one: a
     * relay must be a trap's word, which the round after may extend). */
    for (int c = 0; c < NCLASS; c++)
        nv[c] = 0;
    for (unsigned i = 0; i < nsites; i++)
        if (sites[i].kind == AO_SITE_TRAP && sites[i].stub) {
            int c = trap_class(sites[i].insn);
            v[c][nv[c]++] = base + sites[i].addr;
        }
    for (;;) {
        for (int c = 0; c < NCLASS; c++)
            qsort(v[c], nv[c], sizeof(uint64_t), cmp_u64);
        unsigned left = 0, got = 0;
        for (unsigned k = 0; k < ntodo; k++) {
            ao_site *s = &sites[todo[k]];
            int c = trap_class(s->insn);
            s->stub = nearest(v[c], nv[c], base + s->addr);
            if (s->stub)
                got++;
            else
                todo[left++] = todo[k];
        }
        if (!got)
            break;
        /* Those found this round are relays for the next one. */
        nv[0] = nv[1] = 0;
        for (unsigned i = 0; i < nsites; i++)
            if (sites[i].kind == AO_SITE_TRAP && sites[i].stub) {
                int c = trap_class(sites[i].insn);
                v[c][nv[c]++] = base + sites[i].addr;
            }
        ntodo = left;
        if (!ntodo)
            break;
    }
    if (ntodo)
        *first = todo[0];
    return ntodo;
}

/* The second plan (see above). The svc sites' stubs go to the nearest gap
 * with room, else to an island they reach (assuming every svc stub there).
 * The traps go to the shared stubs of the gaps and of the islands that svc
 * stubs need, through relays where needed; only when some trap still has
 * no way are both islands made. s->stub: a svc site's stub, a trap's branch
 * target (a shared stub, or another trap). 0, or -1 with err filled. */
static int plan_shared(stub_plan *p, ao_site *sites, unsigned nsites, uint8_t *cls, size_t npages,
                       const ao_layout *lay, uintptr_t base, const ao_island_space *space, char *err, size_t errlen)
{
    uint64_t *v[NCLASS] = {NULL, NULL};
    unsigned *todo = NULL;
    int has[NCLASS] = {0, 0};
    unsigned nsvc = 0, ntrap = 0;
    for (unsigned i = 0; i < nsites; i++) {
        if (sites[i].kind == AO_SITE_TRAP) {
            has[trap_class(sites[i].insn)] = 1;
            ntrap++;
        } else if (sites[i].kind == AO_SITE_SVC) {
            nsvc++;
        }
    }
    int nk = has[0] + has[1];
    memset(p, 0, sizeof(*p));
    p->shared = 1;
    /* The gaps after code: each a place for stubs (its pages become code,
     * after code: no run of pages more). The shared stubs come first. */
    for (size_t i = 1; i < npages && p->narea < MAX_GAPS; i++) {
        if (cls[i] || cls[i - 1] != 1)
            continue;
        size_t j = i;
        while (j < npages && !cls[j])
            j++;
        stub_area *a = &p->area[p->narea++];
        a->at = base + lay->vlo + (uint64_t)i * PG;
        a->isl = -1;
        a->page = i;
        a->cap = (j - i) * PG / AO_STUB_SIZE;
        a->n = (size_t)nk;
        i = j;
    }
    const int ngaps = p->narea;
    /* The islands hold at most every svc stub and the shared ones; a site's
     * reach is counted from that far end. */
    uintptr_t a_lo = space ? space->after_lo : 0, a_hi = space ? space->after_hi : 0;
    uintptr_t b_lo = space ? space->before_lo : 0, b_hi = space ? space->before_hi : 0;
    uint64_t bound = PGUP((uint64_t)(nsvc + (unsigned)nk) * AO_STUB_SIZE);
    int have[2] = {b_hi > b_lo && bound <= b_hi - b_lo, a_hi > a_lo && bound <= a_hi - a_lo};
    unsigned in_isl[2] = {0, 0};
    for (unsigned i = 0; i < nsites; i++) {
        ao_site *s = &sites[i];
        if (s->kind != AO_SITE_SVC)
            continue;
        uint64_t at = base + s->addr;
        int best = -1;
        uint64_t bd = 0;
        for (int g = 0; g < ngaps; g++) {
            stub_area *a = &p->area[g];
            uint64_t st = a->at + (uint64_t)a->n * AO_STUB_SIZE;
            if (a->n < a->cap && udist(st, at) < B_RANGE && (best < 0 || udist(st, at) < bd)) {
                best = g;
                bd = udist(st, at);
            }
        }
        if (best >= 0) {
            s->stub = p->area[best].at + (uint64_t)p->area[best].n++ * AO_STUB_SIZE;
            continue;
        }
        int side;
        if (have[1] && a_lo > at && a_lo + bound - at < B_RANGE)
            side = 1;
        else if (have[0] && b_hi <= at && at - (b_hi - bound) < B_RANGE)
            side = 0;
        else
            FAIL("no room for the stub of the svc at %#llx within a branch's reach (%u svc in all)",
                 (unsigned long long)s->addr, nsvc);
        s->stub = (uint64_t)side;   /* the island's, placed below */
        in_isl[side]++;
    }
    for (int c = 0; c < NCLASS; c++)
        if (!(v[c] = malloc(sizeof(uint64_t) * ((size_t)ntrap + MAX_GAPS + 2))))
            FAIL("out of memory");
    if (!(todo = malloc(sizeof(unsigned) * ((size_t)ntrap + 1))))
        FAIL("out of memory");
    /* The traps: with the places there are, then with both islands. */
    unsigned first = 0, left = 0;
    for (int pass = 0; pass < 2; pass++) {
        int use[2] = {in_isl[0] > 0 || (pass && have[0]), in_isl[1] > 0 || (pass && have[1])};
        if (pass && use[0] == (in_isl[0] > 0) && use[1] == (in_isl[1] > 0))
            break;   /* no island more to try */
        p->narea = ngaps;
        for (int k = 0; k < 2; k++) {
            p->isl_pages[k] = 0;
            if (!use[k])
                continue;
            p->isl_pages[k] = PGUP((uint64_t)(in_isl[k] + (unsigned)nk) * AO_STUB_SIZE) / PG;
            p->isl_at[k] = k ? a_lo : b_hi - p->isl_pages[k] * PG;
            stub_area *a = &p->area[p->narea++];
            memset(a, 0, sizeof(*a));
            a->at = p->isl_at[k];
            a->isl = k;
            a->cap = p->isl_pages[k] * PG / AO_STUB_SIZE;
            a->n = (size_t)nk + in_isl[k];
        }
        for (int g = 0; g < p->narea; g++) {
            int slot = 0;
            for (int c = 0; c < NCLASS; c++)
                p->area[g].sh[c] = has[c] ? p->area[g].at + (uint64_t)slot++ * AO_STUB_SIZE : 0;
        }
        left = resolve_traps(p, sites, nsites, base, v, todo, &first);
        if (!left)
            break;
    }
    if (left)
        FAIL("the trap at %#llx has no stub, and no other trap of its kind, within a branch's reach",
             (unsigned long long)sites[first].addr);
    /* The islands' svc stubs, after the shared ones. */
    size_t ki[2] = {(size_t)nk, (size_t)nk};
    for (unsigned i = 0; i < nsites; i++) {
        ao_site *s = &sites[i];
        if (s->kind == AO_SITE_SVC && s->stub < 2) {
            int side = (int)s->stub;
            s->stub = p->isl_at[side] + (uint64_t)ki[side]++ * AO_STUB_SIZE;
        }
    }
    /* The places nothing branches to are left out: a gap stays unmapped, an
     * island is not made. */
    int used[MAX_GAPS + 2] = {0};
    for (int g = 0; g < p->narea; g++)
        used[g] = p->area[g].n > (size_t)nk;
    for (unsigned i = 0; i < nsites; i++) {
        if (sites[i].kind != AO_SITE_TRAP)
            continue;
        for (int g = 0; g < p->narea; g++)
            if (sites[i].stub == p->area[g].sh[0] || sites[i].stub == p->area[g].sh[1]) {
                used[g] = 1;
                break;
            }
    }
    for (int g = 0; g < p->narea; g++) {
        stub_area *a = &p->area[g];
        if (!used[g]) {
            a->sh[0] = a->sh[1] = 0;
            if (a->isl >= 0)
                p->isl_pages[a->isl] = 0;
            continue;
        }
        /* (and the injection slots after its stubs: in a gap, a page
         * more for them when it has it, else what the last page leaves) */
        size_t pages;
        if (a->isl < 0) {
            size_t want = a->n + AO_INJ_SLOTS <= a->cap ? a->n + AO_INJ_SLOTS : a->n;
            pages = PGUP((uint64_t)want * AO_STUB_SIZE) / PG;
            memset(cls + a->page, 1, pages);
        } else {
            pages = p->isl_pages[a->isl];
        }
        plan_slots(p, a->at + (uint64_t)a->n * AO_STUB_SIZE, pages * PG / AO_STUB_SIZE - a->n);
    }
    p->nshared_sites = ntrap;
    free(v[0]);
    free(v[1]);
    free(todo);
    return 0;
fail:
    free(v[0]);
    free(v[1]);
    free(todo);
    return -1;
}

int ao_image_map(ao_image *img, const uint8_t *file, size_t size, uintptr_t base, const ao_island_space *space,
                  const char *name, char *err, size_t errlen)
{
    elfinfo ei;
    ao_layout lay;
    uint8_t *cls = NULL;
    xrange xr[MAX_XRANGE];
    ao_site *sites = NULL;
    unsigned nsites = 0, cap = 0;

    memset(img, 0, sizeof(*img));
    snprintf(img->name, sizeof(img->name), "%s", name ? name : "?");
    if (parse(file, size, &ei, err, errlen) || ao_image_layout(file, size, &lay, err, errlen))
        return -1;
    if (ei.eh->e_type == ET_EXEC && base != 0)
        FAIL("a fixed-address executable (ET_EXEC) cannot be moved; only PIE programs run");
    if (base & (PG - 1))
        FAIL("load bias not page-aligned");

    size_t npages = (lay.vhi - lay.vlo) / PG;
    cls = calloc(npages + 1, 1);
    if (!cls)
        FAIL("out of memory");

    /* 1. Each page is code (1) or data (2). */
    for (int i = 0; i < ei.nload; i++) {
        const Elf64_Phdr *l = &ei.load[i];
        uint8_t c = (l->p_flags & PF_W) ? 2 : 1;
        for (uint64_t p = PGDOWN(l->p_vaddr); p < PGUP(l->p_vaddr + l->p_memsz); p += PG) {
            size_t k = (p - lay.vlo) / PG;
            if (cls[k] && cls[k] != c)
                FAIL("page %#llx is both code and data", (unsigned long long)p);
            cls[k] = c;
        }
        /* (its own code, for ao_image_is_code: the stubs never go there) */
        if (c == 1 && (l->p_flags & PF_X) && img->n_xseg < AO_IMG_MAX_XSEG) {
            img->xseg_lo[img->n_xseg] = base + l->p_vaddr;
            img->xseg_hi[img->n_xseg++] = base + l->p_vaddr + l->p_filesz;
        }
    }

    /* 2. The instructions to patch. */
    int nx = exec_ranges(file, size, &ei, xr);
    unsigned nstub = 0;
    for (int r = 0; r < nx; r++) {
        for (uint64_t off = (4 - (xr[r].vaddr & 3)) & 3; off + 4 <= xr[r].size; off += 4) {
            uint32_t w = rd32(file + xr[r].offset + off);
            uint32_t kind;
            if (IS_SVC(w))
                kind = AO_SITE_SVC;
            else if (IS_BRK(w) || IS_HLT(w) || IS_HVC(w) || IS_SMC(w))
                kind = AO_SITE_TRAP;
            else if (IS_MRS_CNTVCT(w))
                kind = 0;
            else
                continue;
            if (nsites == cap) {
                cap = cap ? cap * 2 : 256;
                ao_site *ns = realloc(sites, cap * sizeof(*sites));
                if (!ns)
                    FAIL("out of memory");
                sites = ns;
            }
            sites[nsites++] = (ao_site){xr[r].vaddr + off, w, kind, 0};
            if (kind == AO_SITE_SVC)
                img->n_svc++, nstub++;
            else if (kind == AO_SITE_TRAP)
                img->n_trap++, nstub++;
            else
                img->n_cntvct++;
        }
    }

    /* 3. Where each site branches: stubs of its own (plan_own), else, for
     * the traps, shared ones (plan_shared; see above them). */
    stub_plan plan;
    memset(&plan, 0, sizeof(plan));
    if (nstub && plan_own(&plan, sites, nsites, nstub, cls, npages, &lay, base, space) &&
        plan_shared(&plan, sites, nsites, cls, npages, &lay, base, space, err, errlen))
        goto fail;
    /* The injection slots (ksignal.c's asynchronous signal delivery) went
     * where the places for stubs left room (plan_slots); an image with code
     * but no stub gets them in the first unmapped gap after its code. They
     * never make an image fail to map. */
    if (!nstub) {
        long g = find_gap(cls, npages, 1);
        if (g >= 0) {
            cls[g] = 1;
            plan_slots(&plan, base + lay.vlo + (uint64_t)g * PG, PG / AO_STUB_SIZE);
        }
    }

    /* 4. Runs of one kind become chunks, each backed by arena pages. */
    for (size_t i = 0; i < npages;) {
        if (!cls[i]) {
            i++;
            continue;
        }
        size_t j = i;
        while (j < npages && cls[j] == cls[i])
            j++;
        if (img->nchunks == AO_IMG_MAX_CHUNKS)
            FAIL("more than %d runs of code and data", AO_IMG_MAX_CHUNKS);
        ao_chunk *c = &img->chunk[img->nchunks++];
        c->dst = base + lay.vlo + i * PG;
        c->size = (j - i) * PG;
        c->code = cls[i] == 1;
        c->src = be_pages_alloc(c->size);
        if (!c->src)
            FAIL("out of memory for %zu KiB of %s", c->size >> 10, c->code ? "code" : "data");
        i = j;
    }
    /* The islands: chunks of their own, code, zero until step 6. */
    for (int k = 0; k < 2; k++) {
        if (!plan.isl_pages[k])
            continue;
        if (img->nchunks == AO_IMG_MAX_CHUNKS)
            FAIL("more than %d runs of code and data", AO_IMG_MAX_CHUNKS);
        ao_chunk *c = &img->chunk[img->nchunks++];
        c->dst = plan.isl_at[k];
        c->size = plan.isl_pages[k] * PG;
        c->code = 1;
        c->island = 1;
        c->src = be_pages_alloc(c->size);
        if (!c->src)
            FAIL("out of memory for %zu KiB of stubs", c->size >> 10);
        img->isl_lo[k] = c->dst;
        img->isl_hi[k] = c->dst + c->size;
    }

    /* 5. File contents, as mmap would give them (whole pages), and .bss. */
    for (int k = 0; k < img->nchunks; k++) {
        ao_chunk *c = &img->chunk[k];
        if (c->island)
            continue;
        uint64_t cv = c->dst - base, cv_hi = cv + c->size;
        for (int i = 0; i < ei.nload; i++) {
            const Elf64_Phdr *l = &ei.load[i];
            uint64_t fv_lo = PGDOWN(l->p_vaddr), fv_hi = PGUP(l->p_vaddr + l->p_filesz);
            uint64_t a = fv_lo > cv ? fv_lo : cv, b = fv_hi < cv_hi ? fv_hi : cv_hi;
            if (a < b && l->p_filesz) {
                uint64_t fo = PGDOWN(l->p_offset) + (a - fv_lo), n = b - a;
                if (fo >= size)
                    n = 0;
                else if (n > size - fo)
                    n = size - fo;
                memcpy((uint8_t *)c->src + (a - cv), file + fo, n);
            }
            if (l->p_memsz > l->p_filesz) {
                uint64_t z_lo = l->p_vaddr + l->p_filesz, z_hi = PGUP(l->p_vaddr + l->p_memsz);
                a = z_lo > cv ? z_lo : cv;
                b = z_hi < cv_hi ? z_hi : cv_hi;
                if (a < b)
                    memset((uint8_t *)c->src + (a - cv), 0, b - a);
            }
        }
    }

    /* 6. Patch: each site's word branches to s->stub, and the stubs are
     * written: each site's own, and (plan_shared) those the traps share. */
    for (unsigned i = 0; i < nsites; i++) {
        ao_site *s = &sites[i];
        uint64_t at = base + s->addr;
        uint32_t *w = src_word(img, at);
        if (!w || !chunk_at(img, at)->code)
            FAIL("instruction at %#llx is not in mapped code", (unsigned long long)s->addr);
        if (!s->kind) {
#ifndef AO_HOST
            /* The console ends the process on CNTVCT_EL0 and allows
             * CNTPCT_EL0; Linux (the PC build, under qemu) is the other
             * way round, so there the read is left as it is. */
            *w = MRS_CNTPCT(s->insn);
#endif
            continue;
        }
        uint64_t to = s->stub;
        if (udist(to, at) >= B_RANGE)
            FAIL("stub too far from the instruction at %#llx", (unsigned long long)s->addr);
        if (!src_word(img, to) || !chunk_at(img, to)->code)
            FAIL("the branch target of %#llx is not in mapped code", (unsigned long long)s->addr);
        *w = ao_enc_b(at, to);
        if (!plan.shared || s->kind == AO_SITE_SVC)
            ao_write_stub(src_word(img, to), to, s->kind == AO_SITE_SVC ? at + 4 : at | 1, at + 4);
        s->addr = at;
    }
    /* A shared trap stub's literal is its own address (report_trap finds
     * the image by it), and its way back leads into it again: a trap that
     * resumed would trap again, as on Linux. */
    for (int g = 0; g < plan.narea; g++)
        for (int c = 0; c < NCLASS; c++) {
            uint64_t sh = plan.area[g].sh[c];
            if (!sh || img->n_trap_stubs == AO_IMG_MAX_SHARED)
                continue;
            ao_write_stub(src_word(img, sh), sh, sh | 1, sh);
            img->trap_stub[img->n_trap_stubs] = sh;
            img->trap_insn[img->n_trap_stubs++] = c ? 0xd4400000u : 0xd4200000u;   /* hlt #0, brk #0 */
        }
    img->n_shared = plan.shared ? plan.nshared_sites : 0;
    /* The injection slots: written when they are used (ksignal.c). */
    for (unsigned i = 0; i < plan.ninj; i++)
        img->inj_slot[img->inj_n++] = plan.inj[i];
    /* Keep the sites with stubs of their own, sorted by address: a shared
     * trap is not looked up (Chromium's would take 26 MB). */
    unsigned m = 0;
    for (unsigned i = 0; i < nsites; i++)
        if (sites[i].kind && (!plan.shared || sites[i].kind == AO_SITE_SVC))
            sites[m++] = sites[i];
    qsort(sites, m, sizeof(*sites), cmp_site);
    img->sites = m ? realloc(sites, m * sizeof(*sites)) : sites;
    if (!img->sites)
        img->sites = sites;
    img->nsites = m;
    sites = NULL;

    /* 7. Map. */
    for (int i = 0; i < img->nchunks; i++) {
        ao_chunk *c = &img->chunk[i];
        int rc;
        if (c->code) {
            be_clean_dcache(c->src, c->size);
            rc = be_map_code((void *)c->dst, c->src, c->size);
        } else {
            rc = be_map_data((void *)c->dst, c->src, c->size);
        }
        if (rc)
            FAIL("mapping %s at %#lx (%zu KiB) failed: %#x", c->code ? "code" : "data",
                 (unsigned long)c->dst, c->size >> 10, (unsigned)rc);
        c->mapped = 1;
        if (c->code)
            be_sync_icache((void *)c->dst, c->size);
    }

    /* 8. What the program loader needs. */
    const Elf64_Ehdr *eh = ei.eh;
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(file + eh->e_phoff);
    img->base = base;
    img->lo = base + lay.vlo;
    img->hi = base + lay.vhi;
    img->type = eh->e_type;
    img->entry = base + eh->e_entry;
    img->phnum = eh->e_phnum;
    img->phentsize = eh->e_phentsize;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_PHDR)
            img->phdr = base + ph[i].p_vaddr;
        else if (ph[i].p_type == PT_DYNAMIC)
            img->dynamic = base + ph[i].p_vaddr;
        else if (ph[i].p_type == PT_TLS)
            img->tls_vaddr = ph[i].p_vaddr;
        else if (ph[i].p_type == PT_INTERP && ph[i].p_offset < size && ph[i].p_filesz < sizeof(img->interp) &&
                 ph[i].p_filesz <= size - ph[i].p_offset) {
            memcpy(img->interp, file + ph[i].p_offset, ph[i].p_filesz);
            img->interp[ph[i].p_filesz] = 0;
        }
    }
    if (!img->phdr) {
        uint64_t len = (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr);
        for (int i = 0; i < ei.nload; i++) {
            const Elf64_Phdr *l = &ei.load[i];
            if (eh->e_phoff >= l->p_offset && eh->e_phoff + len <= l->p_offset + l->p_filesz)
                img->phdr = base + l->p_vaddr + (eh->e_phoff - l->p_offset);
        }
    }
    free(cls);
    return 0;

fail:
    free(cls);
    free(sites);
    unmap_chunks(img);
    free(img->sites);
    img->sites = NULL;
    img->nsites = 0;
    return -1;
}

void ao_image_unmap(ao_image *img)
{
    unmap_chunks(img);
    free(img->sites);
    img->sites = NULL;
    img->nsites = 0;
}

const ao_site *ao_image_site_at(const ao_image *img, uint64_t addr)
{
    size_t lo = 0, hi = img->nsites;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (img->sites[mid].addr < addr)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < img->nsites && img->sites[lo].addr == addr ? &img->sites[lo] : NULL;
}

int ao_image_shared_trap(const ao_image *img, uint64_t stub, uint32_t *insn)
{
    for (unsigned i = 0; i < img->n_trap_stubs; i++)
        if (img->trap_stub[i] == stub) {
            *insn = img->trap_insn[i];
            return 1;
        }
    return 0;
}

const ao_site *ao_image_site_by_return(const ao_image *img, uint64_t ret)
{
    const ao_site *s = ao_image_site_at(img, ret - 4);
    return s && s->kind == AO_SITE_SVC ? s : NULL;
}

/* ---- code written while the program runs (ksignal.c) ------------------------ */

/* (Its PF_X segments, not its chunks: a gap after the code that holds stubs
 * or slots is mapped with it, in the same chunk.) */
int ao_image_is_code(const ao_image *img, uint64_t addr)
{
    for (unsigned i = 0; i < img->n_xseg; i++)
        if (addr >= img->xseg_lo[i] && addr < img->xseg_hi[i])
            return 1;
    return 0;
}

#define MAP_TRIES 3   /* a code page mapped again: tries before it counts as lost */

#ifdef AO_HOST
/* AO_TEST_CODE_LOST=1 (tests/signals-test.sh): a code page written while a
 * program runs is never mapped again, so that the PC tries the path of a
 * lost page (ksignal.c's code_lost), which the console must never need. */
static int test_code_lost(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("AO_TEST_CODE_LOST");
        v = e && *e == '1';
    }
    return v;
}
#else
#define test_code_lost() 0
#endif

int ao_image_write_code(ao_image *img, uint64_t addr, const void *data, size_t len)
{
    uint64_t lo = PGDOWN(addr), hi = PGUP(addr + len);
    for (uint64_t pg = lo; pg < hi; pg += PG) {
        ao_chunk *c = chunk_at(img, pg);
        if (!c || !c->code || !c->mapped)
            return -1;
        uint8_t *src = (uint8_t *)c->src + (pg - c->dst);
        if (be_unmap_code((void *)pg, src, PG))
            return -1;
        uint64_t a = addr > pg ? addr : pg, b = addr + len < pg + PG ? addr + len : pg + PG;
        memcpy(src + (a - pg), (const uint8_t *)data + (a - addr), b - a);
        be_clean_dcache(src, PG);
        /* The page is unmapped now, and some thread of this memory will
         * run it again once its hold ends: an instruction fetch there ends
         * the game on the console. A refusal may pass (the backend's own
         * records could not grow), so the map is tried again; a page that
         * stays out is reported lost, and the caller keeps every thread of
         * the memory from its code for good. */
        int rc = 0, tries;
        for (tries = 0; tries < MAP_TRIES; tries++) {
            rc = test_code_lost() ? -1 : be_map_code((void *)pg, src, PG);
            if (!rc)
                break;
            klog("image %s: code page %#llx could not be mapped again (%#x, try %d of %d)", img->name,
                 (unsigned long long)pg, (unsigned)rc, tries + 1, MAP_TRIES);
        }
        if (rc) {
            /* (The chunk stays marked mapped: its unmap at the end is then
             * refused, the backend having no record of this page, and its
             * arena pages stay out of use, as unmap_chunks keeps them.) */
            klog("image %s: code page %#llx is lost: that memory's code may not run again", img->name,
                 (unsigned long long)pg);
            return AO_CODE_LOST;
        }
        be_sync_icache((void *)pg, PG);
    }
    return 0;
}
