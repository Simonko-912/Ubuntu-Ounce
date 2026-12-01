/* SPDX-License-Identifier: MIT
 *
 * ounce-vktest: does the GPU work for a Linux program? Through Ubuntu's
 * Khronos loader (libvulkan.so.1, from vulkan-icd-loader) and whatever
 * driver it finds (on ubuntu-ounce: libvulkan_ounce.so, and OunceVK behind
 * it), it makes an instance and a device on the first GPU, has the GPU
 * fill 1 MiB of host-visible memory on queue family 0, waits up to 2 s for
 * it, and reads it all back. It prints the GPU's name, the fill's time in
 * microseconds and OK, and exits 0; or what failed, and exits 1.
 *
 * Built by gpu/build.sh; installed as /usr/local/bin/ounce-vktest (and on
 * the SD card's route, sdmc:/switch/ubuntu-ounce/gpu/ounce-vktest).
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define FILL_BYTES (1u << 20)
#define FILL_WORD 0x21544b56u   /* "VKT!" */
#define WAIT_NS 2000000000ull

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkDevice dev;

static const char *result_name(VkResult r)
{
    switch (r) {
#define R(x) case x: return #x;
    R(VK_SUCCESS) R(VK_NOT_READY) R(VK_TIMEOUT) R(VK_INCOMPLETE) R(VK_ERROR_OUT_OF_HOST_MEMORY)
    R(VK_ERROR_OUT_OF_DEVICE_MEMORY) R(VK_ERROR_INITIALIZATION_FAILED) R(VK_ERROR_DEVICE_LOST)
    R(VK_ERROR_MEMORY_MAP_FAILED) R(VK_ERROR_LAYER_NOT_PRESENT) R(VK_ERROR_EXTENSION_NOT_PRESENT)
    R(VK_ERROR_FEATURE_NOT_PRESENT) R(VK_ERROR_INCOMPATIBLE_DRIVER) R(VK_ERROR_TOO_MANY_OBJECTS)
#undef R
    default: return "VkResult";
    }
}

static int fail(const char *what, VkResult r)
{
    printf("ounce-vktest: %s: %s (%d)\n", what, result_name(r), r);
    if (r == VK_ERROR_INCOMPATIBLE_DRIVER)
        printf("ounce-vktest: no Vulkan driver took it: AO_VK_DEBUG=1 says why libvulkan_ounce did not\n");
    return 1;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#define IPA(f) PFN_vk##f f = (PFN_vk##f)gipa(inst, "vk" #f)
#define DPA(f) PFN_vk##f f = (PFN_vk##f)GetDeviceProcAddr(dev, "vk" #f)

int main(void)
{
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        printf("ounce-vktest: %s (the Khronos loader: pacman -S vulkan-icd-loader)\n", dlerror());
        return 1;
    }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    if (!gipa) {
        printf("ounce-vktest: libvulkan.so.1 has no vkGetInstanceProcAddr\n");
        return 1;
    }
    IPA(CreateInstance);
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                             .pApplicationName = "ounce-vktest",
                             .apiVersion = VK_API_VERSION_1_0};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkResult r = CreateInstance(&ici, NULL, &inst);
    if (r != VK_SUCCESS)
        return fail("vkCreateInstance", r);
    IPA(DestroyInstance);
    IPA(EnumeratePhysicalDevices);
    IPA(GetPhysicalDeviceProperties);
    IPA(GetPhysicalDeviceMemoryProperties);
    IPA(GetPhysicalDeviceQueueFamilyProperties);
    IPA(CreateDevice);
    IPA(GetDeviceProcAddr);
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    uint32_t n = 1;
    r = EnumeratePhysicalDevices(inst, &n, &pd);
    if (r < 0 || !n)
        return fail("vkEnumeratePhysicalDevices (no GPU)", r < 0 ? r : VK_ERROR_INITIALIZATION_FAILED);
    VkPhysicalDeviceProperties props;
    GetPhysicalDeviceProperties(pd, &props);
    VkPhysicalDeviceMemoryProperties mp;
    GetPhysicalDeviceMemoryProperties(pd, &mp);
    VkQueueFamilyProperties qf;
    uint32_t nqf = 1;
    GetPhysicalDeviceQueueFamilyProperties(pd, &nqf, &qf);
    if (!nqf || !(qf.queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT))) {
        printf("ounce-vktest: %s: queue family 0 cannot fill a buffer\n", props.deviceName);
        return 1;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                   .queueFamilyIndex = 0,
                                   .queueCount = 1,
                                   .pQueuePriorities = &prio};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
    if ((r = CreateDevice(pd, &dci, NULL, &dev)) != VK_SUCCESS)
        return fail("vkCreateDevice", r);
    DPA(DestroyDevice);
    DPA(GetDeviceQueue);
    DPA(CreateBuffer);
    DPA(DestroyBuffer);
    DPA(GetBufferMemoryRequirements);
    DPA(AllocateMemory);
    DPA(FreeMemory);
    DPA(BindBufferMemory);
    DPA(MapMemory);
    DPA(CreateCommandPool);
    DPA(DestroyCommandPool);
    DPA(AllocateCommandBuffers);
    DPA(BeginCommandBuffer);
    DPA(CmdFillBuffer);
    DPA(EndCommandBuffer);
    DPA(CreateFence);
    DPA(DestroyFence);
    DPA(QueueSubmit);
    DPA(WaitForFences);
    VkQueue queue;
    GetDeviceQueue(dev, 0, 0, &queue);

    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                              .size = FILL_BYTES,
                              .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer buf;
    if ((r = CreateBuffer(dev, &bci, NULL, &buf)) != VK_SUCCESS)
        return fail("vkCreateBuffer", r);
    VkMemoryRequirements req;
    GetBufferMemoryRequirements(dev, buf, &req);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++)
        if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
            type = i;
    if (type == UINT32_MAX) {
        printf("ounce-vktest: %s: no host-visible, coherent memory for the buffer\n", props.deviceName);
        return 1;
    }
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
    VkDeviceMemory mem;
    if ((r = AllocateMemory(dev, &mai, NULL, &mem)) != VK_SUCCESS)
        return fail("vkAllocateMemory", r);
    if ((r = BindBufferMemory(dev, buf, mem, 0)) != VK_SUCCESS)
        return fail("vkBindBufferMemory", r);
    uint32_t *map;
    if ((r = MapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&map)) != VK_SUCCESS)
        return fail("vkMapMemory", r);
    memset(map, 0, FILL_BYTES);   /* what is read back is then the GPU's */

    VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0};
    VkCommandPool pool;
    if ((r = CreateCommandPool(dev, &pci, NULL, &pool)) != VK_SUCCESS)
        return fail("vkCreateCommandPool", r);
    VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                       .commandPool = pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                       .commandBufferCount = 1};
    VkCommandBuffer cb;
    if ((r = AllocateCommandBuffers(dev, &cai, &cb)) != VK_SUCCESS)
        return fail("vkAllocateCommandBuffers", r);
    VkCommandBufferBeginInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if ((r = BeginCommandBuffer(cb, &cbi)) != VK_SUCCESS)
        return fail("vkBeginCommandBuffer", r);
    CmdFillBuffer(cb, buf, 0, VK_WHOLE_SIZE, FILL_WORD);
    if ((r = EndCommandBuffer(cb)) != VK_SUCCESS)
        return fail("vkEndCommandBuffer", r);
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    if ((r = CreateFence(dev, &fci, NULL, &fence)) != VK_SUCCESS)
        return fail("vkCreateFence", r);
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    uint64_t t0 = now_ns();
    if ((r = QueueSubmit(queue, 1, &si, fence)) != VK_SUCCESS)
        return fail("vkQueueSubmit", r);
    r = WaitForFences(dev, 1, &fence, VK_TRUE, WAIT_NS);
    uint64_t us = (now_ns() - t0) / 1000;
    if (r != VK_SUCCESS) {
        /* A GPU that did not finish: nothing is destroyed (the device may
         * not let go); ubuntu-ounce destroys it when the program's memory goes. */
        printf("ounce-vktest: %s: the fill did not finish in %llu us\n", props.deviceName, (unsigned long long)us);
        return fail("vkWaitForFences", r);
    }
    uint32_t bad = 0, first_bad = 0, bad_word = 0;
    for (uint32_t i = 0; i < FILL_BYTES / 4; i++)
        if (map[i] != FILL_WORD && !bad++) {
            first_bad = i;
            bad_word = map[i];
        }
    DestroyFence(dev, fence, NULL);
    DestroyCommandPool(dev, pool, NULL);
    DestroyBuffer(dev, buf, NULL);
    FreeMemory(dev, mem, NULL);
    DestroyDevice(dev, NULL);
    DestroyInstance(inst, NULL);
    if (bad) {
        printf("ounce-vktest: %s: filled 1 MiB in %llu us, but %u of %u words differ (the first, word %u, reads %#x, "
               "not %#x): FAILED\n",
               props.deviceName, (unsigned long long)us, bad, FILL_BYTES / 4, first_bad, bad_word, FILL_WORD);
        return 1;
    }
    printf("ounce-vktest: %s: filled 1 MiB in %llu us, all of it read back: OK\n", props.deviceName,
           (unsigned long long)us);
    return 0;
}
