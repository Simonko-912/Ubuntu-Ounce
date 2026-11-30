/* SPDX-License-Identifier: MIT */
#pragma once
#include "image.h"

typedef uint64_t (*ao_resolver)(const char *name, void *ctx);

/* Applies the image's relocations; undefined symbols come from res. */
int ao_minireloc(const ao_image *img, ao_resolver res, void *ctx, char *err, size_t errlen);
/* The absolute address of a defined dynamic symbol, or 0. */
uint64_t ao_minisym(const ao_image *img, const uint8_t *file, size_t size, const char *name);
