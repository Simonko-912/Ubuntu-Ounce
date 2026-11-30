/* SPDX-License-Identifier: MIT
 *
 * Mapping an aarch64 ELF image (an executable, ld.so or a shared library)
 * so that it runs natively under Horizon:
 *
 *   - its pages are split into runs of code (R and RX segments, mapped RX)
 *     and runs of data (RW segments and their .bss, mapped RW), each run
 *     mapped at its place relative to the load bias, so that the image's
 *     adrp references to its own data work unchanged;
 *   - in its executable sections, every `svc` (a Linux system call; on
 *     Horizon it would be a Horizon SVC that kaiHEN forbids) and every
 *     trap instruction (`brk`, `hlt`, `hvc`, `smc`) becomes a branch to a
 *     stub of its own, and every read of CNTVCT_EL0 (which ends the process
 *     on the console) a read of CNTPCT_EL0;
 *   - the stubs go into the unmapped gap after the code, which the image's
 *     own layout leaves (GNU ld aligns the data to 64 KiB), or into stub
 *     islands beside the image. An image whose traps are too many or too
 *     far for stubs of their own (Chromium, PDFium) gets shared trap stubs
 *     instead (image.c says how).
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define AO_IMG_MAX_CHUNKS 8
#define AO_IMG_MAX_SHARED 20    /* shared trap stubs: two classes, in 8 gaps and 2 islands */
/* Injection slots (ksignal.c's asynchronous signal delivery): stubs written
 * while the program runs, AO_INJ_SLOTS after the stubs in the gap, or in
 * each stub island. */
#define AO_INJ_SLOTS 8
#define AO_INJ_MAX (2 * AO_INJ_SLOTS)
#define AO_IMG_MAX_XSEG 4   /* the PF_X segments kept as "its own code" (ao_image_is_code) */

enum { AO_SITE_SVC = 1, AO_SITE_TRAP = 2 };

typedef struct ao_site {
    uint64_t addr;      /* the patched instruction, absolute */
    uint32_t insn;      /* what it was */
    uint32_t kind;      /* AO_SITE_* */
    uint64_t stub;      /* its stub, absolute */
} ao_site;

typedef struct ao_chunk {
    uintptr_t dst;
    size_t size;
    void *src;          /* the arena pages behind it */
    int code;
    int mapped;
    int island;         /* a stub island: code, no file contents */
} ao_chunk;

/* Address space a caller has reserved and left unmapped for an image's stub
 * islands: one range before the image and one after it, absolute, not
 * necessarily next to it (empty: lo == hi). */
typedef struct ao_island_space {
    uintptr_t before_lo, before_hi;
    uintptr_t after_lo, after_hi;
} ao_island_space;

typedef struct ao_layout {
    uint64_t vlo, vhi;  /* the pages of the PT_LOAD segments, by vaddr */
    uint64_t align;     /* the largest p_align, at least a page */
    uint16_t type;
} ao_layout;

typedef struct ao_image {
    char name[96];
    uintptr_t base;     /* load bias: where vaddr 0 is */
    uintptr_t lo, hi;   /* absolute page span of the segments */
    ao_chunk chunk[AO_IMG_MAX_CHUNKS];
    int nchunks;
    /* The stub islands used, before and after the image (outside lo..hi;
     * empty: lo == hi): their chunks are among chunk[]. */
    uintptr_t isl_lo[2], isl_hi[2];
    ao_site *sites;    /* sorted by addr: those with stubs of their own */
    unsigned nsites;
    unsigned n_svc, n_trap, n_cntvct;
    /* Traps that share stubs (n_shared of them, none of them in sites):
     * the stubs, and the instruction class each stands for (brk #0 or
     * hlt #0: the signal it ends with). */
    uint64_t trap_stub[AO_IMG_MAX_SHARED];
    uint32_t trap_insn[AO_IMG_MAX_SHARED];
    unsigned n_trap_stubs, n_shared;
    uint16_t type, phnum, phentsize;
    uint64_t entry;     /* absolute */
    uint64_t phdr;      /* absolute address of the program headers, 0 if not mapped */
    /* The injection slots, and the instruction each one's epilogue returns
     * to now (0: none yet). Each serves the code within a branch's reach. */
    unsigned inj_n, inj_next;
    uint64_t inj_slot[AO_INJ_MAX];
    uint64_t inj_target[AO_INJ_MAX];
    /* Its own code: the file part of its code (PF_X, not PF_W) segments,
     * absolute. Where a thread may be stopped and patched, and a handler
     * may send it (ksignal.c); no stub, slot or island is ever there (they
     * go in unmapped gaps and beside the image). */
    unsigned n_xseg;
    uint64_t xseg_lo[AO_IMG_MAX_XSEG], xseg_hi[AO_IMG_MAX_XSEG];
    uint64_t dynamic;   /* absolute, 0 if none */
    uint64_t tls_vaddr; /* PT_TLS, relative */
    char interp[128];   /* PT_INTERP, "" if none */
} ao_image;

/* Reads the layout from the headers. 0 or -1 with err filled. */
int ao_image_layout(const uint8_t *file, size_t size, ao_layout *out, char *err, size_t errlen);

/* Maps the image with its load bias at base. The pages [base + vlo,
 * base + vhi) must be unmapped and inside the image region (the caller
 * reserves them). The svc and trap stubs go in an unmapped gap after code
 * inside that span; an image with none (linked with 4 KiB pages, as Rust's
 * and lld's libraries are) gets stub islands in the space the caller offers
 * (NULL: none): each stub within a branch's reach of its instruction, after
 * the image when it can be, else before it (libLLVM: its code is wider
 * than a branch reaches from either end). When the stubs do not fit or
 * reach so, the traps share stubs (image.c). img->isl_lo and isl_hi say
 * what it took. 0 or -1 with err filled; on failure nothing stays mapped. */
int ao_image_map(ao_image *img, const uint8_t *file, size_t size, uintptr_t base, const ao_island_space *space,
                  const char *name, char *err, size_t errlen);

void ao_image_unmap(ao_image *img);

/* The site whose stub returns to addr (an svc's address + 4), or whose
 * address is addr (a trap). NULL when there is none. */
const ao_site *ao_image_site_by_return(const ao_image *img, uint64_t ret);
const ao_site *ao_image_site_at(const ao_image *img, uint64_t addr);
/* Is stub one of img's shared trap stubs (a trap's literal names it)? 1
 * with *insn the class it stands for, else 0. */
int ao_image_shared_trap(const ao_image *img, uint64_t stub, uint32_t *insn);

/* Writes len bytes at addr in img's code (its own pages or a stub area):
 * each page is unmapped, written through its arena page and mapped again.
 * No thread may run those pages meanwhile (the caller holds every thread
 * of the memory: ksignal.c). 0; -1 when a page could not be written (it
 * is mapped as it was, though an earlier page of a write over two may have
 * been written); AO_CODE_LOST when a page could not be mapped again, even
 * after retries: it stays unmapped, and no thread may ever run that
 * memory's code again (ksignal.c's code_lost). */
#define AO_CODE_LOST (-2)
int ao_image_write_code(ao_image *img, uint64_t addr, const void *data, size_t len);
/* Is addr in img's own code (not its stubs, slots or islands)? */
int ao_image_is_code(const ao_image *img, uint64_t addr);

/* Encodings, exposed for the tests. */
uint32_t ao_enc_b(uint64_t from, uint64_t to);
void ao_write_stub(uint32_t *stub, uint64_t stub_addr, uint64_t literal, uint64_t back_to);
