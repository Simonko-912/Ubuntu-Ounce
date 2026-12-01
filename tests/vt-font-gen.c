/* SPDX-License-Identifier: MIT
 *
 * Generates loader/src/vt_font.c, the on-screen terminal's font: Noto Sans
 * Mono (regular and bold) with Noto Sans Symbols 2 for the symbols Noto Sans
 * Mono lacks, rasterized with FreeType into 16x27-pixel cells at 4 bits per
 * pixel. Both fonts are under the SIL Open Font License 1.1, which the
 * generated file states.
 *
 *   cc -O2 -o build/vt-font-gen tests/vt-font-gen.c $(pkg-config --cflags --libs freetype2)
 *   build/vt-font-gen /usr/share/fonts/noto > loader/src/vt_font.c
 *   build/vt-font-gen /usr/share/fonts/noto preview.pgm   (a sample sheet instead)
 *
 * Block elements (U+2580-259F), braille (U+2800-28FF), the scan lines of
 * DEC's line-drawing set (U+23BA-23BD) and powerline's triangles
 * (U+E0B0-E0B3) are drawn by vt.c itself, so that they fill the cell
 * exactly. Box drawing comes from the font: its lines span Noto's line
 * height, taller than the cell, so they reach every edge and join.
 */
#include <ft2build.h>
#include FT_FREETYPE_H
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 16
#define H 27
#define BASELINE 21     /* rows above the baseline */
#define SIZE_PX 26.0    /* Noto Sans Mono's advance is 0.6 em: 16 px after hinting */
#define GAMMA 1.25      /* coverage^(1/GAMMA): text on a dark screen looks less thin */

/* The code points wanted; each comes from the first font that has it. */
static const uint32_t g_ranges[][2] = {
    {0x0020, 0x007e}, {0x00a0, 0x024f}, /* Latin-1, Latin Extended-A/B */
    {0x02b0, 0x02ff},                   /* spacing modifier letters */
    {0x0370, 0x03ff}, {0x0400, 0x052f}, /* Greek, Cyrillic */
    {0x1e00, 0x1eff},                   /* Latin Extended Additional */
    {0x2000, 0x206f}, {0x2070, 0x209f}, {0x20a0, 0x20c0}, {0x2100, 0x218f},
    {0x2190, 0x21ff}, {0x2200, 0x22ff}, {0x2300, 0x23ff}, {0x2400, 0x243f},
    {0x2460, 0x24ff}, {0x2500, 0x257f}, {0x25a0, 0x25ff}, {0x2600, 0x26ff}, {0x2700, 0x27bf},
    {0x27c0, 0x27ff}, {0x2900, 0x297f}, {0x2b00, 0x2bff},
    {0xfffd, 0xfffd},
};
/* The bold table: the ones bold text mostly uses; the rest is emboldened. */
static const uint32_t g_bold_ranges[][2] = {
    {0x0020, 0x007e}, {0x00a0, 0x024f}, {0x2010, 0x2027}, {0x2190, 0x2199}, {0xfffd, 0xfffd},
};

static int drawn_by_vt(uint32_t cp)
{
    return (cp >= 0x2580 && cp <= 0x259f) || (cp >= 0x2800 && cp <= 0x28ff) || (cp >= 0x23ba && cp <= 0x23bd) ||
           (cp >= 0xe0b0 && cp <= 0xe0b3);
}

/* East Asian wide/fullwidth (two cells): left out, vt.c shows a box. */
static int wide(uint32_t cp)
{
    static const uint32_t r[][2] = {
        {0x231a, 0x231b}, {0x2329, 0x232a}, {0x23e9, 0x23ec}, {0x23f0, 0x23f0}, {0x23f3, 0x23f3},
        {0x25fd, 0x25fe}, {0x2614, 0x2615}, {0x2630, 0x2637}, {0x2648, 0x2653}, {0x267f, 0x267f},
        {0x268a, 0x268f}, {0x2693, 0x2693}, {0x26a1, 0x26a1}, {0x26aa, 0x26ab}, {0x26bd, 0x26be},
        {0x26c4, 0x26c5}, {0x26ce, 0x26ce}, {0x26d4, 0x26d4}, {0x26ea, 0x26ea}, {0x26f2, 0x26f3},
        {0x26f5, 0x26f5}, {0x26fa, 0x26fa}, {0x26fd, 0x26fd}, {0x2705, 0x2705}, {0x270a, 0x270b},
        {0x2728, 0x2728}, {0x274c, 0x274c}, {0x274e, 0x274e}, {0x2753, 0x2755}, {0x2757, 0x2757},
        {0x2795, 0x2797}, {0x27b0, 0x27b0}, {0x27bf, 0x27bf}, {0x2b1b, 0x2b1c}, {0x2b50, 0x2b50},
        {0x2b55, 0x2b55},
    };
    for (size_t i = 0; i < sizeof(r) / sizeof(r[0]); i++)
        if (cp >= r[i][0] && cp <= r[i][1])
            return 1;
    return 0;
}

typedef struct {
    uint32_t cp;
    uint8_t px[H][W];
} glyph;

static FT_Library g_lib;

static FT_Face open_face(const char *dir, const char *name)
{
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FT_Face f;
    if (FT_New_Face(g_lib, path, 0, &f)) {
        fprintf(stderr, "cannot open %s\n", path);
        exit(1);
    }
    FT_Set_Char_Size(f, 0, (FT_F26Dot6)(SIZE_PX * 64), 72, 72);
    return f;
}

/* Renders cp from f into g; mono: the advance is the cell (else centered,
 * and shrunk until it fits). 0 if f has no such glyph. */
static int render(FT_Face f, uint32_t cp, int mono, glyph *g)
{
    if (!FT_Get_Char_Index(f, cp))
        return 0;
    double size = SIZE_PX;
    for (;;) {
        FT_Set_Char_Size(f, 0, (FT_F26Dot6)(size * 64), 72, 72);
        if (FT_Load_Char(f, cp, FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT))
            return 0;
        FT_GlyphSlot s = f->glyph;
        if (mono || (int)s->bitmap.width <= W || size < 12)
            break;
        size -= 1;
    }
    FT_GlyphSlot s = f->glyph;
    memset(g, 0, sizeof(*g));
    g->cp = cp;
    int x0 = mono ? s->bitmap_left + (W - (int)(s->advance.x >> 6)) / 2 : (W - (int)s->bitmap.width) / 2;
    int y0 = BASELINE - s->bitmap_top;
    for (unsigned y = 0; y < s->bitmap.rows; y++)
        for (unsigned x = 0; x < s->bitmap.width; x++) {
            int cx = x0 + (int)x, cy = y0 + (int)y;
            if (cx < 0 || cx >= W || cy < 0 || cy >= H)
                continue;
            double a = s->bitmap.buffer[y * s->bitmap.pitch + x] / 255.0;
            int q = (int)lround(pow(a, 1.0 / GAMMA) * 15.0);
            if (q > g->px[cy][cx])
                g->px[cy][cx] = (uint8_t)q;
        }
    FT_Set_Char_Size(f, 0, (FT_F26Dot6)(SIZE_PX * 64), 72, 72);
    if (cp >= 0x2500 && cp <= 0x257f) {
        /* A box line reaching an edge of the cell must reach it fully, or
         * the joints between cells show (antialiasing fades the edge). */
        for (int y = 0; y < H; y++) {
            if (g->px[y][0] && g->px[y][1] > g->px[y][0])
                g->px[y][0] = g->px[y][1];
            if (g->px[y][W - 1] && g->px[y][W - 2] > g->px[y][W - 1])
                g->px[y][W - 1] = g->px[y][W - 2];
        }
        for (int x = 0; x < W; x++) {
            if (g->px[0][x] && g->px[1][x] > g->px[0][x])
                g->px[0][x] = g->px[1][x];
            if (g->px[H - 1][x] && g->px[H - 2][x] > g->px[H - 1][x])
                g->px[H - 1][x] = g->px[H - 2][x];
        }
    }
    return 1;
}

static glyph *collect(FT_Face *faces, int nfaces, const uint32_t (*ranges)[2], size_t nranges, int *count)
{
    glyph *out = NULL;
    int n = 0, cap = 0;
    for (size_t r = 0; r < nranges; r++)
        for (uint32_t cp = ranges[r][0]; cp <= ranges[r][1]; cp++) {
            if (drawn_by_vt(cp) || wide(cp))
                continue;
            if (n == cap) {
                cap = cap ? cap * 2 : 256;
                out = realloc(out, sizeof(glyph) * (size_t)cap);
            }
            for (int i = 0; i < nfaces; i++)
                if (render(faces[i], cp, i == 0, &out[n])) {
                    n++;
                    break;
                }
        }
    *count = n;
    return out;
}

static void emit(const char *name, glyph *g, int n)
{
    printf("static const uint32_t %s_cp[%d] = {", name, n);
    for (int i = 0; i < n; i++)
        printf("%s0x%x,", i % 12 ? " " : "\n    ", g[i].cp);
    printf("\n};\n\n");
    printf("/* 4 bits per pixel: pixel x of a row in bits 4x..4x+3. */\n");
    printf("static const uint64_t %s_rows[%d] = {", name, n * H);
    int col = 0;
    for (int i = 0; i < n; i++) {
        for (int y = 0; y < H; y++) {
            uint64_t v = 0;
            for (int x = 0; x < W; x++)
                v |= (uint64_t)g[i].px[y][x] << (4 * x);
            char buf[32];
            if (v)
                snprintf(buf, sizeof(buf), "0x%llx,", (unsigned long long)v);
            else
                snprintf(buf, sizeof(buf), "0,");
            int len = (int)strlen(buf);
            if (col + len > 110 || (y == 0)) {
                printf(y == 0 ? "\n    /* U+%04X */ " : "\n    ", g[i].cp);
                col = 4;
            }
            fputs(buf, stdout);
            col += len;
        }
    }
    printf("\n};\n\n");
    printf("const vt_font %s = {%d, %d, %d, %d, %s_cp, %s_rows};\n\n", name, W, H, BASELINE, n, name, name);
}

static void preview(const char *path, glyph *g, int n)
{
    int cols = 64, rows = (n + cols - 1) / cols;
    FILE *f = fopen(path, "wb");
    fprintf(f, "P5\n%d %d\n255\n", cols * W, rows * H);
    for (int r = 0; r < rows; r++)
        for (int y = 0; y < H; y++)
            for (int c = 0; c < cols; c++)
                for (int x = 0; x < W; x++) {
                    int i = r * cols + c;
                    int v = i < n ? g[i].px[y][x] * 17 : 0;
                    if (i < n && (y == BASELINE) && !v)
                        v = 40;   /* the baseline, faintly */
                    fputc(v, f);
                }
    fclose(f);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s FONTDIR [preview.pgm]\n", argv[0]);
        return 2;
    }
    FT_Init_FreeType(&g_lib);
    FT_Face reg = open_face(argv[1], "NotoSansMono-Regular.ttf");
    FT_Face bold = open_face(argv[1], "NotoSansMono-Bold.ttf");
    FT_Face sym = open_face(argv[1], "NotoSansSymbols2-Regular.ttf");
    FT_Face rf[] = {reg, sym}, bf[] = {bold};
    int nr, nb;
    glyph *gr = collect(rf, 2, g_ranges, sizeof(g_ranges) / sizeof(g_ranges[0]), &nr);
    glyph *gb = collect(bf, 1, g_bold_ranges, sizeof(g_bold_ranges) / sizeof(g_bold_ranges[0]), &nb);
    if (argc > 2) {
        preview(argv[2], gr, nr);
        fprintf(stderr, "%d regular glyphs, %d bold\n", nr, nb);
        return 0;
    }
    printf("/* SPDX-License-Identifier: OFL-1.1\n"
           " *\n"
           " * The on-screen terminal's font (vt.c): a rasterization of Noto Sans Mono\n"
           " * (regular and bold) and, for the symbols it lacks, Noto Sans Symbols 2,\n"
           " * into %dx%d-pixel cells at 4 bits per pixel, generated by\n"
           " * tests/vt-font-gen.c with FreeType (light hinting, gamma %.2f). Do not edit.\n"
           " *\n"
           " * Copyright 2022 The Noto Project Authors\n"
           " * (https://github.com/notofonts/latin-greek-cyrillic,\n"
           " * https://github.com/notofonts/symbols).\n"
           " *\n"
           " * This Font Software is licensed under the SIL Open Font License, Version 1.1.\n"
           " * This license is available with a FAQ at: https://openfontlicense.org\n"
           " * (also https://scripts.sil.org/OFL). The font data in this file is a\n"
           " * Modified Version of the Font Software under that license; the rest of\n"
           " * ubuntu-ounce is MIT-licensed and only bundles it, as the OFL permits.\n"
           " * Noto is a trademark of Google LLC.\n"
           " */\n"
           "#include \"vt.h\"\n\n",
           W, H, GAMMA);
    emit("vt_font_regular", gr, nr);
    emit("vt_font_bold", gb, nb);
    fprintf(stderr, "%d regular glyphs, %d bold\n", nr, nb);
    return 0;
}
