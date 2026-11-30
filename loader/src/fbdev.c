/* SPDX-License-Identifier: MIT
 *
 * /dev/fb0: Linux's framebuffer device (linux/fb.h).
 *
 * The framebuffer is one buffer of the loader's memory (the arena), made
 * at the first open and never freed: mmap hands out the buffer itself
 * (fops.mmap; mm.c maps it as VMA_DEVICE). It is XRGB8888, packed
 * (line_length = xres_virtual * 4), and big enough for 1920x1080 twice, so
 * a program may pan between two pages (FBIOPAN_DISPLAY, yres_virtual up to
 * 2160). The default mode is 1280x720: software drawing at 1080p costs
 * more than twice as much for every frame. FBIOPUT_VSCREENINFO sets any
 * mode up to 1920x1080 (xorg.conf's Modes, or fbset).
 *
 * The visible part is virtual terminal 7's surface (display.h): the display
 * scales it to the screen while VT 7 is shown. Writes into mapped memory
 * cannot be seen from here, so the ticker (gfx.c) marks the surface dirty
 * once a frame while VT 7 is shown, the buffer is mapped and anything may
 * have drawn: a system call was made since the last frame (a program that
 * draws makes system calls before and after it does), and one frame after.
 * A loader without that count (k_syscall_count) marks every frame.
 */
#include "gfx.h"
#include "backend.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FB_MAX_W 1920
#define FB_MAX_H 1080
#define FB_MAX_VW FB_MAX_W
#define FB_MAX_VH (2 * FB_MAX_H)
#define FB_BYTES ((size_t)FB_MAX_VW * FB_MAX_VH * 4)
/* Allocated beyond FB_BYTES (never mapped or read by programs): the
 * display may read the surface while a mode change is half done, with a
 * row longer than the stride (see update_surface). */
#define FB_SLACK ((size_t)FB_MAX_VW * 4 * 2)
#define FB_DEFAULT_W 1280
#define FB_DEFAULT_H 720
#define FB_FRAME_NS 16666667ULL

/* Counted by the system call entry (sys.c), when it does. */
extern volatile uint64_t k_syscall_count __attribute__((weak));

static uint8_t *g_mem;              /* FB_BYTES, page-aligned */
static lx_fb_var g_var;
static display_surface g_surface;
static uint16_t g_cmap[4][256];
static int g_opens;
static int g_mapped;                /* mapped since the last close of every file */
static int g_blank;
static volatile unsigned g_gen;     /* bumped by write(), panning and mode changes */

/* Standard timings (CEA-861) for the common 16:9 sizes, others by a
 * 60 Hz estimate: programs read a refresh rate from them. */
static void set_timings(lx_fb_var *v)
{
    if (v->xres == 1920 && v->yres == 1080) {
        v->pixclock = 6734;   /* 148.5 MHz */
        v->left_margin = 148, v->right_margin = 88, v->hsync_len = 44;
        v->upper_margin = 36, v->lower_margin = 4, v->vsync_len = 5;
    } else if (v->xres == 1280 && v->yres == 720) {
        v->pixclock = 13468;  /* 74.25 MHz */
        v->left_margin = 220, v->right_margin = 110, v->hsync_len = 40;
        v->upper_margin = 20, v->lower_margin = 5, v->vsync_len = 5;
    } else {
        v->left_margin = 48, v->right_margin = 16, v->hsync_len = 32;
        v->upper_margin = 6, v->lower_margin = 3, v->vsync_len = 5;
        uint64_t htotal = v->xres + 96, vtotal = v->yres + 14;
        uint64_t hz = htotal * vtotal * 60;
        v->pixclock = (uint32_t)(1000000000000ULL / (hz ? hz : 1));
    }
    v->sync = 0;
    v->vmode = LX_FB_VMODE_NONINTERLACED;
}

static void set_format(lx_fb_var *v)
{
    v->bits_per_pixel = 32;
    v->grayscale = 0;
    v->red = (lx_fb_bitfield){16, 8, 0};
    v->green = (lx_fb_bitfield){8, 8, 0};
    v->blue = (lx_fb_bitfield){0, 8, 0};
    v->transp = (lx_fb_bitfield){0, 0, 0};
    v->nonstd = 0;
    v->accel_flags = 0;
    v->rotate = 0;
    v->colorspace = 0;
    v->height = v->width = 0xffffffffu;   /* the size in mm: unknown (docked or not) */
}

static void fill_fix(lx_fb_fix *x)
{
    memset(x, 0, sizeof(*x));
    snprintf(x->id, sizeof(x->id), "ounce-fb");
    x->smem_start = (uint64_t)(uintptr_t)g_mem;
    x->smem_len = (uint32_t)FB_BYTES;
    x->type = LX_FB_TYPE_PACKED_PIXELS;
    x->visual = LX_FB_VISUAL_TRUECOLOR;
    x->xpanstep = 1;
    x->ypanstep = 1;
    x->line_length = g_var.xres_virtual * 4;
}

/* The surface follows the mode. Its fields change one at a time while the
 * display may read them: every mix of old and new stays inside the buffer
 * and its slack (each limit holds for the old mode and the new one). */
static void update_surface(void)
{
    g_surface.stride = (int)g_var.xres_virtual;
    g_surface.pixels = (uint32_t *)(g_mem + ((size_t)g_var.yoffset * g_var.xres_virtual + g_var.xoffset) * 4);
    g_surface.width = (int)g_var.xres;
    g_surface.height = (int)g_var.yres;
    g_gen++;
    g_surface.dirty = 1;
}

int fbdev_alloc(void)
{
    if (g_mem)
        return 0;
    g_mem = be_pages_alloc(FB_BYTES + FB_SLACK);
    if (!g_mem) {
        klog("fb0: no memory for the framebuffer (%zu KiB)", FB_BYTES >> 10);
        return -LX_ENOMEM;
    }
    for (int i = 0; i < 256; i++)
        g_cmap[0][i] = g_cmap[1][i] = g_cmap[2][i] = (uint16_t)(i * 0x101), g_cmap[3][i] = 0;
    update_surface();
    return 0;
}

display_surface *fbdev_surface(void) { return g_mem ? &g_surface : NULL; }
int fbdev_in_use(void) { return g_opens > 0; }

void fbdev_mode(int *w, int *h)
{
    *w = (int)g_var.xres;
    *h = (int)g_var.yres;
}

/* Checks (and completes) a mode: 0, or -LX_EINVAL. */
static int check_var(lx_fb_var *v)
{
    if (v->bits_per_pixel != 32 && v->bits_per_pixel != 24 && v->bits_per_pixel != 0)
        return -LX_EINVAL;
    if (v->grayscale > 1 || v->nonstd)
        return -LX_EINVAL;
    if (!v->xres || !v->yres || v->xres > FB_MAX_W || v->yres > FB_MAX_H)
        return -LX_EINVAL;
    if (v->xres_virtual < v->xres)
        v->xres_virtual = v->xres;
    if (v->yres_virtual < v->yres)
        v->yres_virtual = v->yres;
    if (v->xres_virtual > FB_MAX_VW || v->yres_virtual > FB_MAX_VH)
        return -LX_EINVAL;
    if (v->xoffset > v->xres_virtual - v->xres || v->yoffset > v->yres_virtual - v->yres)
        v->xoffset = v->yoffset = 0;
    set_format(v);
    /* No timings at all (fbset -g): standard ones. Timings given are kept
     * as they are (X checks that they come back unchanged). */
    if (!v->pixclock && !v->left_margin && !v->right_margin && !v->hsync_len && !v->upper_margin &&
        !v->lower_margin && !v->vsync_len)
        set_timings(v);
    return 0;
}

/* ---- the file -------------------------------------------------------------- */

static long fb_pread(kfile *f, void *buf, size_t len, uint64_t off)
{
    (void)f;
    if (off >= FB_BYTES)
        return 0;
    if (len > FB_BYTES - off)
        len = FB_BYTES - off;
    memcpy(buf, g_mem + off, len);
    return (long)len;
}

static long fb_pwrite(kfile *f, const void *buf, size_t len, uint64_t off)
{
    (void)f;
    if (off > FB_BYTES)
        return -LX_EFBIG;
    if (off == FB_BYTES)
        return len ? -LX_ENOSPC : 0;
    if (len > FB_BYTES - off)
        len = FB_BYTES - off;
    memcpy(g_mem + off, buf, len);
    g_gen++;
    return (long)len;
}

static long fb_read(kfile *f, void *buf, size_t len)
{
    long r = fb_pread(f, buf, len, f->pos);
    if (r > 0)
        f->pos += (uint64_t)r;
    return r;
}

static long fb_write(kfile *f, const void *buf, size_t len)
{
    long r = fb_pwrite(f, buf, len, f->pos);
    if (r > 0)
        f->pos += (uint64_t)r;
    return r;
}

static long fb_mmap(kfile *f, uint64_t off, size_t len, int prot, uintptr_t *addr)
{
    (void)f;
    (void)prot;
    if (off > FB_BYTES || len > FB_BYTES - off)
        return -LX_EINVAL;
    *addr = (uintptr_t)(g_mem + off);
    g_mapped = 1;
    g_gen++;
    return 0;
}

static long cmap_io(uint64_t arg, int put)
{
    lx_fb_cmap c;
    if (copy_from_user(&c, arg, sizeof(c)))
        return -LX_EFAULT;
    if (c.start >= 256 || c.len > 256 - c.start)
        return -LX_EINVAL;
    uint64_t ptr[4] = {c.red, c.green, c.blue, c.transp};
    for (int k = 0; k < 4; k++) {
        if (!ptr[k]) {
            if (k < 3)
                return -LX_EFAULT;
            continue;
        }
        size_t bytes = (size_t)c.len * 2;
        int rc = put ? copy_from_user(&g_cmap[k][c.start], ptr[k], bytes)
                     : copy_to_user(ptr[k], &g_cmap[k][c.start], bytes);
        if (rc)
            return -LX_EFAULT;
    }
    return 0;
}

static long wait_vsync(void)
{
    uint64_t now = k_now_ns();
    uint64_t next = (now / FB_FRAME_NS + 1) * FB_FRAME_NS;
    while ((now = k_now_ns()) < next) {
        if (gfx_must_stop() || k_signal_interrupts(k_current()))
            return -LX_EINTR;
        k_poll_sleep((int64_t)(next - now));
    }
    return 0;
}

static long fb_ioctl(kfile *f, unsigned long req, uint64_t arg)
{
    (void)f;
    switch (req) {
    case LX_FBIOGET_VSCREENINFO:
        return copy_to_user(arg, &g_var, sizeof(g_var)) ? -LX_EFAULT : 0;
    case LX_FBIOPUT_VSCREENINFO: {
        lx_fb_var v;
        if (copy_from_user(&v, arg, sizeof(v)))
            return -LX_EFAULT;
        int rc = check_var(&v);
        if (rc)
            return rc;
        if ((v.activate & LX_FB_ACTIVATE_MASK) != LX_FB_ACTIVATE_TEST) {
            int changed = v.xres != g_var.xres || v.yres != g_var.yres || v.xres_virtual != g_var.xres_virtual;
            v.activate = 0;
            g_var = v;
            update_surface();
            if (changed)
                klog("fb0: mode %ux%u (virtual %ux%u)", v.xres, v.yres, v.xres_virtual, v.yres_virtual);
        }
        return copy_to_user(arg, &v, sizeof(v)) ? -LX_EFAULT : 0;
    }
    case LX_FBIOGET_FSCREENINFO: {
        lx_fb_fix x;
        fill_fix(&x);
        return copy_to_user(arg, &x, sizeof(x)) ? -LX_EFAULT : 0;
    }
    case LX_FBIOPAN_DISPLAY: {
        lx_fb_var v;
        if (copy_from_user(&v, arg, sizeof(v)))
            return -LX_EFAULT;
        if (v.xoffset > g_var.xres_virtual - g_var.xres || v.yoffset > g_var.yres_virtual - g_var.yres)
            return -LX_EINVAL;
        g_var.xoffset = v.xoffset;
        g_var.yoffset = v.yoffset;
        update_surface();
        return 0;
    }
    case LX_FBIOGETCMAP:
        return cmap_io(arg, 0);
    case LX_FBIOPUTCMAP:
        return cmap_io(arg, 1);
    case LX_FBIOBLANK:
        g_blank = (int)arg;
        return 0;
    case LX_FBIO_WAITFORVSYNC:
        return wait_vsync();
    case LX_FBIOGET_VBLANK: {
        lx_fb_vblank vb;
        memset(&vb, 0, sizeof(vb));
        vb.flags = LX_FB_VBLANK_HAVE_COUNT;
        vb.count = (uint32_t)(k_now_ns() / FB_FRAME_NS);
        return copy_to_user(arg, &vb, sizeof(vb)) ? -LX_EFAULT : 0;
    }
    case LX_FBIOGET_CON2FBMAP: {
        lx_fb_con2fbmap m;
        if (copy_from_user(&m, arg, sizeof(m)))
            return -LX_EFAULT;
        m.framebuffer = 0;
        return copy_to_user(arg, &m, sizeof(m)) ? -LX_EFAULT : 0;
    }
    case LX_FBIOPUT_CON2FBMAP:
        return 0;
    }
    return -LX_ENOTTY;
}

static int fb_poll(kfile *f)
{
    (void)f;
    return LX_POLLIN | LX_POLLOUT | LX_POLLRDNORM | LX_POLLWRNORM;
}

static void fb_close(kfile *f)
{
    (void)f;
    if (--g_opens == 0)
        g_mapped = 0;
}

static const fops fb_fops = {
    .read = fb_read,
    .write = fb_write,
    .pread = fb_pread,
    .pwrite = fb_pwrite,
    .ioctl = fb_ioctl,
    .poll = fb_poll,
    .close = fb_close,
    .mmap = fb_mmap,
};

int fbdev_open(kfile *f)
{
    int rc = fbdev_alloc();
    if (rc)
        return rc;
    f->ops = &fb_fops;
    f->priv = NULL;
    g_opens++;
    gfx_vt7_attach();
    gfx_start_ticker();
    return 0;
}

/* ---- the ticker ------------------------------------------------------------ */

void fbdev_tick(uint64_t now)
{
    static uint64_t last_frame, last_calls;
    static unsigned last_gen;
    static int trailing;
    if (!g_mem || now - last_frame < FB_FRAME_NS - GFX_TICK_NS / 2)
        return;
    last_frame = now;
    int changed = g_gen != last_gen;
    last_gen = g_gen;
    if (g_mapped && g_opens > 0) {
        if (&k_syscall_count) {
            uint64_t c = k_syscall_count;
            changed |= c != last_calls;
            last_calls = c;
        } else {
            changed = 1;
        }
    }
    if (changed)
        trailing = 2;
    if (trailing > 0 && gfx_vt_active() == GFX_VT) {
        trailing--;
        g_surface.dirty = 1;
    }
}

void fbdev_boot(void)
{
    memset(&g_var, 0, sizeof(g_var));
    g_var.xres = g_var.xres_virtual = FB_DEFAULT_W;
    g_var.yres = g_var.yres_virtual = FB_DEFAULT_H;
    set_format(&g_var);
    set_timings(&g_var);
}
