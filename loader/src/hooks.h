/* SPDX-License-Identifier: MIT
 *
 * Hook points between the core and the optional modules. Each hook has a
 * weak default (hooks_default.c, or next to the code that calls it); a
 * module overrides it with a strong definition of the same name.
 */
#pragma once
#include "kernel.h"

/* ---- configuration, set by the platform's main before vfs_init ---------- */
/* Where saved changes to the root file system live (console:
 * "sdmc:/switch/ubuntu-ounce/state"); NULL: nothing is saved. */
extern const char *k_state_dir;
/* A host directory mounted at /mnt/sd (console: "sdmc:/"); NULL: none. */
extern const char *k_hostfs_dir;

/* ---- shutdown ------------------------------------------------------------ */
/* Set once the loader is leaving: service threads end their loops. */
extern volatile int k_stopping;
/* Registers fn to run (in reverse order) when the loader shuts down, with
 * k_lock not held. */
void k_on_shutdown(void (*fn)(void *), void *arg);
void k_shutdown_run(void);

/* ---- storage (persist.c, hostfs.c) -------------------------------------- */
/* After the root file system is up: applies the changes saved in
 * k_state_dir. 0, or -1 (then the base image alone is used). */
int  persist_boot(void);
/* Saves what changed. wait: 1 = finish before returning (sync, shutdown);
 * 0 = soon (fsync). Called with k_lock held. */
void persist_sync(int wait);
/* statfs/fstatfs of the root file system and /mnt/sd; *handled = 0 leaves
 * the call to the core (the memory pool's figures). */
long persist_statfs(task *t, uint64_t nr, const uint64_t a[6], int *handled);
/* The file system of k_hostfs_dir, mounted at /mnt/sd; NULL: none. */
vnode *hostfs_root(void);

/* ---- devices (graphics) ---------------------------------------------------- */
/* Called once after vfs_init: registers /dev/fb0, /dev/input/... */
void gfx_boot(void);
/* /dev/<path> (one directory level allowed: "input/event0"). */
int  synth_register_dev(const char *path, uint32_t mode, int (*open)(kfile *f), unsigned major, unsigned minor);
/* A read-only text file at an absolute path under /proc or /sys. */
int  synth_register_text(const char *abs_path, const char *content);
/* The same, its text made at each open by gen (malloc'd into *out; 0 or
 * -LX_errno, which the open returns); and a symbolic link. */
typedef int (*synth_gen_fn)(task *t, void *arg, char **out, size_t *len);
int  synth_register_gen(const char *abs_path, synth_gen_fn gen, void *arg);
int  synth_register_link(const char *abs_path, const char *target);

/* ---- the console's screen and local input (localterm) -------------------- */
/* Called once on the console after the terminal is listening. */
void localterm_boot(void);
/* Called by the console's main loop once per frame, with its PadState. */
void localterm_frame(void *pad);
/* Text the terminal shows (what the shell prints): the screen's copy. */
void localterm_output(const char *buf, size_t len);

/* ---- the GPU (gpu_nx.c: the console, unless built with AO_GPU=0) ---------- */
/* AO_NR_HOSTCALL (gpu/ao_gpu_abi.h): the guest Vulkan driver asks for
 * OunceVK's table. With k_lock held, from k_syscall. The weak default
 * answers -LX_ENOSYS: the PC, and an NRO without the GPU. */
long ao_hostcall(ao_thread *th, uint64_t op, uint64_t iface, uint64_t abi, uint64_t out);
/* mm_destroy, with k_lock held: the GPU objects the process left go to the
 * GPU thread, which destroys them (never under k_lock). */
void gpu_mm_destroy(mm *m);
/* 1 once OunceVK has been asked to open the GPU, whatever came of it: the
 * display then never falls back to libounce's framebufferBegin, and the
 * quit and a fork's hold leave threads that run loader code alone (the
 * quit only until its deadline). */
int  gpu_is_open(void);
/* 1 when this build has the GPU (OunceVK linked in). */
int  gpu_built_in(void);
/* nx/main.c, after k_init: gpu=1 in ubuntu-ounce.cfg (enabled), whether to
 * open the GPU now rather than at the first hostcall (gpu_fb=0), the app's
 * folder (Mesa's messages go to mesa.log there), the gpu_env= lines
 * (NAME=VALUE, NULL-terminated) to set before OunceVK starts, and
 * gpu_mem_mb in bytes (the heap programs are told the GPU has; 0: what
 * OunceVK says). Registers the GPU's shutdown, which runs before the
 * display's. 0, or -1 without the GPU (the weak default). */
int  gpu_configure(int enabled, int open_at_boot, const char *dir, char *const *env, uint64_t mem_bytes);
