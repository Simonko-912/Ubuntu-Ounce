/* SPDX-License-Identifier: MIT
 *
 * Defaults for the hooks in hooks.h: what the loader does without the
 * optional module. A module's strong definition replaces each one.
 */
#include "hooks.h"

#include <stdio.h>
#include <stdlib.h>

const char *k_state_dir;
const char *k_hostfs_dir;
volatile int k_stopping;

/* ---- shutdown ------------------------------------------------------------ */

static struct shutdown_fn {
    void (*fn)(void *);
    void *arg;
} g_shutdown[32];
static int g_nshutdown;

void k_on_shutdown(void (*fn)(void *), void *arg)
{
    if (g_nshutdown < 32)
        g_shutdown[g_nshutdown++] = (struct shutdown_fn){fn, arg};
}

void k_shutdown_run(void)
{
    k_stopping = 1;
    while (g_nshutdown > 0) {
        struct shutdown_fn s = g_shutdown[--g_nshutdown];
        s.fn(s.arg);
    }
}

/* ---- storage --------------------------------------------------------------- */

__attribute__((weak)) int persist_boot(void) { return 0; }
__attribute__((weak)) void persist_sync(int wait) { (void)wait; }
__attribute__((weak)) long persist_statfs(task *t, uint64_t nr, const uint64_t a[6], int *handled)
{
    (void)t;
    (void)nr;
    (void)a;
    *handled = 0;
    return 0;
}
__attribute__((weak)) vnode *hostfs_root(void) { return NULL; }

/* ---- network (sock.c overrides it) ------------------------------------------- */

__attribute__((weak)) void net_init(void) {}

/* ---- devices ----------------------------------------------------------------- */

__attribute__((weak)) void gfx_boot(void) {}

/* ---- the GPU (gpu_nx.c overrides these on the console) ------------------------- */

__attribute__((weak)) long ao_hostcall(ao_thread *th, uint64_t op, uint64_t iface, uint64_t abi, uint64_t out)
{
    (void)th;
    (void)op;
    (void)iface;
    (void)abi;
    (void)out;
    return -LX_ENOSYS;   /* as Linux answers: the guest driver says VK_ERROR_INCOMPATIBLE_DRIVER */
}
__attribute__((weak)) void gpu_mm_destroy(mm *m) { (void)m; }
__attribute__((weak)) int gpu_is_open(void) { return 0; }
__attribute__((weak)) int gpu_built_in(void) { return 0; }
__attribute__((weak)) int gpu_configure(int enabled, int open_at_boot, const char *dir, char *const *env,
                                        uint64_t mem_bytes)
{
    (void)enabled;
    (void)open_at_boot;
    (void)dir;
    (void)env;
    (void)mem_bytes;
    return -1;
}

/* ---- the console's screen ------------------------------------------------------ */

__attribute__((weak)) void localterm_boot(void) {}
__attribute__((weak)) void localterm_frame(void *pad) { (void)pad; }
__attribute__((weak)) void localterm_output(const char *buf, size_t len)
{
    /* Without the on-screen terminal: the raw text, as before. */
    fwrite(buf, 1, len, stdout);
}

/* ---- the display (display_nx.c / display_host.c override these) ----------------- */
#include "display.h"

__attribute__((weak)) void display_register(int vt, display_surface *s) { (void)vt; (void)s; }
__attribute__((weak)) void display_unregister(int vt) { (void)vt; }
__attribute__((weak)) int display_active(void) { return 1; }
__attribute__((weak)) void display_switch(int vt) { (void)vt; }
__attribute__((weak)) void display_size(int *width, int *height)
{
    *width = 1920;
    *height = 1080;
}
__attribute__((weak)) void display_gpu_opening(void) {}
__attribute__((weak)) void display_subscribe(int vt, void (*fn)(const display_event *e, void *arg), void *arg)
{
    (void)vt;
    (void)fn;
    (void)arg;
}
