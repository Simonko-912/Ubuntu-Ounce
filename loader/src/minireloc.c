/* SPDX-License-Identifier: MIT
 *
 * A minimal relocator for the probe and the PC tests: RELATIVE, RELR,
 * ABS64, GLOB_DAT and JUMP_SLOT, with undefined symbols resolved by the
 * caller. The loader itself never uses it: glibc's ld.so relocates.
 */
#include "minireloc.h"
#include "ao_elf.h"

#include <stdio.h>
#include <string.h>

#define SHT_DYNSYM 11

#define FAIL(...)                                    \
    do {                                             \
        if (err)                                     \
            snprintf(err, errlen, __VA_ARGS__);      \
        return -1;                                   \
    } while (0)

static int in_data(const ao_image *img, uint64_t a)
{
    for (int i = 0; i < img->nchunks; i++)
        if (!img->chunk[i].code && a >= img->chunk[i].dst && a + 8 <= img->chunk[i].dst + img->chunk[i].size)
            return 1;
    return 0;
}

int ao_minireloc(const ao_image *img, ao_resolver res, void *ctx, char *err, size_t errlen)
{
    if (!img->dynamic)
        return 0;
    const Elf64_Dyn *d = (const Elf64_Dyn *)img->dynamic;
    uint64_t rela = 0, relasz = 0, jmprel = 0, pltrelsz = 0, relr = 0, relrsz = 0, symtab = 0, strtab = 0;
    for (; d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
        case DT_RELA: rela = d->d_val; break;
        case DT_RELASZ: relasz = d->d_val; break;
        case DT_JMPREL: jmprel = d->d_val; break;
        case DT_PLTRELSZ: pltrelsz = d->d_val; break;
        case DT_RELR: relr = d->d_val; break;
        case DT_RELRSZ: relrsz = d->d_val; break;
        case DT_SYMTAB: symtab = d->d_val; break;
        case DT_STRTAB: strtab = d->d_val; break;
        }
    }
    const uint64_t base = img->base;

    if (relr) {
        const uint64_t *r = (const uint64_t *)(base + relr);
        uint64_t *where = NULL;
        for (uint64_t i = 0; i < relrsz / 8; i++) {
            uint64_t e = r[i];
            if (!(e & 1)) {
                where = (uint64_t *)(base + e);
                if (!in_data(img, (uint64_t)where))
                    FAIL("RELR target %#llx is not writable", (unsigned long long)e);
                *where++ += base;
            } else {
                if (!where)
                    FAIL("RELR bitmap before an address");
                for (int b = 0; (e >>= 1) != 0; b++)
                    if (e & 1) {
                        if (!in_data(img, (uint64_t)&where[b]))
                            FAIL("RELR target is not writable");
                        where[b] += base;
                    }
                where += 63;
            }
        }
    }

    const struct {
        uint64_t at, size;
    } tables[2] = {{rela, relasz}, {jmprel, pltrelsz}};
    for (int t = 0; t < 2; t++) {
        if (!tables[t].at)
            continue;
        const Elf64_Rela *r = (const Elf64_Rela *)(base + tables[t].at);
        for (uint64_t i = 0; i < tables[t].size / sizeof(*r); i++) {
            uint64_t where = base + r[i].r_offset;
            uint32_t type = ELF64_R_TYPE(r[i].r_info), si = ELF64_R_SYM(r[i].r_info);
            if (!in_data(img, where))
                FAIL("relocation at %#llx is not writable (text relocation?)", (unsigned long long)r[i].r_offset);
            uint64_t val = 0;
            if (type == R_AARCH64_RELATIVE) {
                *(uint64_t *)where = base + r[i].r_addend;
                continue;
            }
            if (type != R_AARCH64_ABS64 && type != R_AARCH64_GLOB_DAT && type != R_AARCH64_JUMP_SLOT)
                FAIL("relocation type %u is not supported here", type);
            if (si) {
                const Elf64_Sym *s = (const Elf64_Sym *)(base + symtab) + si;
                const char *name = (const char *)(base + strtab + s->st_name);
                if (s->st_shndx)
                    val = base + s->st_value;
                else if (!(val = res ? res(name, ctx) : 0) && (s->st_info >> 4) != 2 /* STB_WEAK */)
                    FAIL("undefined symbol %s", name);
            }
            *(uint64_t *)where = val + r[i].r_addend;
        }
    }
    return 0;
}

uint64_t ao_minisym(const ao_image *img, const uint8_t *file, size_t size, const char *name)
{
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)file;
    if (!eh->e_shoff || eh->e_shentsize != sizeof(Elf64_Shdr) || eh->e_shoff > size ||
        (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) > size - eh->e_shoff)
        return 0;
    const Elf64_Shdr *sh = (const Elf64_Shdr *)(file + eh->e_shoff);
    for (int i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_type != SHT_DYNSYM || sh[i].sh_link >= eh->e_shnum)
            continue;
        const Elf64_Shdr *st = &sh[sh[i].sh_link];
        if (sh[i].sh_offset > size || sh[i].sh_size > size - sh[i].sh_offset || st->sh_offset > size ||
            st->sh_size > size - st->sh_offset)
            return 0;
        const Elf64_Sym *sym = (const Elf64_Sym *)(file + sh[i].sh_offset);
        const char *str = (const char *)file + st->sh_offset;
        for (uint64_t k = 0; k < sh[i].sh_size / sizeof(*sym); k++)
            if (sym[k].st_shndx && sym[k].st_name < st->sh_size &&
                strncmp(str + sym[k].st_name, name, st->sh_size - sym[k].st_name) == 0)
                return img->base + sym[k].st_value;
    }
    return 0;
}
