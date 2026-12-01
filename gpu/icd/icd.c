/* SPDX-License-Identifier: MIT
 *
 * libvulkan_ounce.so: ubuntu-ounce's guest Vulkan driver (milestone G1, no
 * window system of its own yet). A glibc aarch64 library, built by
 * gpu/build.sh against Ubuntu's glibc.
 *
 * Ubuntu's Khronos loader (vulkan-icd-loader) finds it through
 * /usr/share/vulkan/icd.d/ounce_icd.aarch64.json. It asks ubuntu-ounce's
 * loader for OunceVK's entry points with one system call (AO_NR_HOSTCALL,
 * gpu/ao_gpu_abi.h) and hands them on: OunceVK runs in the same address
 * space, and its handles pass through unchanged (its objects start with
 * ICD_LOADER_MAGIC, as every Mesa driver's do). What it does itself:
 *   - the loader interface (versions 5 to 7);
 *   - the instance and device extensions a Linux program may see: not
 *     VK_NN_vi_surface (Horizon's window), nor debug report and utils
 *     (OunceVK would call their callbacks on its own threads, where guest
 *     code must not run; the Khronos loader still offers both for its own
 *     messages), nor VK_EXT_external_memory_host (until the loader can pin
 *     imported pages, G3); the host refuses them as well;
 *   - creating and destroying instances and devices, which go to the host's
 *     thunks (they keep a record per process, and drop allocation
 *     callbacks, which this driver never passes on either).
 * Everything else the host's table answers is the host's business: its
 * thunks and wrappers (waits in slices, memory limits, no allocation
 * callbacks, nothing for a fork child) are what this driver hands on.
 *
 * Where there is no GPU (the PC loader, Linux itself, an NRO built without
 * it, or no gpu=1 in ubuntu-ounce.cfg) the system call answers ENOSYS: the
 * driver lists no extensions and its vkCreateInstance says
 * VK_ERROR_INCOMPATIBLE_DRIVER, so that the Khronos loader leaves it out
 * (and fails vkCreateInstance with that when no other driver is there).
 * AO_VK_DEBUG=1 prints why on stderr.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include <vulkan/vk_icd.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>      /* syscall */

#include "ao_gpu_abi.h"

#define EXPORT __attribute__((visibility("default")))
#define COUNT(a) (sizeof(a) / sizeof(*(a)))

static const struct ao_vk_host *g_host;
static int g_host_err;      /* the hostcall's errno when it failed (ENOSYS: no GPU here) */

/* The system call, as the kernel answers it: a value, or -errno. */
static long hostcall(uint64_t op, uint64_t a2, uint64_t a3)
{
    long r = syscall(AO_NR_HOSTCALL, op, AO_IFACE_VULKAN, a2, a3);
    return r == -1 ? -errno : r;
}

/* Why there is no GPU, on stderr, when AO_VK_DEBUG is set. */
static void tell(int err)
{
    const char *v = getenv("AO_VK_DEBUG");
    if (!v || !*v || !strcmp(v, "0"))
        return;
    if (err == ENOSYS) {
        fprintf(stderr, "libvulkan_ounce: no GPU here: the system call answered ENOSYS (the PC loader, an NRO built "
                        "with AO_GPU=0, or no gpu=1 in ubuntu-ounce.cfg)\n");
        return;
    }
    char info[256] = "";
    long n = hostcall(AO_HC_INFO, (uint64_t)(uintptr_t)info, sizeof(info));
    fprintf(stderr, "libvulkan_ounce: no GPU: %s%s%s\n", strerror(err), n >= 0 ? ": " : "", n >= 0 ? info : "");
}

static const struct ao_vk_host *host(void)
{
    const struct ao_vk_host *h = __atomic_load_n(&g_host, __ATOMIC_ACQUIRE);
    if (h || g_host_err)
        return h;
    uint64_t addr = 0;
    long r = hostcall(AO_HC_OPEN, AO_VK_ABI, (uint64_t)(uintptr_t)&addr);
    if (r < 0 || !addr) {
        g_host_err = r < 0 ? (int)-r : EIO;
        tell(g_host_err);
        return NULL;
    }
    h = (const struct ao_vk_host *)(uintptr_t)addr;
    /* Any host has the fields this driver uses (up to log); a later one
     * would be looked up with AO_VK_HOST_HAS first. */
    if (h->magic != AO_VK_HOST_MAGIC || h->abi != AO_VK_ABI || h->size < AO_VK_HOST_MIN_SIZE) {
        g_host_err = EPROTO;
        tell(g_host_err);
        return NULL;
    }
    __atomic_store_n(&g_host, h, __ATOMIC_RELEASE);
    return h;
}

static PFN_vkVoidFunction hgipa(VkInstance i, const char *name)
{
    const struct ao_vk_host *h = host();
    return h ? (PFN_vkVoidFunction)h->get_instance_proc_addr(i, name) : NULL;
}

/* ---- what a Linux program may see ------------------------------------------ */

static const char *const k_hide_instance[] = {
    "VK_NN_vi_surface",
    "VK_EXT_debug_report",
    "VK_EXT_debug_utils",
};
static const char *const k_hide_device[] = {
    "VK_EXT_external_memory_host",
};

static int listed(const char *name, const char *const *list, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!strcmp(name, list[i]))
            return 1;
    return 0;
}

/* The host's list without the hidden names (Vulkan's count/fill protocol). */
static VkResult filter_props(const VkExtensionProperties *all, uint32_t n_all, const char *const *hide, size_t n_hide,
                             uint32_t *pCount, VkExtensionProperties *pProps)
{
    uint32_t n = 0;
    VkResult res = VK_SUCCESS;
    for (uint32_t i = 0; i < n_all; i++) {
        if (listed(all[i].extensionName, hide, n_hide))
            continue;
        if (pProps) {
            if (n == *pCount) {
                res = VK_INCOMPLETE;
                break;
            }
            pProps[n] = all[i];
        }
        n++;
    }
    *pCount = n;
    return res;
}

static VKAPI_ATTR VkResult VKAPI_CALL ao_EnumerateInstanceExtensionProperties(const char *layer, uint32_t *pCount,
                                                                              VkExtensionProperties *pProps)
{
    if (layer)
        return VK_ERROR_LAYER_NOT_PRESENT;
    PFN_vkEnumerateInstanceExtensionProperties f =
        (PFN_vkEnumerateInstanceExtensionProperties)hgipa(NULL, "vkEnumerateInstanceExtensionProperties");
    if (!f) {
        /* No GPU here: no extensions. An error would fail the program's own
         * enumeration in the Khronos loader (1.4.363), whatever other
         * drivers it has; vkCreateInstance's VK_ERROR_INCOMPATIBLE_DRIVER
         * is what makes it skip this one. */
        *pCount = 0;
        return VK_SUCCESS;
    }
    VkExtensionProperties all[64];
    uint32_t n_all = COUNT(all);
    VkResult r = f(NULL, &n_all, all);
    if (r < 0)
        return r;
    return filter_props(all, n_all, k_hide_instance, COUNT(k_hide_instance), pCount, pProps);
}

static VKAPI_ATTR VkResult VKAPI_CALL ao_EnumerateInstanceLayerProperties(uint32_t *pCount, VkLayerProperties *p)
{
    (void)p;
    *pCount = 0;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL ao_EnumerateInstanceVersion(uint32_t *pApiVersion)
{
    const struct ao_vk_host *h = host();
    if (!h)
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    *pApiVersion = h->api_version;
    return VK_SUCCESS;
}

/* The program's extensions without the ones this driver hides (the Khronos
 * loader passes only names the driver listed; this is a second line, so
 * that the host never sees VK_NN_vi_surface from a Linux program). Layers
 * and allocation callbacks never go to the host. */
static VKAPI_ATTR VkResult VKAPI_CALL ao_CreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a,
                                                        VkInstance *pInstance)
{
    (void)a;
    PFN_vkCreateInstance f = (PFN_vkCreateInstance)hgipa(NULL, "vkCreateInstance");   /* the host's thunk */
    if (!f)
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    const char *names[64];
    uint32_t n = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount && n < COUNT(names); i++)
        if (!listed(ci->ppEnabledExtensionNames[i], k_hide_instance, COUNT(k_hide_instance)))
            names[n++] = ci->ppEnabledExtensionNames[i];
    VkInstanceCreateInfo c = *ci;
    c.enabledLayerCount = 0;
    c.ppEnabledLayerNames = NULL;
    c.enabledExtensionCount = n;
    c.ppEnabledExtensionNames = n ? names : NULL;
    return f(&c, NULL, pInstance);
}

static VKAPI_ATTR void VKAPI_CALL ao_DestroyInstance(VkInstance i, const VkAllocationCallbacks *a)
{
    (void)a;
    PFN_vkDestroyInstance f = (PFN_vkDestroyInstance)hgipa(i, "vkDestroyInstance");
    if (f)
        f(i, NULL);
}

static VKAPI_ATTR VkResult VKAPI_CALL ao_EnumerateDeviceExtensionProperties(VkPhysicalDevice pd, const char *layer,
                                                                            uint32_t *pCount,
                                                                            VkExtensionProperties *pProps)
{
    if (layer)
        return VK_ERROR_LAYER_NOT_PRESENT;
    const struct ao_vk_host *h = host();
    /* A core physical-device command: the same function for every
     * instance, so the host looks it up without one. */
    PFN_vkEnumerateDeviceExtensionProperties f =
        h ? (PFN_vkEnumerateDeviceExtensionProperties)h->get_physical_device_proc_addr(NULL, "vkEnumerateDeviceExtensionProperties")
          : NULL;
    if (!f)
        return VK_ERROR_INITIALIZATION_FAILED;
    uint32_t n_all = 0;
    VkResult r = f(pd, NULL, &n_all, NULL);
    if (r < 0)
        return r;
    VkExtensionProperties *all = malloc(sizeof(*all) * (n_all ? n_all : 1));
    if (!all)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    r = f(pd, NULL, &n_all, all);
    if (r >= 0)
        r = filter_props(all, n_all, k_hide_device, COUNT(k_hide_device), pCount, pProps);
    free(all);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL ao_CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci,
                                                      const VkAllocationCallbacks *a, VkDevice *pDevice)
{
    (void)a;
    const struct ao_vk_host *h = host();
    PFN_vkCreateDevice f = h ? (PFN_vkCreateDevice)h->get_physical_device_proc_addr(NULL, "vkCreateDevice") : NULL;
    if (!f)
        return VK_ERROR_INITIALIZATION_FAILED;
    const char *names[256];
    uint32_t n = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount && n < COUNT(names); i++)
        if (!listed(ci->ppEnabledExtensionNames[i], k_hide_device, COUNT(k_hide_device)))
            names[n++] = ci->ppEnabledExtensionNames[i];
    VkDeviceCreateInfo c = *ci;
    c.enabledLayerCount = 0;
    c.ppEnabledLayerNames = NULL;
    c.enabledExtensionCount = n;
    c.ppEnabledExtensionNames = n ? names : NULL;
    return f(pd, &c, NULL, pDevice);   /* the host's thunk records the device for this process */
}

static VKAPI_ATTR void VKAPI_CALL ao_DestroyDevice(VkDevice d, const VkAllocationCallbacks *a)
{
    (void)a;
    const struct ao_vk_host *h = host();
    PFN_vkDestroyDevice f = h ? (PFN_vkDestroyDevice)h->get_device_proc_addr(d, "vkDestroyDevice") : NULL;
    if (f)
        f(d, NULL);
}

/* ---- name lookup ---------------------------------------------------------------- */

struct own {
    const char *name;
    PFN_vkVoidFunction fn;
};

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ao_GetDeviceProcAddr(VkDevice d, const char *name);
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance i, const char *name);
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance i, const char *name);
EXPORT VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pVersion);

#define OWN(n) {"vk" #n, (PFN_vkVoidFunction)ao_##n}
/* What the driver answers for without an instance. */
static const struct own k_global[] = {
    OWN(CreateInstance),
    OWN(EnumerateInstanceExtensionProperties),
    OWN(EnumerateInstanceLayerProperties),
    OWN(EnumerateInstanceVersion),
};
/* ... and with one; the rest is the host's. */
static const struct own k_instance[] = {
    OWN(DestroyInstance),
    OWN(EnumerateDeviceExtensionProperties),
    OWN(CreateDevice),
    OWN(GetDeviceProcAddr),
    OWN(DestroyDevice),
};
static const struct own k_device[] = {
    OWN(GetDeviceProcAddr),
    OWN(DestroyDevice),
};

static PFN_vkVoidFunction find(const struct own *t, size_t n, const char *name)
{
    for (size_t i = 0; i < n; i++)
        if (!strcmp(t[i].name, name))
            return t[i].fn;
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ao_GetDeviceProcAddr(VkDevice d, const char *name)
{
    if (!name)
        return NULL;
    PFN_vkVoidFunction f = find(k_device, COUNT(k_device), name);
    if (f)
        return f;
    const struct ao_vk_host *h = host();
    return h ? (PFN_vkVoidFunction)h->get_device_proc_addr(d, name) : NULL;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance i, const char *name)
{
    if (!name)
        return NULL;
    /* Interface version 7: the loader may ask for these here rather than
     * look them up as exports. */
    if (!strcmp(name, "vkGetInstanceProcAddr") || !strcmp(name, "vk_icdGetInstanceProcAddr"))
        return (PFN_vkVoidFunction)vk_icdGetInstanceProcAddr;
    if (!strcmp(name, "vk_icdGetPhysicalDeviceProcAddr"))
        return (PFN_vkVoidFunction)vk_icdGetPhysicalDeviceProcAddr;
    if (!strcmp(name, "vk_icdNegotiateLoaderICDInterfaceVersion"))
        return (PFN_vkVoidFunction)vk_icdNegotiateLoaderICDInterfaceVersion;
    PFN_vkVoidFunction f = find(k_global, COUNT(k_global), name);
    if (f || !i)
        return f;
    if ((f = find(k_instance, COUNT(k_instance), name)))
        return f;
    return hgipa(i, name);   /* the host refuses vkCreateViSurfaceNN and the debug callbacks */
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance i, const char *name)
{
    if (!name)
        return NULL;
    if (!strcmp(name, "vkEnumerateDeviceExtensionProperties") || !strcmp(name, "vkCreateDevice"))
        return find(k_instance, COUNT(k_instance), name);
    const struct ao_vk_host *h = host();
    return h ? (PFN_vkVoidFunction)h->get_physical_device_proc_addr(i, name) : NULL;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pVersion)
{
    if (*pVersion < 5)
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    if (*pVersion > 7)
        *pVersion = 7;
    return VK_SUCCESS;
}
