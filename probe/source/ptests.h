/* SPDX-License-Identifier: MIT */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* Provided by the platform's main (main.c on the console, host/main_host.c
 * on the PC). */
void pt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void pt_progress(const char *step);  /* a breadcrumb before a step that may end the process */
int  pt_query(uintptr_t addr, char *out, size_t n);
int  pt_set_perm(uintptr_t addr, size_t size, int perm);   /* 0 none, 1 R, 3 RW */
int  pt_read_file(const char *name, uint8_t **data, size_t *size);

/* The tests; each returns 0 when it passed. They run on a thread whose
 * ao_thread context is current (pt_thread_init). */
struct ao_thread;
void pt_thread_init(struct ao_thread *t);
int  pt_test_synthetic(void);
int  pt_test_region_perm(void);
int  pt_test_payload(void);
int  pt_test_zlib(void);
int  pt_test_glibc_map(void);
int  pt_test_scale(void);
