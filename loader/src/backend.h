/* SPDX-License-Identifier: MIT
 *
 * What the loader needs from the platform. Two implementations:
 *   backend_nx.c   - the console: kaiHEN's RO maps code (MapJitCode),
 *                    svcMapMemory maps data, both in the stack region;
 *   backend_host.c - the PC, under qemu-aarch64: the same rules, with mmap.
 *
 * The image region: an image's code and its data must sit at fixed offsets
 * from each other (aarch64 code reaches its data with adrp). On the console
 * the only region where a program may place both code (RO, through
 * svcMapProcessCodeMemory) and writable memory (svcMapMemory) at addresses
 * of its choosing is the stack region (2 GiB). Images live there.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define AO_PAGE 0x1000UL

enum { BE_PROT_NONE = 0, BE_PROT_R = 1, BE_PROT_RW = 3 };

/* arena_bytes: the most Linux programs may use; 0: as much as the host
 * allows (on the console, the game's heap less a reserve). */
int  be_init(size_t arena_bytes);
/* Before be_init: another allocator takes from the host's heap too (the
 * console's GPU, gpu=1: OunceVK). The automatic arena (arena_bytes 0)
 * leaves extra_bytes of it free besides the loader's reserve (gpu_mem_mb),
 * and the arena takes no chunk that would leave the heap less than the
 * loader's reserve: the other allocator may have taken more than was left
 * to it, and the loader's own memory must still be there. */
void be_share_heap(size_t extra_bytes);
void be_shutdown(void);
/* What one allocation could take from the host's heap at start-up. */
size_t be_heap_available(void);
/* The heap the loader keeps for itself (console: max(10 %, 768 MiB) of what
 * was free at be_init, whatever the arena's size); 0 on the PC, whose host
 * has no such limit. */
size_t be_loader_reserve(void);

/* The image region. */
void be_region_bounds(uintptr_t *lo, uintptr_t *hi);
/* Reserves size bytes at an address aligned to align (a power of two >= a
 * page). NULL when the region is full. */
void *be_span_reserve(size_t size, size_t align);
/* Reserves exactly [addr, addr + size), or fails (-1). */
int  be_span_reserve_at(void *addr, size_t size);
void be_span_release(void *addr, size_t size);

/* RX code at dst, from the arena pages at src (which become inaccessible
 * until unmapped). src's data cache must be clean (be_clean_dcache). */
int  be_map_code(void *dst, void *src, size_t size);
int  be_unmap_code(void *dst, void *src, size_t size);
/* RW memory at dst that aliases the arena pages at src. */
int  be_map_data(void *dst, void *src, size_t size);
int  be_unmap_data(void *dst, void *src, size_t size);
void be_clean_dcache(void *addr, size_t size);
void be_sync_icache(void *addr, size_t size);

/* The arena: page-aligned memory from the heap, zero when handed out. */
void *be_pages_alloc(size_t size);
void  be_pages_free(void *addr, size_t size);
/* Exactly these pages, if they are free arena pages (zeroed): shared
 * memory's pages go where a mapping needs them (shm.c). 0, or -1. And
 * owner's headroom (size 0: none): free pages handed out last, for it to
 * grow into by claims. */
int   be_pages_claim(void *addr, size_t size);
void  be_pages_soft(const void *owner, void *addr, size_t size);
/* Permission of whole pages of the arena; the range must have one
 * permission now (the console's rule). */
int   be_pages_protect(void *addr, size_t size, int prot);
void  be_arena_stats(size_t *total, size_t *used);

/* Time and a little more. */
uint64_t be_monotonic_ns(void);
uint64_t be_realtime_ns(void);
void be_random(void *buf, size_t len);

/* Results: 0 or a platform code (the console's Result), never errno. */
const char *be_name(void);
