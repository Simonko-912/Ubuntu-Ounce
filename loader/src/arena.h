/* SPDX-License-Identifier: MIT */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef void *(*arena_chunk_alloc_fn)(size_t bytes);           /* page-aligned host memory, or NULL */
typedef void (*arena_chunk_free_fn)(void *base, size_t bytes);

/* limit: the most the arena may take from the host; chunk_bytes: how much
 * it takes at a time. One chunk is taken at once: -1 if that fails. */
int    arena_init(size_t limit, size_t chunk_bytes, arena_chunk_alloc_fn alloc, arena_chunk_free_fn fr);
void  *arena_alloc(size_t bytes);           /* zeroed pages, or NULL */
void   arena_free(void *addr, size_t bytes);
int    arena_claim(void *addr, size_t bytes);   /* exactly these free pages, zeroed: 0, or -1 */
/* owner's headroom (one each; bytes 0: none): free pages arena_alloc hands
 * out last, kept for owner's arena_claim. */
void   arena_soft(const void *owner, void *addr, size_t bytes);
int    arena_contains(const void *addr, size_t bytes);
void   arena_stats(size_t *total, size_t *used);   /* total: the limit */
/* Gives every chunk back; before_free sees each one first. */
void   arena_shutdown(void (*before_free)(void *base, size_t bytes));
