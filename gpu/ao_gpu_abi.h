/* SPDX-License-Identifier: MIT
 *
 * The ABI between ubuntu-ounce's loader and the guest Vulkan driver,
 * /usr/lib/libvulkan_ounce.so. The loader (loader/src/sys.c,
 * loader/src/gpu_nx.c) and the driver (gpu/icd/icd.c) both include it.
 * Plain C, nothing beyond stdint.
 *
 * The driver asks for the host's table with one system call:
 *   x8 = AO_NR_HOSTCALL, x0 = op, x1 = iface, x2 = abi,
 *   x3 = the guest address of a u64 that receives the table's address
 * (for AO_HC_INFO: x2 = a buffer, x3 = its length). Linux, qemu-user and an
 * ubuntu-ounce without a GPU answer -ENOSYS, so the driver can always ask.
 *
 * Results: 0 (QUERY: the host's ABI; INFO: the text's length), or
 *   -ENOSYS  no GPU here: the PC build, an NRO built with AO_GPU=0, gpu=0
 *            in ubuntu-ounce.cfg, or an iface the host does not have
 *   -ENODEV  OunceVK did not open the GPU (INFO and ubuntu-ounce.log say why)
 *   -EPROTO  the driver was built for another ABI
 *   -EFAULT  x3 does not point at writable memory
 *   -EPERM   a fork child that has not called execve yet (it shares its
 *            parent's memory, and the parent's GPU objects with it)
 *   -EINTR   the process was killed while the GPU was opening
 *
 * After that the driver calls the table's functions directly: guest and
 * host share one address space and one calling convention (AAPCS64), and
 * OunceVK uses TPIDRRO_EL0 only, which every guest thread has. Handles the
 * host returns are OunceVK's own objects, passed through unchanged (they
 * start with ICD_LOADER_MAGIC, as every Mesa driver's do).
 *
 * The table only grows: a new field goes at the end, and `size` tells a
 * driver which fields its host has. Every host has those up to `log`
 * (AO_VK_HOST_MIN_SIZE): a driver asks for no more, and looks at `size`
 * before it uses a later field (AO_VK_HOST_HAS), so that a newer driver
 * still works with an older host. Anything that can call an aarch64
 * function pointer can use the table, so that a later x86 path (FEX's
 * Vulkan thunks, or DXVK) can reach OunceVK through it too: what the host
 * makes sure of (records, waits in slices, memory limits, no allocation
 * callbacks, nothing for a fork child) it does in the table's functions,
 * not in the guest driver.
 */
#pragma once
#include <stdint.h>

/* "OUN": far above lx_abi.h's NR_max (512), so the loader's handlers for
 * Linux's own numbers never see it, and Linux itself answers ENOSYS. */
#define AO_NR_HOSTCALL   0x4f554eu

#define AO_HC_QUERY      0      /* -> the host's ABI for iface */
#define AO_HC_OPEN       1      /* opens the GPU (the first caller waits), writes the table's address */
#define AO_HC_INFO       2      /* x2 = buffer, x3 = length: how the GPU is, as text (why it is not there) */

#define AO_IFACE_VULKAN  1
#define AO_VK_ABI        1
#define AO_VK_HOST_MAGIC 0x4b564f41u   /* "AOVK" in memory */

#define AO_VK_HOST_HAS_DISPLAY 1u      /* display_* below work (G2) */

struct ao_display_info {
    uint32_t width, height;     /* the screen, in pixels */
    uint32_t refresh_mhz;       /* 60000 */
    uint32_t docked;
};

/* Function pointers are host code, called directly from guest code. */
struct ao_vk_host {
    uint32_t magic;             /* AO_VK_HOST_MAGIC */
    uint16_t abi;               /* AO_VK_ABI */
    uint16_t size;              /* sizeof(struct ao_vk_host) as the host built it */
    uint32_t api_version;       /* the host instance's version (OunceVK: 1.4.354) */
    uint32_t flags;             /* AO_VK_HOST_* */
    /* PFN_vkGetInstanceProcAddr: a host thunk or wrapper where the loader
     * must take part (instances and devices made and destroyed, waits with
     * no end of their own, memory, whatever takes a VkAllocationCallbacks or
     * destroys, frees, resets or unmaps), else OunceVK's own function. NULL
     * for what a Linux program must not have (vkCreateViSurfaceNN, debug
     * callbacks). */
    void *(*get_instance_proc_addr)(void *instance, const char *name);
    /* PFN_vkGetDeviceProcAddr, the same way. */
    void *(*get_device_proc_addr)(void *device, const char *name);
    /* vk_icdGetPhysicalDeviceProcAddr's answer: physical-device commands
     * only, NULL for any other name. instance may be NULL. */
    void *(*get_physical_device_proc_addr)(void *instance, const char *name);
    /* One line into ubuntu-ounce.log, as "gpu[pid]: msg". */
    void (*log)(const char *msg);
    /* G2 (VK_KHR_display); NULL before. */
    int (*display_info)(struct ao_display_info *out);
    int32_t (*display_surface)(void *host_instance, uint64_t *out_surface);   /* a VI surface on the default window */
    int32_t (*display_acquire)(void *host_device, uint32_t w, uint32_t h, uint64_t timeout_ns);
    void (*display_release)(void *host_device);
};

/* The fields every host has (up to log), and whether host h has field f. */
#define AO_VK_HOST_MIN_SIZE 48u
#define AO_VK_HOST_HAS(h, f) \
    ((h)->size >= __builtin_offsetof(struct ao_vk_host, f) + sizeof(((struct ao_vk_host *)0)->f))

/* Two compilers build the two sides (the devkit's GCC, the NDK's clang for
 * glibc): both must lay the table out alike (LP64, AAPCS64). */
_Static_assert(__builtin_offsetof(struct ao_vk_host, display_info) == AO_VK_HOST_MIN_SIZE, "AO_VK_HOST_MIN_SIZE");
_Static_assert(__builtin_offsetof(struct ao_vk_host, abi) == 4, "ao_vk_host.abi");
_Static_assert(__builtin_offsetof(struct ao_vk_host, size) == 6, "ao_vk_host.size");
_Static_assert(__builtin_offsetof(struct ao_vk_host, api_version) == 8, "ao_vk_host.api_version");
_Static_assert(__builtin_offsetof(struct ao_vk_host, get_instance_proc_addr) == 16, "ao_vk_host.get_instance_proc_addr");
_Static_assert(__builtin_offsetof(struct ao_vk_host, log) == 40, "ao_vk_host.log");
_Static_assert(__builtin_offsetof(struct ao_vk_host, display_release) == 72, "ao_vk_host.display_release");
_Static_assert(sizeof(struct ao_vk_host) == 80, "ao_vk_host");
