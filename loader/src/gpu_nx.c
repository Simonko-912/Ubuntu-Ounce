/* SPDX-License-Identifier: MIT
 *
 * The GPU for Linux programs, on the console (`make AO_GPU=0` leaves this
 * file out, and the hooks' weak defaults answer instead). OunceVK, the
 * devkit's Vulkan driver (Mesa's NVK with a Switch 2 backend), is linked
 * into the NRO; the guest driver /usr/lib/libvulkan_ounce.so reaches it
 * through one system call, AO_NR_HOSTCALL (gpu/ao_gpu_abi.h). It is off
 * unless ubuntu-ounce.cfg says gpu=1.
 *
 * The GPU thread. OunceVK ties the GPU to the thread that enumerates the
 * physical devices first, and closes it when its last VkInstance goes. So
 * a loader thread of its own opens it, at the first hostcall (or at boot
 * with gpu_fb=0), with an "anchor" instance that lives until the quit, and
 * checks it (a 1 MiB fill read back). Then it destroys what programs left
 * behind when their memory goes (the reaper), and at the quit everything,
 * the anchor last.
 *
 * The host table (struct ao_vk_host). The hostcall hands the guest driver
 * its address; from then on guest code calls OunceVK directly: one address
 * space, one calling convention, and OunceVK has no svc of its own and
 * uses TPIDRRO_EL0 only, which every guest thread has (it is a libounce
 * thread). OunceVK's handles pass through unchanged. The table's lookups
 * give OunceVK's own functions, except where the loader must take part:
 *   - thunks for making and destroying instances and devices. They keep a
 *     record per program (struct mm's gpu), so that what a program leaves
 *     is destroyed when its memory goes (mm_destroy, every path): each
 *     device with the instance it came from (the one whose
 *     vkEnumeratePhysicalDevices listed its physical device) and with its
 *     queues. An instance the program destroys while a device of it lives
 *     goes with the last such device (OunceVK's devices read their
 *     instance's physical device until they are gone);
 *   - thunks for the waits with no end of their own: vkWaitForFences,
 *     vkWaitSemaphores, vkQueueWaitIdle and vkDeviceWaitIdle (a fence
 *     behind each queue), and the headless swapchain's acquire (OunceVK
 *     spins in it). They wait in slices of 50 ms, and between two the
 *     thread stops by the loader as at the end of a system call: a fork's
 *     hold parks it, the quit ends it, SIGKILL ends its process;
 *   - thunks for memory. OunceVK allocates a VkDeviceMemory from the same
 *     heap as the loader and the arena, and reports the whole heap: an
 *     allocation (or a device) that would leave the heap less than the
 *     loader's own reserve fails instead (VK_ERROR_OUT_OF_DEVICE_MEMORY;
 *     the arena stops there too, backend_nx.c), and the memory properties
 *     report gpu_mem_mb as the heap;
 *   - wrappers (ao_gpu_wrap: one stub per command, in assembly, so that
 *     the arguments pass through as they came) for every other command
 *     that takes a VkAllocationCallbacks, which they drop: OunceVK would
 *     call guest code on its own threads (a system call made there saves
 *     registers into the wrong context), and an object could live in guest
 *     memory, which goes before the reaper looks at it;
 *   - fork children get none of it: a child runs in its parent's memory,
 *     so it has its parent's handles, and what it did to the parent's
 *     objects is not in the snapshot fork puts back. Making instances and
 *     devices is refused (the hostcall too), and so is every wrapped
 *     command, which covers all that destroys, frees, resets or unmaps.
 *     (What is left, recording and submitting work on the parent's
 *     objects, is G3's.)
 * Of OunceVK's exports only vkGetInstanceProcAddr, and the vkCreateInstance
 * and vkDestroyInstance it returns, are ever called: the others resolve
 * lazily, through the instance last made, and branch to address 0 once
 * that one is gone.
 *
 * Threads inside OunceVK make no system call, so neither SIGKILL, the quit
 * nor a fork's hold can stop them there, and one paused there could keep
 * the driver's locks for good. A thunk marks its thread (in_driver), and a
 * thread whose pc is in the NRO's code is not paused either (nx/main.c's
 * pause_guest, kplat_nx.c's kplat_hold): both wait for it to come out. The
 * quit waits 2 s, then pauses it all the same (left running, it would run
 * freed memory once the shutdown is through), and gpu_shutdown then leaves
 * what the programs made to OunceVK's own exit. A thunk runs on the
 * guest's stack; whatever it does that may wait or end the thread (a
 * fork's park, the quit, SIGKILL) runs on the thread's host stack instead
 * (drv_settle), as system calls do: a fork snapshot restores the guest's
 * stack, and an ending process frees it. Where a thunk takes the loader's
 * locks (k_lock, the log's) it is marked in_kernel meanwhile, as a system
 * call is: the quit never pauses a thread there.
 *
 * The reaper (the GPU thread) destroys a program's devices once their
 * queues are idle: a fence behind each, waited for up to 2 s. A device
 * whose GPU work does not finish is left alive (with its instance) and
 * looked at again every second, so that one stuck program does not stop
 * the reaping, and is left to OunceVK's exit at the quit.
 *
 * Mesa writes its messages to stderr: they go to mesa.log in the app's
 * folder. gpu_env= lines in ubuntu-ounce.cfg set its environment.
 */
#include <switch.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "kernel.h"
#include "syscalls.h"
#include "hooks.h"
#include "backend.h"
#include "display.h"
#include "ao_gpu_abi.h"
#include "gpu_vk_names.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The one OunceVK export called directly (see above). */
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *pName);

#define GPU_STACK (1u << 20)               /* the GPU thread's stack */
#define GPU_PRIO 0x2c                      /* as guest threads */
#define OPEN_SLICE_NS 1000000000LL         /* the hostcall waits for the open in these, checking for a kill */
#define STOP_WAIT_NS 5000000000LL          /* the quit waits this long for the GPU thread, */
#define QUIT_REAP_NS 3000000000ULL         /* which reaps for this long at most (the anchor's 170 ms after) */
#define REAP_WAIT_NS 2000000000ULL         /* a dead program's devices get this long to go idle */
#define SLICE_NS 50000000ULL               /* a thunk's wait looks up this often (SIGKILL, a fork's hold, the quit) */
#define FILL_BYTES (1u << 20)              /* the self-test's buffer */
#define FILL_WORD 0x214e554fu              /* "OUN!" */
#define FILL_WAIT_NS 2000000000ULL
#define DEVICE_HEAP ((uint64_t)192 << 20)  /* what a VkDevice takes from the heap (121-149 MiB measured) */
#define ALLOC_SLACK ((uint64_t)4 << 20)    /* OunceVK's malloc(size + align), and its records */
#define MAX_ENV 16
#define MAX_EXT 64
#define MAX_QUEUES 16                      /* per device (OunceVK has 3 in all) */
#define MAX_PD 8                           /* physical devices an instance lists (OunceVK: 1) */
#define COUNT(a) (sizeof(a) / sizeof(*(a)))

enum { G_OFF, G_OPENING, G_OPEN, G_FAILED, G_CLOSED };

static int g_enabled;                      /* gpu=1 in ubuntu-ounce.cfg */
static volatile int g_touched;             /* OunceVK was asked to open the GPU: gpu_is_open */
static int g_thread_live;                  /* g_thread was started (the quit waits for it) */
/* The GPU thread. k_current() looks for a guest thread's context just
 * before a thread's Thread (ao_ctx.h's T_HTHREAD): zeros there, so that it
 * finds none on this thread (kcond_wait asks). */
static struct {
    uint8_t not_a_context[T_HTHREAD];
    Thread t;
} g_gpu_thread __attribute__((aligned(16)));
#define g_thread (g_gpu_thread.t)
static int g_state = G_OFF;                /* k_lock */
static char g_why[256];                    /* k_lock: what AO_HC_INFO answers */
static kcond_t g_cv;                       /* g_state changed */
static kcond_t g_work_cv;                  /* the GPU thread has work: g_reap, g_stop */
static int g_stop;                         /* k_lock: the quit */
static int g_leave;                        /* k_lock: the quit leaves what programs made to OunceVK's exit */
static uint64_t g_quit_end;                /* k_lock: when the quit's reaping ends */
static char g_dir[64];                     /* mesa.log's folder */
static uint64_t g_mem_cap;                 /* gpu_mem_mb: the heap the memory properties report (0: OunceVK's) */
static uint64_t g_floor;                   /* the heap the loader keeps for itself (be_loader_reserve) */

/* OunceVK, resolved on the GPU thread before the state is G_OPEN: the
 * instance's functions through the anchor, the device's through the
 * self-test's device (OunceVK's are the same for every device). An
 * extension's device functions are taken from the lookup that hands out
 * their thunk. */
static VkInstance g_anchor;
static PFN_vkCreateInstance p_CreateInstance;       /* the exported trampolines: they keep */
static PFN_vkDestroyInstance p_DestroyInstance;     /* OunceVK's export_instance right */
static PFN_vkEnumeratePhysicalDevices p_EnumeratePhysicalDevices;
static PFN_vkEnumeratePhysicalDeviceGroups p_EnumeratePhysicalDeviceGroups;
static PFN_vkEnumerateDeviceExtensionProperties p_EnumerateDeviceExtensionProperties;
static PFN_vkGetPhysicalDeviceMemoryProperties p_GetPhysicalDeviceMemoryProperties;
static PFN_vkGetPhysicalDeviceMemoryProperties2 p_GetPhysicalDeviceMemoryProperties2;
static PFN_vkGetDeviceProcAddr p_GetDeviceProcAddr;
static PFN_vkCreateDevice p_CreateDevice;
static PFN_vkDestroyDevice p_DestroyDevice;
static PFN_vkDeviceWaitIdle p_DeviceWaitIdle;
static PFN_vkGetDeviceQueue p_GetDeviceQueue;
static PFN_vkGetDeviceQueue2 p_GetDeviceQueue2;
static PFN_vkCreateFence p_CreateFence;
static PFN_vkDestroyFence p_DestroyFence;
static PFN_vkQueueSubmit p_QueueSubmit;
static PFN_vkWaitForFences p_WaitForFences;
static PFN_vkWaitSemaphores p_WaitSemaphores;
static PFN_vkQueueWaitIdle p_QueueWaitIdle;
static PFN_vkAllocateMemory p_AllocateMemory;
static PFN_vkAcquireNextImageKHR p_AcquireNextImageKHR;       /* (the lookups') */
static PFN_vkAcquireNextImage2KHR p_AcquireNextImage2KHR;
static VkExtensionProperties g_inst_ext[MAX_EXT];   /* the host's instance extensions */
static uint32_t g_ninst_ext;

static uint64_t now_ns(void) { return armTicksToNs(armGetSystemTick()); }

static int listed(const char *name, const char *const *list, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!strcmp(name, list[i]))
            return 1;
    return 0;
}

/* Instance extensions a Linux program never gets: the NWindow surface
 * (Horizon's), and debug report and utils, whose callbacks OunceVK would
 * call on its own threads. The guest driver hides them too. */
static const char *const k_hidden_inst_ext[] = {"VK_NN_vi_surface", "VK_EXT_debug_report", "VK_EXT_debug_utils"};
/* Device extensions it never gets: importing guest pages (until the loader
 * can keep them in place, G3). */
static const char *const k_hidden_dev_ext[] = {"VK_EXT_external_memory_host"};

/* ---- what a program made: a record per memory (struct mm's gpu) ----------- */

typedef struct gpu_inst {
    VkInstance h;
    int dead;                     /* the program destroyed it while a device of it lived: it goes with the last */
    int busy;                     /* a vkCreateDevice from it is under way */
    uint32_t npd;
    VkPhysicalDevice pd[MAX_PD];  /* what it listed: tells a device's instance */
} gpu_inst;

typedef struct gpu_dev {
    VkDevice h;
    VkInstance inst;              /* the instance its physical device came from */
    uint32_t nq;
    VkQueue *q;                   /* its queues, as it was made */
    VkFence *idle;                /* the reaper's fence behind each queue (VK_NULL_HANDLE: none yet) */
    VkFence *waits;               /* the wait thunks' fences: those a thread left as it ended go with the device */
    int nwaits, capwaits;
    int destroying;               /* the program's vkDestroyDevice is under way */
    int lost;                     /* lost, the reaper found: it goes all the same */
} gpu_dev;

typedef struct gpu_rec {
    int pid;
    mm *m;                        /* NULL once it is the reaper's */
    gpu_inst *inst;               /* in the order they were made */
    gpu_dev **dev;                /* the same */
    int ninst, capinst, ndev, capdev;
    int told;                     /* the reaper said it left a device alive */
    struct gpu_rec *next, *prev;  /* g_live (g_reap and g_stuck use next only) */
} gpu_rec;

static gpu_rec *g_live;           /* k_lock */
static gpu_rec *g_reap;           /* k_lock: for the GPU thread */
static gpu_rec *g_stuck;          /* the GPU thread's: records with a device whose work did not finish */

/* Room for one more element in a growing array: 0, or -1 when memory is
 * short. */
static int grow(void *array, int n, int *cap, size_t size)
{
    void **v = array;
    if (n < *cap)
        return 0;
    int c = *cap ? *cap * 2 : 4;
    void *nv = realloc(*v, size * (size_t)c);
    if (!nv)
        return -1;
    *v = nv;
    *cap = c;
    return 0;
}

/* The memory th's code runs in: its program's, or what it was left running
 * when the program ran execve or ended (k_retire_mm keeps that until its
 * last thread is gone, so the record goes with it). A fork child's is its
 * parent's. */
static mm *mm_of(ao_thread *th)
{
    return th->old_mm ? (mm *)th->old_mm : th->task ? th->task->mm : NULL;
}

/* k_lock held. */
static gpu_rec *rec_of(ao_thread *th)
{
    mm *m = mm_of(th);
    return m ? m->gpu : NULL;
}

static int inst_find(const gpu_rec *r, VkInstance h)
{
    for (int i = 0; r && i < r->ninst; i++)
        if (r->inst[i].h == h)
            return i;
    return -1;
}

static int dev_find(const gpu_rec *r, VkDevice h)
{
    for (int i = 0; r && i < r->ndev; i++)
        if (r->dev[i]->h == h)
            return i;
    return -1;
}

/* Is h still needed: a device made from it lives, or is being made? */
static int inst_used(const gpu_rec *r, int i)
{
    if (r->inst[i].busy)
        return 1;
    for (int k = 0; k < r->ndev; k++)
        if (r->dev[k]->inst == r->inst[i].h)
            return 1;
    return 0;
}

static void inst_remove(gpu_rec *r, int i)
{
    memmove(&r->inst[i], &r->inst[i + 1], sizeof(*r->inst) * (size_t)(r->ninst - i - 1));
    r->ninst--;
}

static void dev_remove(gpu_rec *r, int i)
{
    memmove(&r->dev[i], &r->dev[i + 1], sizeof(*r->dev) * (size_t)(r->ndev - i - 1));
    r->ndev--;
}

/* k_lock held: the instance (of a live one, the latest) whose physical
 * devices include pd, or -1. */
static int inst_of_pd(const gpu_rec *r, VkPhysicalDevice pd)
{
    for (int i = r ? r->ninst - 1 : -1; i >= 0; i--)
        for (uint32_t k = 0; k < r->inst[i].npd && !r->inst[i].dead; k++)
            if (r->inst[i].pd[k] == pd)
                return i;
    return -1;
}

/* k_lock held: th's program's record, made if need be. NULL once the GPU
 * is not open any more (the quit), or when memory is short. */
static gpu_rec *rec_get(ao_thread *th)
{
    mm *m = mm_of(th);
    if (!m || g_state != G_OPEN || g_stop)
        return NULL;
    gpu_rec *r = m->gpu;
    if (!r) {
        r = calloc(1, sizeof(*r));
        if (!r)
            return NULL;
        r->pid = th->task ? th->task->pid : 0;
        r->m = m;
        r->next = g_live;
        if (g_live)
            g_live->prev = r;
        g_live = r;
        m->gpu = r;
    }
    return r;
}

/* k_lock held. 0, or -1 (the quit, or memory is short). */
static int rec_add_inst(ao_thread *th, VkInstance h)
{
    gpu_rec *r = rec_get(th);
    if (!r || grow(&r->inst, r->ninst, &r->capinst, sizeof(*r->inst)))
        return -1;
    r->inst[r->ninst++] = (gpu_inst){.h = h};
    return 0;
}

static int rec_add_dev(ao_thread *th, gpu_dev *d)
{
    gpu_rec *r = rec_get(th);
    if (!r || grow(&r->dev, r->ndev, &r->capdev, sizeof(*r->dev)))
        return -1;
    r->dev[r->ndev++] = d;
    return 0;
}

/* k_lock held: r leaves g_live for the reaper. */
static void rec_to_reaper(gpu_rec *r)
{
    if (r->prev)
        r->prev->next = r->next;
    else
        g_live = r->next;
    if (r->next)
        r->next->prev = r->prev;
    if (r->m)
        r->m->gpu = NULL;
    r->m = NULL;
    r->prev = NULL;
    r->next = g_reap;
    g_reap = r;
}

void gpu_mm_destroy(mm *m)
{
    gpu_rec *r = m->gpu;
    if (!r)
        return;
    rec_to_reaper(r);
    kcond_broadcast(&g_work_cv);
}

static void dev_free(gpu_dev *d)
{
    if (!d)
        return;
    free(d->q);
    free(d->idle);
    free(d->waits);
    free(d);
}

static void rec_free(gpu_rec *r)
{
    for (int i = 0; i < r->ndev; i++)
        dev_free(r->dev[i]);
    free(r->dev);
    free(r->inst);
    free(r);
}

/* ---- guest threads in the driver -------------------------------------------- */

/* fn(arg) on the stack whose top is sp_top, then back on the caller's. */
void ao_gpu_on_stack(void (*fn)(void *), void *arg, uintptr_t sp_top) __attribute__((visibility("hidden")));
__asm__(".pushsection .text.ao_gpu_on_stack,\"ax\",%progbits\n"
        ".global ao_gpu_on_stack\n"
        ".hidden ao_gpu_on_stack\n"
        ".type ao_gpu_on_stack, %function\n"
        ".p2align 2\n"
        "ao_gpu_on_stack:\n"
        "    stp  x29, x30, [sp, #-16]!\n"
        "    mov  x29, sp\n"
        "    sub  x2, x2, #16\n"
        "    mov  sp, x2\n"
        "    str  x29, [sp]\n"          /* the caller's frame, to come back to */
        "    mov  x16, x0\n"
        "    mov  x0, x1\n"
        "    blr  x16\n"
        "    ldr  x29, [sp]\n"
        "    mov  sp, x29\n"
        "    ldp  x29, x30, [sp], #16\n"
        "    ret\n"
        ".size ao_gpu_on_stack, .-ao_gpu_on_stack\n"
        ".popsection\n");

/* Must the thread stop by the loader before it goes on (into a thunk, out
 * of one, or between two slices of a wait)? A fork's hold, the quit, its
 * program ended or ran execve meanwhile, or SIGKILL (but for a fork child,
 * whose end must go through ao_dispatch: it gives the thread back to its
 * parent, registers and all), or a job-control stop of its program
 * (ksignal.c's group_stop leaves a thread in the driver to come out: it
 * parks in drv_settle until SIGCONT, as one in a system call does). */
static int must_settle(const ao_thread *th)
{
    const task *t = th->task;
    return th->fork_hold || k_frozen || th->old_mm || !t || t->state != TASK_RUNNING ||
           (k_should_die(t) && !t->fork_parent) || t->jc_stopped;
}

/* On the thread's host stack: what ao_dispatch does at its start and end
 * for a held, frozen, orphaned or killed thread. It parks for a fork's
 * hold, or ends the thread (the quit; its program ended or ran execve
 * meanwhile) or its whole program (SIGKILL), or comes back with nothing in
 * the way. */
static void drv_settle(void *arg)
{
    ao_thread *th = arg;
    __atomic_store_n(&th->in_kernel, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&th->in_driver, 0, __ATOMIC_SEQ_CST);
    ao_lock(&k_lock);
    if (!k_frozen)
        k_fork_park(th, 1);
    if (!k_frozen)
        k_jc_park(th);   /* (its program is stopped: here until SIGCONT, or its end) */
    if (k_frozen)
        k_thread_exit(th);
    if (th->old_mm || !th->task || th->task->state != TASK_RUNNING)
        k_thread_leave(th);
    if (k_should_die(th->task) && !th->task->fork_parent) {
        k_check_fatal(th);
        k_exit_group(th, LX_SIGKILL);   /* (no signal to end it with was found: SIGKILL's own default) */
    }
    ao_unlock(&k_lock);
    __atomic_store_n(&th->in_kernel, 0, __ATOMIC_SEQ_CST);
}

/* The thread goes into the driver (as a thunk starts, and again between two
 * slices of a wait), stopping by the loader first if it must. 0, or -1 for
 * a fork child whose program is being killed: it ends at its next system
 * call, and what it asked for fails. in_driver is set either way. */
static int drv_check(ao_thread *th)
{
    for (;;) {
        /* Marked first, then the hold looked at: a fork that holds the
         * thread after this either sees it in the driver and waits, or the
         * thread sees the hold and parks. */
        __atomic_store_n(&th->in_driver, 1, __ATOMIC_SEQ_CST);
        if (!must_settle(th))
            return k_should_die(th->task) ? -1 : 0;
        ao_gpu_on_stack(drv_settle, th, th->host_sp);
    }
}

/* k_lock from a thunk, as a system call holds it: in_kernel from before it
 * is taken until after it is let go (the quit never pauses a thread that
 * holds k_lock or waits for it). */
static void gpu_lock(ao_thread *th)
{
    __atomic_store_n(&th->in_kernel, 1, __ATOMIC_SEQ_CST);
    ao_lock(&k_lock);
}

static void gpu_unlock(ao_thread *th)
{
    ao_unlock(&k_lock);
    __atomic_store_n(&th->in_kernel, 0, __ATOMIC_SEQ_CST);
}

/* klog from a guest thread outside a system call (th NULL: not one),
 * in_kernel meanwhile: the log's lock is the loader's too. */
static void guest_klog(ao_thread *th, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void guest_klog(ao_thread *th, const char *fmt, ...)
{
    char line[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    int was = th ? __atomic_load_n(&th->in_kernel, __ATOMIC_SEQ_CST) : 1;
    if (!was)
        __atomic_store_n(&th->in_kernel, 1, __ATOMIC_SEQ_CST);
    klog("%s", line);
    if (!was)
        __atomic_store_n(&th->in_kernel, 0, __ATOMIC_SEQ_CST);
}

/* A guest thread comes into a thunk. NULL: not a guest thread (refused).
 * Otherwise in_driver is set, and *ok says whether it may make the call:
 * not a fork child before its execve, nor one whose program is being
 * killed. */
static ao_thread *drv_enter(int *ok)
{
    *ok = 0;
    ao_thread *th = k_current();
    if (!th)
        return NULL;
    int dying = drv_check(th);
    task *t = th->task;
    *ok = !t->fork_parent && !dying;
    if (t->fork_parent)
        guest_klog(th, "gpu[%d]: a fork child may not use its parent's GPU objects before execve: refused", t->pid);
    return th;
}

static void drv_leave(ao_thread *th)
{
    if (must_settle(th))
        ao_gpu_on_stack(drv_settle, th, th->host_sp);
    else
        __atomic_store_n(&th->in_driver, 0, __ATOMIC_SEQ_CST);
}

/* ---- waits, in slices --------------------------------------------------------- */

typedef VkResult (*slice_fn)(void *ctx, uint64_t ns);

/* fn(ctx, ns) with ns at most SLICE_NS, until it answers anything but
 * VK_TIMEOUT (or busy: an acquire's VK_NOT_READY) or timeout_ns has passed.
 * The thread is in the driver during a slice and stops by the loader
 * between two (drv_check): the wait goes on after a fork's hold, and ends
 * with the thread or its program otherwise (a fork child's:
 * VK_ERROR_DEVICE_LOST). */
static VkResult sliced(ao_thread *th, uint64_t timeout_ns, slice_fn fn, void *ctx, VkResult busy)
{
    uint64_t now = now_ns();
    uint64_t end = timeout_ns > UINT64_MAX - now ? UINT64_MAX : now + timeout_ns;
    for (;;) {
        uint64_t left = end > now ? end - now : 0;
        uint64_t ns = left < SLICE_NS ? left : SLICE_NS;
        VkResult r = fn(ctx, ns);
        if ((r != VK_TIMEOUT && r != busy) || ns == left)
            return r;
        if (drv_check(th))
            return VK_ERROR_DEVICE_LOST;
        now = now_ns();
    }
}

struct fences {
    VkDevice d;
    uint32_t n;
    const VkFence *f;
    VkBool32 all;
};

static VkResult slice_fences(void *ctx, uint64_t ns)
{
    struct fences *c = ctx;
    return p_WaitForFences(c->d, c->n, c->f, c->all, ns);
}

/* k_lock held: drops fence f from device d's waits (it is done with). */
static void waits_drop(gpu_rec *r, VkDevice d, VkFence f)
{
    int i = dev_find(r, d);
    if (i < 0)
        return;
    gpu_dev *gd = r->dev[i];
    for (int k = 0; k < gd->nwaits; k++)
        if (gd->waits[k] == f) {
            gd->waits[k] = gd->waits[--gd->nwaits];
            return;
        }
}

/* Waits, in slices, until each of the n queues q of device d has done
 * what was submitted to it: a fence behind each, recorded in the device's
 * waits before it is submitted, so that one whose thread ends meanwhile
 * goes with the device. */
static VkResult wait_idle(ao_thread *th, VkDevice d, const VkQueue *q, uint32_t n)
{
    VkFence f[MAX_QUEUES];
    uint32_t nf = 0;
    VkResult r = VK_SUCCESS;
    const VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (uint32_t i = 0; i < n && i < MAX_QUEUES; i++) {
        VkFence fence;
        if ((r = p_CreateFence(d, &fci, NULL, &fence)) != VK_SUCCESS)
            break;
        gpu_lock(th);
        gpu_rec *rec = rec_of(th);
        int k = dev_find(rec, d);
        int kept = k >= 0 && !grow(&rec->dev[k]->waits, rec->dev[k]->nwaits, &rec->dev[k]->capwaits, sizeof(VkFence));
        if (kept)
            rec->dev[k]->waits[rec->dev[k]->nwaits++] = fence;
        gpu_unlock(th);
        if (!kept) {
            p_DestroyFence(d, fence, NULL);
            r = VK_ERROR_OUT_OF_HOST_MEMORY;
            break;
        }
        if ((r = p_QueueSubmit(q[i], 0, NULL, fence)) != VK_SUCCESS) {
            gpu_lock(th);
            waits_drop(rec_of(th), d, fence);
            gpu_unlock(th);
            p_DestroyFence(d, fence, NULL);
            break;
        }
        f[nf++] = fence;
    }
    if (r == VK_SUCCESS && nf) {
        struct fences c = {d, nf, f, VK_TRUE};
        r = sliced(th, UINT64_MAX, slice_fences, &c, VK_TIMEOUT);
    }
    /* Signalled: the fences go. Not (the device is lost, or this fork
     * child is being killed): they stay with the device, which destroys
     * them once its queues are idle. */
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < nf; i++) {
            gpu_lock(th);
            waits_drop(rec_of(th), d, f[i]);
            gpu_unlock(th);
            p_DestroyFence(d, f[i], NULL);
        }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL t_WaitForFences(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all,
                                                      uint64_t timeout)
{
    ao_thread *th = k_current();
    if (!th)
        return p_WaitForFences(d, n, f, all, timeout);
    struct fences c = {d, n, f, all};
    VkResult r = drv_check(th) ? VK_ERROR_DEVICE_LOST : sliced(th, timeout, slice_fences, &c, VK_TIMEOUT);
    drv_leave(th);
    return r;
}

struct semaphores {
    VkDevice d;
    const VkSemaphoreWaitInfo *info;
};

static VkResult slice_semaphores(void *ctx, uint64_t ns)
{
    struct semaphores *c = ctx;
    return p_WaitSemaphores(c->d, c->info, ns);
}

/* vkWaitSemaphores and vkWaitSemaphoresKHR (the same function). */
static VKAPI_ATTR VkResult VKAPI_CALL t_WaitSemaphores(VkDevice d, const VkSemaphoreWaitInfo *info, uint64_t timeout)
{
    ao_thread *th = k_current();
    if (!th)
        return p_WaitSemaphores(d, info, timeout);
    struct semaphores c = {d, info};
    VkResult r = drv_check(th) ? VK_ERROR_DEVICE_LOST : sliced(th, timeout, slice_semaphores, &c, VK_TIMEOUT);
    drv_leave(th);
    return r;
}

struct acquire {
    VkDevice d;
    VkSwapchainKHR s;
    VkSemaphore sem;
    VkFence f;
    uint32_t *index;
    const VkAcquireNextImageInfoKHR *info;
};

static VkResult slice_acquire(void *ctx, uint64_t ns)
{
    struct acquire *c = ctx;
    if (!c->info)
        return p_AcquireNextImageKHR(c->d, c->s, ns, c->sem, c->f, c->index);
    VkAcquireNextImageInfoKHR i = *c->info;
    i.timeout = ns;
    return p_AcquireNextImage2KHR(c->d, &i, c->index);
}

/* The headless swapchain's acquire spins until its timeout when every
 * image is out: in slices too. (Out of time, it answers VK_NOT_READY.) */
static VKAPI_ATTR VkResult VKAPI_CALL t_AcquireNextImageKHR(VkDevice d, VkSwapchainKHR s, uint64_t timeout,
                                                            VkSemaphore sem, VkFence f, uint32_t *index)
{
    ao_thread *th = k_current();
    if (!th)
        return p_AcquireNextImageKHR(d, s, timeout, sem, f, index);
    struct acquire c = {d, s, sem, f, index, NULL};
    VkResult r = drv_check(th) ? VK_ERROR_DEVICE_LOST : sliced(th, timeout, slice_acquire, &c, VK_NOT_READY);
    drv_leave(th);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL t_AcquireNextImage2KHR(VkDevice d, const VkAcquireNextImageInfoKHR *info,
                                                             uint32_t *index)
{
    ao_thread *th = k_current();
    if (!th || !info)
        return p_AcquireNextImage2KHR(d, info, index);
    struct acquire c = {d, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, index, info};
    VkResult r = drv_check(th) ? VK_ERROR_DEVICE_LOST : sliced(th, info->timeout, slice_acquire, &c, VK_NOT_READY);
    drv_leave(th);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL t_QueueWaitIdle(VkQueue q)
{
    ao_thread *th = k_current();
    if (!th)
        return p_QueueWaitIdle(q);
    VkResult r = VK_ERROR_DEVICE_LOST;
    if (!drv_check(th)) {
        VkDevice d = VK_NULL_HANDLE;
        gpu_lock(th);
        gpu_rec *rec = rec_of(th);
        for (int i = 0; rec && i < rec->ndev && !d; i++)
            for (uint32_t k = 0; k < rec->dev[i]->nq; k++)
                if (rec->dev[i]->q[k] == q)
                    d = rec->dev[i]->h;
        gpu_unlock(th);
        /* A queue of a device this program did not make (none should be):
         * OunceVK's own wait, which has no end. */
        r = d ? wait_idle(th, d, &q, 1) : p_QueueWaitIdle(q);
    }
    drv_leave(th);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL t_DeviceWaitIdle(VkDevice d)
{
    ao_thread *th = k_current();
    if (!th)
        return p_DeviceWaitIdle(d);
    VkResult r = VK_ERROR_DEVICE_LOST;
    if (!drv_check(th)) {
        VkQueue q[MAX_QUEUES];
        uint32_t nq = 0;
        gpu_lock(th);
        gpu_rec *rec = rec_of(th);
        int i = dev_find(rec, d);
        if (i >= 0) {
            nq = rec->dev[i]->nq;
            memcpy(q, rec->dev[i]->q, sizeof(*q) * nq);
        }
        gpu_unlock(th);
        r = i >= 0 ? wait_idle(th, d, q, nq) : p_DeviceWaitIdle(d);
    }
    drv_leave(th);
    return r;
}

/* ---- making and destroying instances ------------------------------------------- */

static int host_has_inst_ext(const char *name)
{
    for (uint32_t i = 0; i < g_ninst_ext; i++)
        if (!strcmp(name, g_inst_ext[i].extensionName))
            return 1;
    return 0;
}

/* The structures that extend VkInstanceCreateInfo (vulkan_core.h 354): the
 * ones dropped (size 0: callbacks, and the Khronos loader's own), and the
 * size of the others, which are copied to be chained without them. */
static const struct {
    VkStructureType type;
    size_t size;
} k_inst_next[] = {
    {VK_STRUCTURE_TYPE_DEBUG_REPORT_CALLBACK_CREATE_INFO_EXT, 0},
    {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT, 0},
    {VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO, 0},
    {VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_LIST_LUNARG, 0},
    {VK_STRUCTURE_TYPE_VALIDATION_FLAGS_EXT, sizeof(VkValidationFlagsEXT)},
    {VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT, sizeof(VkValidationFeaturesEXT)},
    {VK_STRUCTURE_TYPE_LAYER_SETTINGS_CREATE_INFO_EXT, sizeof(VkLayerSettingsCreateInfoEXT)},
};

/* 0: dropped, > 0: its size, -1: not known. */
static long inst_next_size(VkStructureType type)
{
    for (size_t i = 0; i < COUNT(k_inst_next); i++)
        if (k_inst_next[i].type == type)
            return (long)k_inst_next[i].size;
    return -1;
}

/* chain without the dropped structures, as shallow copies in buf (what
 * follows a structure this does not know stays as it is, which only works
 * when nothing after it is to be dropped). 0, or -1. */
static int strip_inst_next(const void *chain, uint64_t *buf, size_t cap, const void **out)
{
    const void *first = NULL;
    VkBaseOutStructure *tail = NULL;
    size_t used = 0;
    for (const VkBaseInStructure *s = chain; s; s = s->pNext) {
        long size = inst_next_size(s->sType);
        if (size == 0)
            continue;
        if (size < 0) {
            for (const VkBaseInStructure *t = s->pNext; t; t = t->pNext)
                if (inst_next_size(t->sType) == 0)
                    return -1;
            if (tail)
                tail->pNext = (VkBaseOutStructure *)s;
            else
                first = s;
            *out = first;
            return 0;
        }
        size_t words = ((size_t)size + 7) / 8;
        if (used + words > cap)
            return -1;
        VkBaseOutStructure *c = (VkBaseOutStructure *)(buf + used);
        memcpy(c, s, (size_t)size);
        c->pNext = NULL;
        used += words;
        if (tail)
            tail->pNext = c;
        else
            first = c;
        tail = c;
    }
    *out = first;
    return 0;
}

static VkResult create_instance(ao_thread *th, const VkInstanceCreateInfo *ci, VkInstance *out)
{
    if (!ci || !out)
        return VK_ERROR_INITIALIZATION_FAILED;
    int pid = th->task->pid;
    VkInstanceCreateInfo c = *ci;
    const char *names[MAX_EXT];
    uint32_t n = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
        const char *e = ci->ppEnabledExtensionNames[i];
        if (!e || !host_has_inst_ext(e) || listed(e, k_hidden_inst_ext, COUNT(k_hidden_inst_ext))) {
            guest_klog(th, "gpu[%d]: vkCreateInstance: extension %.64s left out", pid, e ? e : "(null)");
            continue;
        }
        if (n < MAX_EXT)
            names[n++] = e;
    }
    c.enabledExtensionCount = n;
    c.ppEnabledExtensionNames = n ? names : NULL;
    c.enabledLayerCount = 0;
    c.ppEnabledLayerNames = NULL;
    uint64_t next[64];
    if (strip_inst_next(ci->pNext, next, COUNT(next), &c.pNext)) {
        guest_klog(th, "gpu[%d]: vkCreateInstance: a structure it does not know comes before one it must drop: refused",
                   pid);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkResult r = p_CreateInstance(&c, NULL, out);
    if (r != VK_SUCCESS)
        return r;
    gpu_lock(th);
    int rc = rec_add_inst(th, *out);
    gpu_unlock(th);
    if (rc) {
        /* The loader is quitting, or memory is short: nothing may be left
         * that nobody would destroy. */
        p_DestroyInstance(*out, NULL);
        *out = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL t_CreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a,
                                                       VkInstance *out)
{
    (void)a;   /* never OunceVK's: it would call guest code on its own threads */
    int ok;
    ao_thread *th = drv_enter(&ok);
    if (!th)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = ok ? create_instance(th, ci, out) : VK_ERROR_INITIALIZATION_FAILED;
    drv_leave(th);
    return r;
}

static void destroy_instance(ao_thread *th, VkInstance h)
{
    int pid = th->task->pid, found = 0, now = 0;
    gpu_lock(th);
    gpu_rec *r = rec_of(th);
    int i = inst_find(r, h);
    if (i >= 0 && !r->inst[i].dead) {
        found = 1;
        if (inst_used(r, i))
            r->inst[i].dead = 1;
        else {
            inst_remove(r, i);
            now = 1;
        }
    }
    gpu_unlock(th);
    if (!found)
        guest_klog(th, "gpu[%d]: vkDestroyInstance of an instance it did not make: refused", pid);
    else if (now)
        p_DestroyInstance(h, NULL);
    else
        guest_klog(th, "gpu[%d]: vkDestroyInstance while a device made from it lives: it goes with the last of them",
                   pid);
}

static VKAPI_ATTR void VKAPI_CALL t_DestroyInstance(VkInstance i, const VkAllocationCallbacks *a)
{
    (void)a;
    if (!i)
        return;
    int ok;
    ao_thread *th = drv_enter(&ok);
    if (!th)
        return;
    if (ok)
        destroy_instance(th, i);
    drv_leave(th);
}

/* What an instance listed, noted for its devices (k_lock taken here). */
static void note_pds(ao_thread *th, VkInstance h, const VkPhysicalDevice *pd, uint32_t n)
{
    gpu_lock(th);
    gpu_rec *r = rec_of(th);
    int i = inst_find(r, h);
    for (uint32_t k = 0; i >= 0 && k < n; k++) {
        gpu_inst *in = &r->inst[i];
        uint32_t j = 0;
        while (j < in->npd && in->pd[j] != pd[k])
            j++;
        if (j == in->npd && in->npd < MAX_PD)
            in->pd[in->npd++] = pd[k];
    }
    gpu_unlock(th);
}

static VKAPI_ATTR VkResult VKAPI_CALL t_EnumeratePhysicalDevices(VkInstance i, uint32_t *n, VkPhysicalDevice *pd)
{
    VkResult r = p_EnumeratePhysicalDevices(i, n, pd);
    ao_thread *th = k_current();
    if (th && pd && r >= 0)
        note_pds(th, i, pd, *n);
    return r;
}

/* vkEnumeratePhysicalDeviceGroups and its KHR name. */
static VKAPI_ATTR VkResult VKAPI_CALL t_EnumeratePhysicalDeviceGroups(VkInstance i, uint32_t *n,
                                                                      VkPhysicalDeviceGroupProperties *g)
{
    VkResult r = p_EnumeratePhysicalDeviceGroups(i, n, g);
    ao_thread *th = k_current();
    for (uint32_t k = 0; th && g && r >= 0 && k < *n; k++)
        note_pds(th, i, g[k].physicalDevices, g[k].physicalDeviceCount < VK_MAX_DEVICE_GROUP_SIZE
                                                  ? g[k].physicalDeviceCount
                                                  : VK_MAX_DEVICE_GROUP_SIZE);
    return r;
}

/* ---- making and destroying devices ------------------------------------------------ */

/* Is there room in the heap for bytes more of OunceVK's, past the loader's
 * own reserve? */
static int heap_has(uint64_t bytes)
{
    uint64_t free = heapGetFreeSize();
    return free > g_floor && free - g_floor >= bytes;
}

/* A device's record, with its queues (OunceVK's handles, as the program
 * will get them). NULL when memory is short. */
static gpu_dev *dev_new(VkDevice h, VkInstance inst, const VkDeviceCreateInfo *ci, uint32_t nq)
{
    gpu_dev *d = calloc(1, sizeof(*d));
    if (!d || !(d->q = calloc(nq ? nq : 1, sizeof(*d->q))) || !(d->idle = calloc(nq ? nq : 1, sizeof(*d->idle)))) {
        dev_free(d);
        return NULL;
    }
    d->h = h;
    d->inst = inst;
    for (uint32_t i = 0; i < ci->queueCreateInfoCount; i++) {
        const VkDeviceQueueCreateInfo *qi = &ci->pQueueCreateInfos[i];
        for (uint32_t k = 0; k < qi->queueCount && d->nq < nq; k++) {
            VkQueue q = VK_NULL_HANDLE;
            if (qi->flags) {
                VkDeviceQueueInfo2 info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2,
                                           .flags = qi->flags,
                                           .queueFamilyIndex = qi->queueFamilyIndex,
                                           .queueIndex = k};
                p_GetDeviceQueue2(h, &info, &q);
            } else {
                p_GetDeviceQueue(h, qi->queueFamilyIndex, k, &q);
            }
            if (q)
                d->q[d->nq++] = q;
        }
    }
    return d;
}

/* k_lock held: the instance h is not being made a device from by this
 * thread any more. When the program destroyed it meanwhile and no device
 * of it is left, it leaves the record: the caller destroys it (h; else
 * VK_NULL_HANDLE). */
static VkInstance inst_unbusy(gpu_rec *r, VkInstance h)
{
    int i = inst_find(r, h);
    if (i < 0)
        return VK_NULL_HANDLE;
    r->inst[i].busy--;
    if (!r->inst[i].dead || inst_used(r, i))
        return VK_NULL_HANDLE;
    inst_remove(r, i);
    return h;
}

static VkResult create_device(ao_thread *th, VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, VkDevice *out)
{
    if (!ci || !out || !pd)
        return VK_ERROR_INITIALIZATION_FAILED;
    int pid = th->task->pid;
    /* Of the structures that extend VkDeviceCreateInfo only the device
     * memory report has a callback (OunceVK does not offer it). */
    for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_DEVICE_DEVICE_MEMORY_REPORT_CREATE_INFO_EXT) {
            guest_klog(th, "gpu[%d]: vkCreateDevice: a device memory report callback: refused", pid);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    /* What no program gets, whoever asks (the guest driver does not list
     * them either; this is for the table's other users). */
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
        const char *e = ci->ppEnabledExtensionNames[i];
        if (e && listed(e, k_hidden_dev_ext, COUNT(k_hidden_dev_ext))) {
            guest_klog(th, "gpu[%d]: vkCreateDevice: extension %.64s is not offered: refused", pid, e);
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
    }
    uint32_t nq = 0;
    for (uint32_t i = 0; i < ci->queueCreateInfoCount; i++)
        nq += ci->pQueueCreateInfos[i].queueCount;
    if (nq > MAX_QUEUES) {
        guest_klog(th, "gpu[%d]: vkCreateDevice: %u queues: refused", pid, nq);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!heap_has(DEVICE_HEAP)) {
        guest_klog(th, "gpu[%d]: vkCreateDevice: the heap has %llu MiB free, the loader keeps %llu MiB: refused", pid,
                   (unsigned long long)(heapGetFreeSize() >> 20), (unsigned long long)(g_floor >> 20));
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    /* Its instance, which may not go before the device is recorded. */
    gpu_lock(th);
    gpu_rec *r = rec_of(th);
    int ii = inst_of_pd(r, pd);
    VkInstance inst = ii >= 0 ? r->inst[ii].h : VK_NULL_HANDLE;
    if (ii >= 0)
        r->inst[ii].busy++;
    gpu_unlock(th);
    if (!inst) {
        guest_klog(th, "gpu[%d]: vkCreateDevice: a physical device none of its instances listed: refused", pid);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkDeviceCreateInfo c = *ci;
    c.enabledLayerCount = 0;
    c.ppEnabledLayerNames = NULL;
    VkResult res = p_CreateDevice(pd, &c, NULL, out);
    gpu_dev *d = res == VK_SUCCESS ? dev_new(*out, inst, ci, nq) : NULL;
    gpu_lock(th);
    int rc = d ? rec_add_dev(th, d) : -1;
    VkInstance gone = inst_unbusy(rec_of(th), inst);
    gpu_unlock(th);
    if (res == VK_SUCCESS && rc) {
        /* The loader is quitting, or memory is short: nothing may be left
         * that nobody would destroy. */
        dev_free(d);
        p_DestroyDevice(*out, NULL);
        *out = VK_NULL_HANDLE;
        res = VK_ERROR_INITIALIZATION_FAILED;
    }
    if (gone)
        p_DestroyInstance(gone, NULL);
    return res;
}

static VKAPI_ATTR VkResult VKAPI_CALL t_CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci,
                                                     const VkAllocationCallbacks *a, VkDevice *out)
{
    (void)a;
    int ok;
    ao_thread *th = drv_enter(&ok);
    if (!th)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = ok ? create_device(th, pd, ci, out) : VK_ERROR_INITIALIZATION_FAILED;
    drv_leave(th);
    return r;
}

/* The reaper's and vkDestroyDevice's end of a device whose queues are
 * idle: the fences that were left with it, then the device. */
static void dev_destroy(gpu_dev *d)
{
    for (uint32_t i = 0; i < d->nq; i++)
        if (d->idle[i])
            p_DestroyFence(d->h, d->idle[i], NULL);
    for (int i = 0; i < d->nwaits; i++)
        p_DestroyFence(d->h, d->waits[i], NULL);
    p_DestroyDevice(d->h, NULL);
    dev_free(d);
}

static void destroy_device(ao_thread *th, VkDevice h)
{
    int pid = th->task->pid;
    VkQueue q[MAX_QUEUES];
    uint32_t nq = 0;
    gpu_lock(th);
    gpu_rec *r = rec_of(th);
    int i = dev_find(r, h);
    int found = i >= 0 && !r->dev[i]->destroying;
    if (found) {
        r->dev[i]->destroying = 1;
        nq = r->dev[i]->nq;
        memcpy(q, r->dev[i]->q, sizeof(*q) * nq);
    }
    gpu_unlock(th);
    if (!found) {
        guest_klog(th, "gpu[%d]: vkDestroyDevice of a device it did not make: refused", pid);
        return;
    }
    /* Its work must be done (the program's part); a fence behind each
     * queue makes sure, in slices: should the thread end meanwhile, the
     * device is the reaper's. */
    wait_idle(th, h, q, nq);
    gpu_lock(th);
    r = rec_of(th);
    gpu_dev *d = NULL;
    VkInstance gone = VK_NULL_HANDLE;
    if ((i = dev_find(r, h)) >= 0) {
        d = r->dev[i];
        dev_remove(r, i);
        int k = inst_find(r, d->inst);
        if (k >= 0 && r->inst[k].dead && !inst_used(r, k)) {
            gone = r->inst[k].h;
            inst_remove(r, k);
        }
    }
    gpu_unlock(th);
    if (d)
        dev_destroy(d);
    if (gone) {
        guest_klog(th, "gpu[%d]: the instance it destroyed before its last device goes now", pid);
        p_DestroyInstance(gone, NULL);
    }
}

static VKAPI_ATTR void VKAPI_CALL t_DestroyDevice(VkDevice d, const VkAllocationCallbacks *a)
{
    (void)a;
    if (!d)
        return;
    int ok;
    ao_thread *th = drv_enter(&ok);
    if (!th)
        return;
    if (ok)
        destroy_device(th, d);
    drv_leave(th);
}

/* The program's view of the extensions: without the hidden ones. */
static VKAPI_ATTR VkResult VKAPI_CALL t_EnumerateDeviceExtensionProperties(VkPhysicalDevice pd, const char *layer,
                                                                           uint32_t *pCount,
                                                                           VkExtensionProperties *pProps)
{
    if (layer)
        return p_EnumerateDeviceExtensionProperties(pd, layer, pCount, pProps);   /* (OunceVK has no layers) */
    uint32_t n = 0;
    VkResult r = p_EnumerateDeviceExtensionProperties(pd, NULL, &n, NULL);
    if (r < 0)
        return r;
    VkExtensionProperties *all = malloc(sizeof(*all) * (n ? n : 1));
    if (!all)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    r = p_EnumerateDeviceExtensionProperties(pd, NULL, &n, all);
    uint32_t out = 0;
    for (uint32_t i = 0; r >= 0 && i < n; i++) {
        if (listed(all[i].extensionName, k_hidden_dev_ext, COUNT(k_hidden_dev_ext)))
            continue;
        if (pProps) {
            if (out == *pCount) {
                r = VK_INCOMPLETE;
                break;
            }
            pProps[out] = all[i];
        }
        out++;
    }
    free(all);
    if (r >= 0)
        *pCount = out;
    return r;
}

/* ---- memory ------------------------------------------------------------------------ */

static VKAPI_ATTR VkResult VKAPI_CALL t_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo *ai,
                                                       const VkAllocationCallbacks *a, VkDeviceMemory *out)
{
    (void)a;
    int ok;
    ao_thread *th = drv_enter(&ok);
    if (!th)
        return p_AllocateMemory(d, ai, NULL, out);
    VkResult r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if (ok && ai) {
        if (heap_has(ai->allocationSize + ALLOC_SLACK)) {
            r = p_AllocateMemory(d, ai, NULL, out);
        } else {
            /* Once per program: one that tries smaller sizes in turn would
             * fill the log. */
            static int told;
            int pid = th->task->pid;
            if (__atomic_exchange_n(&told, pid, __ATOMIC_RELAXED) != pid)
                guest_klog(th, "gpu[%d]: vkAllocateMemory of %llu MiB refused: the heap has %llu MiB free, the loader "
                           "keeps %llu MiB (gpu_mem_mb in ubuntu-ounce.cfg is what programs are told they have)",
                           pid, (unsigned long long)(ai->allocationSize >> 20),
                           (unsigned long long)(heapGetFreeSize() >> 20), (unsigned long long)(g_floor >> 20));
        }
    }
    drv_leave(th);
    return r;
}

static void clamp_heaps(VkPhysicalDeviceMemoryProperties *mp)
{
    for (uint32_t i = 0; g_mem_cap && i < mp->memoryHeapCount && i < VK_MAX_MEMORY_HEAPS; i++)
        if (mp->memoryHeaps[i].size > g_mem_cap)
            mp->memoryHeaps[i].size = g_mem_cap;
}

static VKAPI_ATTR void VKAPI_CALL t_GetPhysicalDeviceMemoryProperties(VkPhysicalDevice pd,
                                                                      VkPhysicalDeviceMemoryProperties *mp)
{
    p_GetPhysicalDeviceMemoryProperties(pd, mp);
    clamp_heaps(mp);
}

/* vkGetPhysicalDeviceMemoryProperties2 and its KHR name. (OunceVK has no
 * VK_EXT_memory_budget; should a budget be asked for all the same, it is
 * no more than the heap either.) */
static VKAPI_ATTR void VKAPI_CALL t_GetPhysicalDeviceMemoryProperties2(VkPhysicalDevice pd,
                                                                       VkPhysicalDeviceMemoryProperties2 *mp)
{
    p_GetPhysicalDeviceMemoryProperties2(pd, mp);
    clamp_heaps(&mp->memoryProperties);
    for (VkBaseOutStructure *s = mp->pNext; s && g_mem_cap; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT) {
            VkPhysicalDeviceMemoryBudgetPropertiesEXT *b = (VkPhysicalDeviceMemoryBudgetPropertiesEXT *)s;
            for (uint32_t i = 0; i < VK_MAX_MEMORY_HEAPS; i++)
                if (b->heapBudget[i] > g_mem_cap)
                    b->heapBudget[i] = g_mem_cap;
        }
}

/* ---- the wrappers -------------------------------------------------------------------
 * One stub per command of gpu_vk_names.h's ao_vk_wrapped_commands, 8 bytes
 * each: x16 = its index, then ao_gpu_wrap_common, which keeps the argument
 * registers x0-x7 (a wrapped command takes no floating-point argument, and
 * further arguments stay on the stack, untouched) and asks
 * ao_gpu_wrap_enter what to do: either jump to OunceVK's function with the
 * arguments as they came, the allocator's now NULL (with the caller's lr:
 * it returns straight to the caller), or return the refusal (x0). */
#define AO_STR_(x) #x
#define AO_STR(x) AO_STR_(x)
extern char ao_gpu_wrap_stubs[] __attribute__((visibility("hidden")));
__asm__(".pushsection .text.ao_gpu_wrap,\"ax\",%progbits\n"
        ".global ao_gpu_wrap_stubs\n"
        ".hidden ao_gpu_wrap_stubs\n"
        ".type ao_gpu_wrap_stubs, %function\n"
        ".p2align 3\n"
        "ao_gpu_wrap_stubs:\n"
        ".set ao_gpu_wrap_i, 0\n"
        ".rept " AO_STR(AO_VK_WRAPPED_COMMANDS) "\n"
        "    mov  x16, #ao_gpu_wrap_i\n"
        "    b    ao_gpu_wrap_common\n"
        ".set ao_gpu_wrap_i, ao_gpu_wrap_i + 1\n"
        ".endr\n"
        ".size ao_gpu_wrap_stubs, .-ao_gpu_wrap_stubs\n"
        ".type ao_gpu_wrap_common, %function\n"
        "ao_gpu_wrap_common:\n"
        "    stp  x29, x30, [sp, #-80]!\n"
        "    mov  x29, sp\n"
        "    stp  x0, x1, [sp, #16]\n"
        "    stp  x2, x3, [sp, #32]\n"
        "    stp  x4, x5, [sp, #48]\n"
        "    stp  x6, x7, [sp, #64]\n"
        "    mov  x0, x16\n"
        "    add  x1, sp, #16\n"
        "    bl   ao_gpu_wrap_enter\n"
        "    mov  x16, x0\n"            /* the function, or 0: refused */
        "    mov  x17, x1\n"            /* the refusal */
        "    ldp  x0, x1, [sp, #16]\n"
        "    ldp  x2, x3, [sp, #32]\n"
        "    ldp  x4, x5, [sp, #48]\n"
        "    ldp  x6, x7, [sp, #64]\n"
        "    ldp  x29, x30, [sp], #80\n"
        "    cbz  x16, 1f\n"
        "    br   x16\n"
        "1:  mov  x0, x17\n"
        "    ret\n"
        ".size ao_gpu_wrap_common, .-ao_gpu_wrap_common\n"
        ".popsection\n");

/* OunceVK's function behind each stub: the first one a lookup gave, or a
 * later vkGetDeviceProcAddr's (OunceVK's own, where vkGetInstanceProcAddr
 * may give a trampoline; any of them serves every device). */
static void *volatile g_wrap_real[AO_VK_WRAPPED_COMMANDS];

typedef struct {
    void *fn;
    int64_t ret;
} wrap_go;

wrap_go ao_gpu_wrap_enter(uint64_t i, uint64_t *args) __attribute__((visibility("hidden")));
wrap_go ao_gpu_wrap_enter(uint64_t i, uint64_t *args)
{
    const struct ao_vk_wrapped *w = &ao_vk_wrapped_commands[i];
    void *fn = __atomic_load_n(&g_wrap_real[i], __ATOMIC_ACQUIRE);
    ao_thread *th = k_current();
    task *t = th ? th->task : NULL;
    if (t && t->fork_parent) {
        /* Once per child: one that ends runs every destructor it has. */
        static int told;
        if (__atomic_exchange_n(&told, t->pid, __ATOMIC_RELAXED) != t->pid)
            guest_klog(th, "gpu[%d]: a fork child may not use its parent's GPU objects before execve: %s refused (and "
                       "what follows)", t->pid, w->name);
        fn = NULL;
    }
    if (!fn)
        return (wrap_go){NULL, w->refused};
    if (w->allocator >= 0)
        args[w->allocator] = 0;
    return (wrap_go){fn, 0};
}

static int wrapped_cmp(const void *key, const void *elem)
{
    return strcmp(key, ((const struct ao_vk_wrapped *)elem)->name);
}

/* ---- the host table --------------------------------------------------------------- */

/* Names a Linux program never gets: the NWindow surface, and the debug
 * callbacks (see k_hidden_inst_ext). */
static const char *const k_refused[] = {
    "vkCreateViSurfaceNN",
    "vkCreateDebugUtilsMessengerEXT",
    "vkDestroyDebugUtilsMessengerEXT",
    "vkSubmitDebugUtilsMessageEXT",
    "vkCreateDebugReportCallbackEXT",
    "vkDestroyDebugReportCallbackEXT",
    "vkDebugReportMessageEXT",
};

/* The thunks, by the name they stand in for. slot: where an extension's
 * thunk finds OunceVK's function (the lookup that hands it out fills it);
 * the others' were resolved at the open. */
static const struct {
    const char *name;
    void *fn;
    void *volatile *slot;
} k_thunks[] = {
    {"vkCreateInstance", (void *)t_CreateInstance, NULL},
    {"vkDestroyInstance", (void *)t_DestroyInstance, NULL},
    {"vkEnumeratePhysicalDevices", (void *)t_EnumeratePhysicalDevices, NULL},
    {"vkEnumeratePhysicalDeviceGroups", (void *)t_EnumeratePhysicalDeviceGroups, NULL},
    {"vkEnumeratePhysicalDeviceGroupsKHR", (void *)t_EnumeratePhysicalDeviceGroups, NULL},
    {"vkCreateDevice", (void *)t_CreateDevice, NULL},
    {"vkEnumerateDeviceExtensionProperties", (void *)t_EnumerateDeviceExtensionProperties, NULL},
    {"vkGetPhysicalDeviceMemoryProperties", (void *)t_GetPhysicalDeviceMemoryProperties, NULL},
    {"vkGetPhysicalDeviceMemoryProperties2", (void *)t_GetPhysicalDeviceMemoryProperties2, NULL},
    {"vkGetPhysicalDeviceMemoryProperties2KHR", (void *)t_GetPhysicalDeviceMemoryProperties2, NULL},
    {"vkDestroyDevice", (void *)t_DestroyDevice, NULL},
    {"vkAllocateMemory", (void *)t_AllocateMemory, NULL},
    {"vkWaitForFences", (void *)t_WaitForFences, NULL},
    {"vkWaitSemaphores", (void *)t_WaitSemaphores, NULL},
    {"vkWaitSemaphoresKHR", (void *)t_WaitSemaphores, NULL},
    {"vkQueueWaitIdle", (void *)t_QueueWaitIdle, NULL},
    {"vkDeviceWaitIdle", (void *)t_DeviceWaitIdle, NULL},
    {"vkAcquireNextImageKHR", (void *)t_AcquireNextImageKHR, (void *volatile *)&p_AcquireNextImageKHR},
    {"vkAcquireNextImage2KHR", (void *)t_AcquireNextImage2KHR, (void *volatile *)&p_AcquireNextImage2KHR},
};

/* What a lookup hands out for name, given OunceVK's own answer real: a
 * thunk, a wrapper, or real itself; NULL where OunceVK has none (a command
 * of an extension the instance or device did not enable). direct: real is
 * vkGetDeviceProcAddr's (OunceVK's function, not a trampoline). */
static void *stand_in(const char *name, void *real, int direct)
{
    if (!real)
        return NULL;
    for (size_t i = 0; i < COUNT(k_thunks); i++)
        if (!strcmp(name, k_thunks[i].name)) {
            if (k_thunks[i].slot && (direct || !*k_thunks[i].slot))
                __atomic_store_n(k_thunks[i].slot, real, __ATOMIC_RELEASE);
            return k_thunks[i].fn;
        }
    const struct ao_vk_wrapped *w =
        bsearch(name, ao_vk_wrapped_commands, AO_VK_WRAPPED_COMMANDS, sizeof(*w), wrapped_cmp);
    if (!w)
        return real;
    size_t i = (size_t)(w - ao_vk_wrapped_commands);
    if (direct || !g_wrap_real[i])
        __atomic_store_n(&g_wrap_real[i], real, __ATOMIC_RELEASE);
    return ao_gpu_wrap_stubs + 8 * i;
}

static void *host_gdpa(void *device, const char *name);

static void *host_gipa(void *instance, const char *name)
{
    if (!name || listed(name, k_refused, COUNT(k_refused)))
        return NULL;
    /* The table's own lookups for the lookups, so that whoever uses the
     * table gets the thunks too. */
    if (!strcmp(name, "vkGetInstanceProcAddr"))
        return (void *)host_gipa;
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (void *)host_gdpa;
    return stand_in(name, (void *)vkGetInstanceProcAddr((VkInstance)instance, name), 0);
}

static void *host_gdpa(void *device, const char *name)
{
    if (!name)
        return NULL;
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (void *)host_gdpa;
    if (!strcmp(name, "vkDestroyDevice"))
        return (void *)t_DestroyDevice;
    if (!device || listed(name, k_refused, COUNT(k_refused)))
        return NULL;
    return stand_in(name, (void *)p_GetDeviceProcAddr((VkDevice)device, name), 1);
}

static int name_cmp(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

static void *host_gpdpa(void *instance, const char *name)
{
    if (!name || !bsearch(&name, ao_vk_physical_device_commands, AO_VK_PHYSICAL_DEVICE_COMMANDS, sizeof(char *), name_cmp))
        return NULL;
    /* Physical-device commands are OunceVK's for every instance; those of
     * an instance extension only for an instance that enabled it. */
    return stand_in(name, (void *)vkGetInstanceProcAddr(instance ? (VkInstance)instance : g_anchor, name), 0);
}

static void host_log(const char *msg)
{
    ao_thread *th = k_current();
    if (!th || !msg)
        return;
    char buf[200];
    int n = -1, pid = 0;
    /* The message is guest memory, checked under k_lock (in_kernel, as a
     * system call: the thread is not paused while it holds that lock, or
     * the log's). */
    gpu_lock(th);
    task *t = th->task;
    if (t && t->mm && t->state == TASK_RUNNING && !th->old_mm) {
        pid = t->pid;
        n = strncpy_from_user(buf, (uint64_t)(uintptr_t)msg, sizeof(buf));
        if (n == -LX_ENAMETOOLONG) {
            buf[sizeof(buf) - 1] = 0;
            n = (int)sizeof(buf) - 1;
        }
    }
    gpu_unlock(th);
    if (n >= 0)
        guest_klog(th, "gpu[%d]: %s", pid, buf);
}

/* Written by the GPU thread before the state is G_OPEN (api_version), read
 * by guest code after the hostcall returns its address. */
static struct ao_vk_host g_host = {
    .magic = AO_VK_HOST_MAGIC,
    .abi = AO_VK_ABI,
    .size = sizeof(struct ao_vk_host),
    .get_instance_proc_addr = host_gipa,
    .get_device_proc_addr = host_gdpa,
    .get_physical_device_proc_addr = host_gpdpa,
    .log = host_log,
};

/* ---- the reaper (the GPU thread) ---------------------------------------------------- */

/* A fence behind each of d's queues, once each (one that could not be
 * made or submitted is tried again next time). */
static void idle_start(gpu_dev *d)
{
    const VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (uint32_t i = 0; i < d->nq && !d->lost; i++) {
        if (d->idle[i])
            continue;
        VkFence f;
        VkResult r = p_CreateFence(d->h, &fci, NULL, &f);
        if (r == VK_SUCCESS) {
            r = p_QueueSubmit(d->q[i], 0, NULL, f);
            if (r == VK_SUCCESS)
                d->idle[i] = f;
            else
                p_DestroyFence(d->h, f, NULL);
        }
        if (r == VK_ERROR_DEVICE_LOST)
            d->lost = 1;
    }
}

/* 1 once d's queues are idle, waiting until end at most; or lost (it goes
 * all the same). */
static int idle_wait(gpu_dev *d, uint64_t end)
{
    if (d->lost)
        return 1;
    for (uint32_t i = 0; i < d->nq; i++)
        if (!d->idle[i])
            return 0;
    if (!d->nq)
        return 1;
    uint64_t now = now_ns();
    VkResult r = p_WaitForFences(d->h, d->nq, d->idle, VK_TRUE, end > now ? end - now : 0);
    if (r == VK_ERROR_DEVICE_LOST)
        d->lost = 1;
    return r == VK_SUCCESS || r == VK_ERROR_DEVICE_LOST;
}

/* Without k_lock: what r's program left. Devices whose queues are idle by
 * end go, the latest first, then the instances no device left needs.
 * 1 when nothing is left. */
static int reap_rec(gpu_rec *r, uint64_t end)
{
    for (int i = r->ndev - 1; i >= 0; i--)
        idle_start(r->dev[i]);
    int ndev = 0, ninst = 0;
    for (int i = r->ndev - 1; i >= 0; i--)
        if (idle_wait(r->dev[i], end)) {
            dev_destroy(r->dev[i]);
            dev_remove(r, i);
            ndev++;
        }
    for (int i = r->ninst - 1; i >= 0; i--)
        if (!inst_used(r, i)) {
            p_DestroyInstance(r->inst[i].h, NULL);
            inst_remove(r, i);
            ninst++;
        }
    if (ndev || ninst)
        klog("gpu: pid %d left %d device(s), %d instance(s): destroyed", r->pid, ndev, ninst);
    if (r->ndev && !r->told) {
        klog("gpu: pid %d left %d device(s) whose GPU work did not finish in %llu s: they stay (and their instance) "
             "until it does", r->pid, r->ndev, (unsigned long long)(REAP_WAIT_NS / 1000000000ULL));
        r->told = 1;
    }
    return !r->ndev && !r->ninst;
}

/* list's records, until end; what is left of them joins g_stuck. */
static void reap(gpu_rec *list, uint64_t end)
{
    while (list) {
        gpu_rec *r = list;
        list = r->next;
        if (reap_rec(r, end)) {
            rec_free(r);
        } else {
            r->next = g_stuck;
            g_stuck = r;
        }
    }
}

/* ---- the GPU thread ---------------------------------------------------------------- */

#define IPA(i, f) ((PFN_vk##f)vkGetInstanceProcAddr((i), "vk" #f))
#define DPA(d, f) ((PFN_vk##f)p_GetDeviceProcAddr((d), "vk" #f))

/* The self-test, on the GPU thread: a device on queue family 0, a 1 MiB
 * host-visible buffer filled by the GPU and read back. NULL, or what went
 * wrong (in why). It also resolves the device functions the thunks call. */
static const char *selftest(VkPhysicalDevice pd, const VkPhysicalDeviceMemoryProperties *mp, char *why, size_t len)
{
    uint64_t free0 = heapGetFreeSize(), t0 = now_ns();
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                   .queueFamilyIndex = 0,
                                   .queueCount = 1,
                                   .pQueuePriorities = &prio};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
    VkDevice dev = VK_NULL_HANDLE;
    VkResult r = p_CreateDevice(pd, &dci, NULL, &dev);
    if (r != VK_SUCCESS) {
        snprintf(why, len, "self-test: vkCreateDevice: %d", r);
        return why;
    }
    uint64_t free_dev = heapGetFreeSize();
    p_DeviceWaitIdle = DPA(dev, DeviceWaitIdle);
    p_GetDeviceQueue = DPA(dev, GetDeviceQueue);
    p_GetDeviceQueue2 = DPA(dev, GetDeviceQueue2);
    p_CreateFence = DPA(dev, CreateFence);
    p_DestroyFence = DPA(dev, DestroyFence);
    p_QueueSubmit = DPA(dev, QueueSubmit);
    p_WaitForFences = DPA(dev, WaitForFences);
    p_WaitSemaphores = DPA(dev, WaitSemaphores);
    p_QueueWaitIdle = DPA(dev, QueueWaitIdle);
    p_AllocateMemory = DPA(dev, AllocateMemory);
#define D(f) PFN_vk##f f = DPA(dev, f)
    D(CreateBuffer);
    D(DestroyBuffer);
    D(GetBufferMemoryRequirements);
    D(FreeMemory);
    D(BindBufferMemory);
    D(MapMemory);
    D(UnmapMemory);
    D(CreateCommandPool);
    D(DestroyCommandPool);
    D(AllocateCommandBuffers);
    D(BeginCommandBuffer);
    D(CmdFillBuffer);
    D(EndCommandBuffer);
#undef D
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    uint32_t *map = NULL;
    const char *bad = NULL;
    uint64_t fill_ns = 0;
    int leak = 0;
    if (!p_DeviceWaitIdle || !p_GetDeviceQueue || !p_GetDeviceQueue2 || !p_CreateFence || !p_DestroyFence ||
        !p_QueueSubmit || !p_WaitForFences || !p_WaitSemaphores || !p_QueueWaitIdle || !p_AllocateMemory ||
        !CreateBuffer || !DestroyBuffer || !GetBufferMemoryRequirements || !FreeMemory || !BindBufferMemory ||
        !MapMemory || !UnmapMemory || !CreateCommandPool || !DestroyCommandPool || !AllocateCommandBuffers ||
        !BeginCommandBuffer || !CmdFillBuffer || !EndCommandBuffer) {
        bad = "self-test: a device function is missing";
        goto out;
    }
    VkQueue queue;
    p_GetDeviceQueue(dev, 0, 0, &queue);
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                              .size = FILL_BYTES,
                              .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    if ((r = CreateBuffer(dev, &bci, NULL, &buf)) != VK_SUCCESS) {
        snprintf(why, len, "self-test: vkCreateBuffer: %d", r);
        bad = why;
        goto out;
    }
    VkMemoryRequirements req;
    GetBufferMemoryRequirements(dev, buf, &req);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < mp->memoryTypeCount && type == UINT32_MAX; i++)
        if ((req.memoryTypeBits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & want) == want)
            type = i;
    if (type == UINT32_MAX) {
        bad = "self-test: no host-visible, host-coherent memory type for the buffer";
        goto out;
    }
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
    if ((r = p_AllocateMemory(dev, &mai, NULL, &mem)) != VK_SUCCESS || (r = BindBufferMemory(dev, buf, mem, 0)) != VK_SUCCESS ||
        (r = MapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&map)) != VK_SUCCESS) {
        snprintf(why, len, "self-test: memory: %d", r);
        bad = why;
        goto out;
    }
    memset(map, 0, FILL_BYTES);   /* so that what is read back is the GPU's */
    VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0};
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                       .commandBufferCount = 1};
    VkCommandBufferBeginInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if ((r = CreateCommandPool(dev, &pci, NULL, &pool)) != VK_SUCCESS ||
        (cai.commandPool = pool, (r = AllocateCommandBuffers(dev, &cai, &cb)) != VK_SUCCESS) ||
        (r = BeginCommandBuffer(cb, &cbi)) != VK_SUCCESS) {
        snprintf(why, len, "self-test: command buffer: %d", r);
        bad = why;
        goto out;
    }
    CmdFillBuffer(cb, buf, 0, VK_WHOLE_SIZE, FILL_WORD);
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    if ((r = EndCommandBuffer(cb)) != VK_SUCCESS || (r = p_CreateFence(dev, &fci, NULL, &fence)) != VK_SUCCESS) {
        snprintf(why, len, "self-test: command buffer: %d", r);
        bad = why;
        goto out;
    }
    uint64_t t1 = now_ns();
    if ((r = p_QueueSubmit(queue, 1, &si, fence)) != VK_SUCCESS) {
        snprintf(why, len, "self-test: vkQueueSubmit: %d", r);
        bad = why;
        goto out;
    }
    r = p_WaitForFences(dev, 1, &fence, VK_TRUE, FILL_WAIT_NS);
    fill_ns = now_ns() - t1;
    if (r != VK_SUCCESS) {
        /* A GPU that did not finish may not let its device go either. */
        snprintf(why, len, "self-test: the fill did not finish in 2 s (%d); its device is left as it is", r);
        bad = why;
        leak = 1;
        goto out;
    }
    for (uint32_t i = 0; i < FILL_BYTES / 4; i++)
        if (map[i] != FILL_WORD) {
            snprintf(why, len, "self-test: word %u of the fill reads %#x, not %#x", i, map[i], FILL_WORD);
            bad = why;
            break;
        }
out:
    if (!leak) {
        if (fence)
            p_DestroyFence(dev, fence, NULL);
        if (pool)
            DestroyCommandPool(dev, pool, NULL);
        if (map)
            UnmapMemory(dev, mem);
        if (mem)
            FreeMemory(dev, mem, NULL);
        if (buf)
            DestroyBuffer(dev, buf, NULL);
        if (p_DeviceWaitIdle)
            p_DeviceWaitIdle(dev);
        p_DestroyDevice(dev, NULL);
    }
    int64_t dev_mib = ((int64_t)free_dev - (int64_t)free0) >> 20;
    int64_t left_mib = ((int64_t)heapGetFreeSize() - (int64_t)free0) >> 20;
    if (!bad)
        klog("gpu: self-test: filled 1 MiB in %llu us (all of it read back); %.1f ms in all; heap free %+lld MiB with "
             "the device, %+lld MiB after",
             (unsigned long long)(fill_ns / 1000), (double)(now_ns() - t0) / 1e6, (long long)dev_mib, (long long)left_mib);
    return bad;
}

/* On the GPU thread: opens the GPU. NULL, or what went wrong (in why). */
static const char *gpu_open(char *why, size_t len)
{
    uint64_t t0 = now_ns();
    p_CreateInstance = IPA(VK_NULL_HANDLE, CreateInstance);
    PFN_vkEnumerateInstanceExtensionProperties inst_ext = IPA(VK_NULL_HANDLE, EnumerateInstanceExtensionProperties);
    PFN_vkEnumerateInstanceVersion inst_version = IPA(VK_NULL_HANDLE, EnumerateInstanceVersion);
    if (!p_CreateInstance || !inst_ext || !inst_version)
        return "OunceVK's global functions are missing";
    uint32_t api = 0;
    inst_version(&api);
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                             .pApplicationName = "ubuntu-ounce",
                             .pEngineName = "ubuntu-ounce",
                             .apiVersion = VK_API_VERSION_1_4};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkResult r = p_CreateInstance(&ici, NULL, &g_anchor);
    if (r != VK_SUCCESS) {
        g_anchor = VK_NULL_HANDLE;
        snprintf(why, len, "vkCreateInstance: %d", r);
        return why;
    }
    p_DestroyInstance = IPA(g_anchor, DestroyInstance);
    p_EnumeratePhysicalDevices = IPA(g_anchor, EnumeratePhysicalDevices);
    p_EnumeratePhysicalDeviceGroups = IPA(g_anchor, EnumeratePhysicalDeviceGroups);
    p_EnumerateDeviceExtensionProperties = IPA(g_anchor, EnumerateDeviceExtensionProperties);
    p_GetPhysicalDeviceMemoryProperties = IPA(g_anchor, GetPhysicalDeviceMemoryProperties);
    p_GetPhysicalDeviceMemoryProperties2 = IPA(g_anchor, GetPhysicalDeviceMemoryProperties2);
    p_GetDeviceProcAddr = IPA(g_anchor, GetDeviceProcAddr);
    p_CreateDevice = IPA(g_anchor, CreateDevice);
    p_DestroyDevice = IPA(g_anchor, DestroyDevice);
    PFN_vkGetPhysicalDeviceProperties2 props2 = IPA(g_anchor, GetPhysicalDeviceProperties2);
    if (!p_DestroyInstance || !p_EnumeratePhysicalDevices || !p_EnumeratePhysicalDeviceGroups ||
        !p_EnumerateDeviceExtensionProperties || !p_GetPhysicalDeviceMemoryProperties ||
        !p_GetPhysicalDeviceMemoryProperties2 || !p_GetDeviceProcAddr || !p_CreateDevice || !p_DestroyDevice || !props2)
        return "OunceVK's instance functions are missing";
    /* The GPU opens here, on this thread, which OunceVK keeps as the GPU's
     * registration thread. */
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    uint32_t n = 1;
    r = p_EnumeratePhysicalDevices(g_anchor, &n, &pd);
    if (r < 0 || !n || !pd) {
        snprintf(why, len, "no GPU: vkEnumeratePhysicalDevices answered %d with %u device(s) (mesa.log may say why)", r, n);
        return why;
    }
    VkPhysicalDeviceDriverProperties drv = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &drv};
    props2(pd, &p2);
    VkPhysicalDeviceMemoryProperties mp;
    p_GetPhysicalDeviceMemoryProperties(pd, &mp);
    const VkPhysicalDeviceProperties *p = &p2.properties;
    uint64_t heap_mib = 0;
    for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
        heap_mib += mp.memoryHeaps[i].size >> 20;
    klog("gpu: open in %llu ms: %s, Vulkan %u.%u.%u, driver %u.%u.%u (%s: %s), %u heap(s) %llu MiB",
         (unsigned long long)((now_ns() - t0) / 1000000), p->deviceName, VK_API_VERSION_MAJOR(p->apiVersion),
         VK_API_VERSION_MINOR(p->apiVersion), VK_API_VERSION_PATCH(p->apiVersion), VK_VERSION_MAJOR(p->driverVersion),
         VK_VERSION_MINOR(p->driverVersion), VK_VERSION_PATCH(p->driverVersion), drv.driverName, drv.driverInfo,
         mp.memoryHeapCount, (unsigned long long)heap_mib);
    for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
        klog("gpu:   heap %u: %llu MiB, flags %#x (programs are told %llu MiB)", i,
             (unsigned long long)(mp.memoryHeaps[i].size >> 20), (unsigned)mp.memoryHeaps[i].flags,
             (unsigned long long)((g_mem_cap && mp.memoryHeaps[i].size > g_mem_cap ? g_mem_cap : mp.memoryHeaps[i].size) >> 20));
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        klog("gpu:   memory type %u: heap %u, flags %#x", i, mp.memoryTypes[i].heapIndex,
             (unsigned)mp.memoryTypes[i].propertyFlags);
    g_ninst_ext = MAX_EXT;
    if (inst_ext(NULL, &g_ninst_ext, g_inst_ext) < 0)
        g_ninst_ext = 0;
    g_host.api_version = api ? api : p->apiVersion;
    const char *bad = selftest(pd, &mp, why, len);
    if (bad)
        return bad;
    snprintf(why, len, "open: %.96s, Vulkan %u.%u.%u, %.96s", p->deviceName, VK_API_VERSION_MAJOR(p->apiVersion),
             VK_API_VERSION_MINOR(p->apiVersion), VK_API_VERSION_PATCH(p->apiVersion), drv.driverInfo);
    return NULL;
}

static int stuck_devices(void)
{
    int n = 0;
    for (gpu_rec *r = g_stuck; r; r = r->next)
        n += r->ndev;
    return n;
}

static void gpu_thread(void *arg)
{
    (void)arg;
    /* Mesa writes its messages to stderr; unbuffered, so that a crash
     * leaves them on the card. */
    char path[96];
    snprintf(path, sizeof(path), "%s/mesa.log", g_dir);
    if (freopen(path, "a", stderr)) {
        setvbuf(stderr, NULL, _IONBF, 0);
        fprintf(stderr, "=== ubuntu-ounce: the GPU opens\n");
    }
    /* No present of libounce's own may be under way, or start, while
     * OunceVK opens (display_nx.c). */
    display_gpu_opening();
    char why[sizeof(g_why)];
    const char *bad = gpu_open(why, sizeof(why));
    ao_lock(&k_lock);
    if (g_state != G_CLOSED) {   /* (the quit came while it opened) */
        g_state = bad ? G_FAILED : G_OPEN;
        snprintf(g_why, sizeof(g_why), "%s", bad ? bad : why);
    }
    kcond_broadcast(&g_cv);
    ao_unlock(&k_lock);
    if (bad)
        klog("gpu: did not open: %s (Vulkan programs get no GPU)", bad);
    /* The reaper, until the quit. Records whose devices are still busy
     * (g_stuck) are looked at again each time round, at least once a
     * second. */
    int leave = 0;
    for (;;) {
        ao_lock(&k_lock);
        if (!g_reap && !g_stop)
            kcond_wait(&g_work_cv, 1000000000LL);
        gpu_rec *list = g_reap;
        g_reap = NULL;
        int stop = g_stop;
        uint64_t quit_end = g_quit_end;
        leave = g_leave;
        ao_unlock(&k_lock);
        if (stop && leave)
            break;   /* a thread may be inside OunceVK: nothing more of it is touched */
        reap(list, stop ? quit_end : now_ns() + REAP_WAIT_NS);
        gpu_rec *stuck = g_stuck;
        g_stuck = NULL;
        reap(stuck, stop ? quit_end : 0);
        if (stop)
            break;
    }
    int left = stuck_devices();
    if (leave || left) {
        klog("gpu: %s: what is left (and the anchor instance) is OunceVK's to close as ubuntu-ounce exits",
             leave ? "a program's thread may be inside OunceVK" : "a program's GPU work did not finish");
    } else if (g_anchor && p_DestroyInstance) {
        /* The last instance: OunceVK closes the GPU (about 170 ms). */
        uint64_t t0 = now_ns();
        p_DestroyInstance(g_anchor, NULL);
        g_anchor = VK_NULL_HANDLE;
        klog("gpu: closed in %llu ms", (unsigned long long)((now_ns() - t0) / 1000000));
    }
}

/* k_lock held. 0, or -1 when the thread could not start (G_FAILED). */
static int gpu_start(void)
{
    if (g_state != G_OFF)
        return 0;
    g_state = G_OPENING;
    snprintf(g_why, sizeof(g_why), "opening");
    g_touched = 1;
    Result rc = threadCreate(&g_thread, gpu_thread, NULL, NULL, GPU_STACK, GPU_PRIO, -2);
    if (R_SUCCEEDED(rc)) {
        rc = threadStart(&g_thread);
        if (R_FAILED(rc))
            threadClose(&g_thread);
    }
    if (R_FAILED(rc)) {
        g_state = G_FAILED;
        snprintf(g_why, sizeof(g_why), "the GPU thread could not start (%#x)", rc);
        klog("gpu: %s", g_why);
        kcond_broadcast(&g_cv);
        return -1;
    }
    g_thread_live = 1;
    return 0;
}

/* ---- the system call ------------------------------------------------------------------ */

long ao_hostcall(ao_thread *th, uint64_t op, uint64_t iface, uint64_t abi, uint64_t out)
{
    if (!g_enabled || iface != AO_IFACE_VULKAN)
        return -LX_ENOSYS;
    switch (op) {
    case AO_HC_QUERY:
        return AO_VK_ABI;
    case AO_HC_INFO: {
        /* abi: the buffer, out: its length. The answer: the text's length. */
        const char *s = g_state == G_OFF ? "not open yet: the first Vulkan program opens it" : g_why;
        size_t n = strlen(s);
        if (out) {
            size_t k = n < out - 1 ? n : (size_t)out - 1;
            char z = 0;
            if (copy_to_user(abi, s, k) || copy_to_user(abi + k, &z, 1))
                return -LX_EFAULT;
        }
        return (long)n;
    }
    case AO_HC_OPEN:
        break;
    default:
        return -LX_EINVAL;
    }
    if (abi != AO_VK_ABI)
        return -LX_EPROTO;
    if (th->task->fork_parent)
        return -LX_EPERM;
    uint64_t addr = 0;
    if (copy_to_user(out, &addr, 8))
        return -LX_EFAULT;
    if (g_state == G_OFF)
        gpu_start();
    while (g_state == G_OPENING) {
        if (k_should_die(th->task))
            return -LX_EINTR;
        kcond_wait(&g_cv, OPEN_SLICE_NS);
    }
    if (g_state != G_OPEN)
        return -LX_ENODEV;
    addr = (uint64_t)(uintptr_t)&g_host;
    return copy_to_user(out, &addr, 8) ? -LX_EFAULT : 0;
}

/* ---- configuration and the quit ----------------------------------------------------------- */

int gpu_is_open(void) { return g_touched; }
int gpu_built_in(void) { return 1; }

int kplat_pause(Thread *th);
void kplat_where(Thread *th, uint64_t *pc, uint64_t *lr, uint64_t *sp);
void kplat_close_paused(Thread *th);
int kplat_in_loader_code(Thread *th);

/* k_lock within 3 s, or 0 (a thread that will not let go: the shutdown
 * goes on without it, as nx/main.c's does). */
static int lock_for_shutdown(void)
{
    for (int i = 0; i < 600; i++) {
        if (mutexTryLock(&k_lock))
            return 1;
        svcSleepThread(5000000);
    }
    return 0;
}

/* k_lock held, at the quit, once every program has ended or been frozen
 * (nx/main.c): the guest threads that may still be inside OunceVK, or go
 * back into it. One in a thunk (in_driver, even while it is in the loader's
 * lock: it calls OunceVK again after), one the quit paused in the NRO's
 * code, and one it could not pause that is not in the loader either. (A
 * thread that stops by the loader once the programs are frozen ends there:
 * drv_settle, ao_dispatch.) */
static int threads_in_driver(void)
{
    int n = 0;
    for (ao_thread *t = k_live; t; t = t->live_next) {
        if (__atomic_load_n(&t->in_driver, __ATOMIC_SEQ_CST))
            n++;
        else if (t->paused || t->fork_paused)
            n += kplat_in_loader_code((Thread *)t->hthread);
        else
            n += !__atomic_load_n(&t->in_kernel, __ATOMIC_SEQ_CST);
    }
    return n;
}

/* The quit (k_shutdown_run, before the display's fb_close). What the
 * programs made is destroyed, then the anchor: the GPU closes before the
 * framebuffer does. Unless a thread may still be inside OunceVK: then
 * nothing of OunceVK is touched any more (its locks may be that thread's,
 * and it may be using what would be destroyed), and OunceVK's own exit
 * (__nx_gpu_exit, as ubuntu-ounce returns to the homebrew menu) closes the
 * GPU with everything in it. */
static void gpu_shutdown(void *arg)
{
    (void)arg;
    int locked = lock_for_shutdown();
    if (locked) {
        int inside = threads_in_driver();
        if (inside) {
            g_leave = 1;
            klog("gpu: %d thread(s) may still be inside OunceVK: what the programs made is left to OunceVK's exit",
                 inside);
        } else {
            while (g_live)
                rec_to_reaper(g_live);
        }
        g_quit_end = now_ns() + QUIT_REAP_NS;
        /* No program gets the table from here on. */
        if (g_state != G_FAILED) {
            g_state = G_CLOSED;
            snprintf(g_why, sizeof(g_why), "closed: ubuntu-ounce is quitting");
        }
        g_stop = 1;
        kcond_broadcast(&g_cv);
        kcond_broadcast(&g_work_cv);
        ao_unlock(&k_lock);
    } else {
        klog("gpu: the kernel lock is held by a thread that will not let go; the programs' GPU objects stay");
        g_leave = 1;
        g_stop = 1;
        kcond_broadcast(&g_work_cv);
    }
    if (!g_thread_live)
        return;
    if (R_SUCCEEDED(svcWaitSynchronizationSingle(g_thread.handle, STOP_WAIT_NS))) {
        threadClose(&g_thread);
        g_thread_live = 0;
        return;
    }
    /* A GPU that hangs keeps its waits from ending. Paused, the thread
     * cannot run the NRO's code once the homebrew menu has replaced it. */
    uint64_t pc = 0, lr = 0, sp = 0;
    if (kplat_pause(&g_thread)) {
        kplat_where(&g_thread, &pc, &lr, &sp);
        klog("gpu: the GPU thread did not end in %lld s: paused for good at pc %#llx (lr %#llx)", STOP_WAIT_NS / 1000000000LL,
             (unsigned long long)pc, (unsigned long long)lr);
        kplat_close_paused(&g_thread);
    } else {
        klog("gpu: the GPU thread did not end in %lld s and holds the kernel lock; it is left running",
             STOP_WAIT_NS / 1000000000LL);
    }
}

int gpu_configure(int enabled, int open_at_boot, const char *dir, char *const *env, uint64_t mem_bytes)
{
    g_enabled = enabled;
    if (!enabled)
        return 0;   /* gpu=0: nothing at all (no thread, no reserve, no shutdown step) */
    kcond_init(&g_cv);
    kcond_init(&g_work_cv);
    snprintf(g_dir, sizeof(g_dir), "%s", dir);
    g_mem_cap = mem_bytes;
    g_floor = be_loader_reserve();
    /* Mesa reads the loader's environment (newlib's), not a program's: set
     * here, before any other thread reads it. */
    for (int i = 0; env && env[i] && i < MAX_ENV; i++) {
        char kv[256];
        snprintf(kv, sizeof(kv), "%s", env[i]);
        char *eq = strchr(kv, '=');
        if (!eq || eq == kv) {
            klog("gpu: gpu_env=%s: not NAME=VALUE; ignored", env[i]);
            continue;
        }
        *eq = 0;
        setenv(kv, eq + 1, 1);
        klog("gpu: Mesa's environment: %s=%s", kv, eq + 1);
    }
    k_on_shutdown(gpu_shutdown, NULL);
    if (open_at_boot) {
        ao_lock(&k_lock);
        gpu_start();
        ao_unlock(&k_lock);
    }
    return 0;
}
