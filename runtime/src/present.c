#include "runtime.h"
#include "ps5host.h"

#if defined(PS5_TARGET) && !defined(SAR_PS5_NO_RADV)

#define VK_NO_PROTOTYPES
#include "display_surface.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance instance, const char *name);

static VkInstance g_instance;
static VkDevice g_device;
static VkQueue g_queue;
static VkSwapchainKHR g_swap;
static VkCommandPool g_pool;
static VkCommandBuffer g_cmd;
static VkImage g_images[3];
static uint32_t g_image_n;
static int g_ready;
static int g_failed;
static uint32_t g_frames;

static PFN_vkGetDeviceProcAddr g_gdpa;
static PFN_vkCreateSwapchainKHR g_create_swap;
static PFN_vkGetSwapchainImagesKHR g_get_images;
static PFN_vkAcquireNextImageKHR g_acquire;
static PFN_vkQueuePresentKHR g_present;
static PFN_vkCreateCommandPool g_create_pool;
static PFN_vkAllocateCommandBuffers g_alloc_cmd;
static PFN_vkBeginCommandBuffer g_begin;
static PFN_vkEndCommandBuffer g_end;
static PFN_vkCmdPipelineBarrier g_barrier;
static PFN_vkCmdClearColorImage g_clear;
static PFN_vkQueueSubmit g_submit;
static PFN_vkQueueWaitIdle g_wait;
static PFN_vkCreateFence g_create_fence;
static PFN_vkWaitForFences g_wait_fences;
static PFN_vkResetFences g_reset_fences;
static VkFence g_fence;

static void fail(const char *what, int code) {
    if (!g_failed) {
        host_log_sync("present", "%s failed (%d); scanout stays off", what, code);
    }
    g_failed = 1;
}

static PFN_vkVoidFunction icd(VkInstance instance, const char *name) {
    return vk_icdGetInstanceProcAddr(instance, name);
}

static int has_ext(const VkExtensionProperties *exts, uint32_t count, const char *name) {
    uint32_t i;
    for (i = 0; i < count; i++) {
        if (strcmp(exts[i].extensionName, name) == 0) {
            return 1;
        }
    }
    return 0;
}

static void mesa_cache_dir(void) {
    char dir[576];
    const char *root = host_data_root();
    if (!root || !root[0]) {
        return;
    }
    snprintf(dir, sizeof dir, "%s/mesa-cache", root);
    setenv("MESA_SHADER_CACHE_DIR", dir, 1);
    host_log_sync("present", "MESA_SHADER_CACHE_DIR=%s", dir);
}

static PFN_vkVoidFunction dev_proc(const char *name) {
    PFN_vkVoidFunction fn = NULL;
    if (g_gdpa && g_device) {
        fn = g_gdpa(g_device, name);
    }
    if (!fn) {
        fn = icd(g_instance, name);
    }
    return fn;
}

int present_init(void) {
    PFN_vkEnumerateInstanceExtensionProperties enum_inst;
    PFN_vkCreateInstance create;
    PFN_vkEnumeratePhysicalDevices enum_devs;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties qprops;
    PFN_vkCreateDevice create_dev;
    PFN_vkGetDeviceQueue get_queue;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR formats_fn;
    VkApplicationInfo app;
    VkInstanceCreateInfo ici;
    VkDeviceQueueCreateInfo qci;
    VkDeviceCreateInfo dci;
    VkExtensionProperties inst_exts[64];
    const char *want_inst[2];
    uint32_t want_n = 0;
    const char *dev_ext[] = {"VK_KHR_swapchain"};
    float prio = 1.0f;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    uint32_t n = 0;
    uint32_t i;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkExtent2D extent;
    uint32_t qcount = 0;
    VkQueueFamilyProperties qf[8];
    uint32_t family = 0;
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    VkColorSpaceKHR colorspace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkSwapchainCreateInfoKHR sw;
    VkResult result;

    if (g_ready || g_failed) {
        return g_ready ? 0 : -1;
    }
    mesa_cache_dir();
    enum_inst = (PFN_vkEnumerateInstanceExtensionProperties)icd(
        VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    create = (PFN_vkCreateInstance)icd(VK_NULL_HANDLE, "vkCreateInstance");
    if (!enum_inst || !create) {
        fail("vk_icdGetInstanceProcAddr", -1);
        return -1;
    }
    n = 64;
    result = enum_inst(NULL, &n, inst_exts);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        n = 0;
    }
    if (n > 64) {
        n = 64;
    }
    if (has_ext(inst_exts, n, "VK_KHR_surface")) {
        want_inst[want_n++] = "VK_KHR_surface";
    }
    if (has_ext(inst_exts, n, "VK_KHR_display")) {
        want_inst[want_n++] = "VK_KHR_display";
    }
    host_log_sync("present", "instance exts=%u surface=%d display=%d", n,
                  has_ext(inst_exts, n, "VK_KHR_surface"), has_ext(inst_exts, n, "VK_KHR_display"));
    if (want_n < 2) {
        fail("VK_KHR_display", -1);
        return -1;
    }
    memset(&app, 0, sizeof app);
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "sar-ps5";
    app.applicationVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    app.pEngineName = "sar-ps5";
    app.engineVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    app.apiVersion = VK_API_VERSION_1_3;
    memset(&ici, 0, sizeof ici);
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = want_n;
    ici.ppEnabledExtensionNames = want_inst;
    result = create(&ici, NULL, &g_instance);
    if (result != VK_SUCCESS || !g_instance) {
        fail("vkCreateInstance", (int)result);
        return -1;
    }
    enum_devs = (PFN_vkEnumeratePhysicalDevices)icd(g_instance, "vkEnumeratePhysicalDevices");
    qprops = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)icd(
        g_instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    create_dev = (PFN_vkCreateDevice)icd(g_instance, "vkCreateDevice");
    g_gdpa = (PFN_vkGetDeviceProcAddr)icd(g_instance, "vkGetDeviceProcAddr");
    formats_fn = (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)icd(
        g_instance, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    if (!enum_devs || !qprops || !create_dev) {
        fail("display procs", -1);
        return -1;
    }
    n = 1;
    if (enum_devs(g_instance, &n, &gpu) != VK_SUCCESS || !gpu) {
        fail("enumerate devices", -1);
        return -1;
    }
    result = sar_display_surface(icd, g_instance, gpu, (VkExtent2D){1920, 1080}, 60000, &surface, &extent);
    if (result != VK_SUCCESS) {
        fail("display surface", (int)result);
        return -1;
    }
    if (formats_fn) {
        VkSurfaceFormatKHR fmts[16];
        uint32_t fn = 16;
        int chosen = 0;
        result = formats_fn(gpu, surface, &fn, fmts);
        if ((result == VK_SUCCESS || result == VK_INCOMPLETE) && fn) {
            if (fn > 16) {
                fn = 16;
            }
            for (i = 0; i < fn; i++) {
                if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) {
                    format = fmts[i].format;
                    colorspace = fmts[i].colorSpace;
                    chosen = 1;
                    break;
                }
            }
            if (!chosen) {
                format = fmts[0].format;
                colorspace = fmts[0].colorSpace;
            }
        }
    }
    host_log_sync("present", "surface format=%d colorspace=%d", (int)format, (int)colorspace);
    qprops(gpu, &qcount, NULL);
    if (qcount > 8) {
        qcount = 8;
    }
    qprops(gpu, &qcount, qf);
    for (i = 0; i < qcount; i++) {
        if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            family = i;
            break;
        }
    }
    memset(&qci, 0, sizeof qci);
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    memset(&dci, 0, sizeof dci);
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = dev_ext;
    result = create_dev(gpu, &dci, NULL, &g_device);
    if (result != VK_SUCCESS) {
        fail("vkCreateDevice", (int)result);
        return -1;
    }
    get_queue = (PFN_vkGetDeviceQueue)dev_proc("vkGetDeviceQueue");
    g_create_swap = (PFN_vkCreateSwapchainKHR)dev_proc("vkCreateSwapchainKHR");
    g_get_images = (PFN_vkGetSwapchainImagesKHR)dev_proc("vkGetSwapchainImagesKHR");
    g_acquire = (PFN_vkAcquireNextImageKHR)dev_proc("vkAcquireNextImageKHR");
    g_present = (PFN_vkQueuePresentKHR)dev_proc("vkQueuePresentKHR");
    g_create_pool = (PFN_vkCreateCommandPool)dev_proc("vkCreateCommandPool");
    g_alloc_cmd = (PFN_vkAllocateCommandBuffers)dev_proc("vkAllocateCommandBuffers");
    g_begin = (PFN_vkBeginCommandBuffer)dev_proc("vkBeginCommandBuffer");
    g_end = (PFN_vkEndCommandBuffer)dev_proc("vkEndCommandBuffer");
    g_barrier = (PFN_vkCmdPipelineBarrier)dev_proc("vkCmdPipelineBarrier");
    g_clear = (PFN_vkCmdClearColorImage)dev_proc("vkCmdClearColorImage");
    g_submit = (PFN_vkQueueSubmit)dev_proc("vkQueueSubmit");
    g_wait = (PFN_vkQueueWaitIdle)dev_proc("vkQueueWaitIdle");
    g_create_fence = (PFN_vkCreateFence)dev_proc("vkCreateFence");
    g_wait_fences = (PFN_vkWaitForFences)dev_proc("vkWaitForFences");
    g_reset_fences = (PFN_vkResetFences)dev_proc("vkResetFences");
    if (!get_queue || !g_create_swap || !g_acquire || !g_present || !g_clear || !g_create_fence) {
        fail("device procs", -1);
        return -1;
    }
    get_queue(g_device, family, 0, &g_queue);
    {
        VkFenceCreateInfo fi;
        memset(&fi, 0, sizeof fi);
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (g_create_fence(g_device, &fi, NULL, &g_fence) != VK_SUCCESS) {
            fail("fence", -1);
            return -1;
        }
    }
    memset(&sw, 0, sizeof sw);
    sw.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sw.surface = surface;
    sw.minImageCount = 2;
    sw.imageFormat = format;
    sw.imageColorSpace = colorspace;
    sw.imageExtent = extent;
    sw.imageArrayLayers = 1;
    sw.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    sw.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sw.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    sw.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sw.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sw.clipped = VK_TRUE;
    result = g_create_swap(g_device, &sw, NULL, &g_swap);
    if (result != VK_SUCCESS) {
        fail("swapchain", (int)result);
        return -1;
    }
    g_image_n = 3;
    result = g_get_images(g_device, g_swap, &g_image_n, g_images);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        fail("swapchain images", (int)result);
        return -1;
    }
    {
        VkCommandPoolCreateInfo pi;
        VkCommandBufferAllocateInfo ai;
        memset(&pi, 0, sizeof pi);
        pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = family;
        if (g_create_pool(g_device, &pi, NULL, &g_pool) != VK_SUCCESS) {
            fail("command pool", -1);
            return -1;
        }
        memset(&ai, 0, sizeof ai);
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = g_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (g_alloc_cmd(g_device, &ai, &g_cmd) != VK_SUCCESS) {
            fail("command buffer", -1);
            return -1;
        }
    }
    g_ready = 1;
    host_log_sync("present", "swapchain %ux%u images=%u clear=0.05,0.12,0.28",
                  extent.width,
                  extent.height, g_image_n);
    return 0;
}

void present_frame(void) {
    uint32_t index = 0;
    VkResult result;
    VkCommandBufferBeginInfo bi;
    VkImageMemoryBarrier bar;
    VkClearColorValue color;
    VkImageSubresourceRange range;
    VkSubmitInfo submit;
    VkPresentInfoKHR present;
    if (!g_ready) {
        return;
    }
    g_reset_fences(g_device, 1, &g_fence);
    result = g_acquire(g_device, g_swap, 1000000000ull, VK_NULL_HANDLE, g_fence, &index);
    g_wait_fences(g_device, 1, &g_fence, VK_TRUE, 1000000000ull);
    if (result != VK_SUCCESS || index >= g_image_n) {
        fail("acquire", (int)result);
        g_ready = 0;
        return;
    }
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    g_begin(g_cmd, &bi);
    memset(&range, 0, sizeof range);
    range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    range.levelCount = 1;
    range.layerCount = 1;
    memset(&bar, 0, sizeof bar);
    bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = g_images[index];
    bar.subresourceRange = range;
    g_barrier(g_cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
              NULL, 1, &bar);
    color.float32[0] = 0.05f;
    color.float32[1] = 0.12f;
    color.float32[2] = 0.28f;
    color.float32[3] = 1.0f;
    g_clear(g_cmd, g_images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
    bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.dstAccessMask = 0;
    bar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    g_barrier(g_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0,
              NULL, 1, &bar);
    g_end(g_cmd);
    memset(&submit, 0, sizeof submit);
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &g_cmd;
    if (g_submit(g_queue, 1, &submit, VK_NULL_HANDLE) != VK_SUCCESS) {
        fail("submit", -1);
        g_ready = 0;
        return;
    }
    g_wait(g_queue);
    memset(&present, 0, sizeof present);
    present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present.swapchainCount = 1;
    present.pSwapchains = &g_swap;
    present.pImageIndices = &index;
    if (g_present(g_queue, &present) != VK_SUCCESS) {
        fail("present", -1);
        g_ready = 0;
        return;
    }
    g_frames++;
    if (g_frames == 1 || (g_frames % 300u) == 0u) {
        host_log("present", "frame %u", g_frames);
    }
}

#else

int present_init(void) {
    return 0;
}

void present_frame(void) {}

#endif
