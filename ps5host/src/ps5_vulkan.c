#include "ps5host.h"

#ifdef SAR_PS5_NO_RADV

void ps5_vulkan_probe(void) {
    host_log_sync("vulkan", "RADV not linked (SAR_PS5_NO_RADV)");
}

#else

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance instance, const char *name);
extern void shader_set_mesh_native(int enabled);

static void mesa_cache_dir(void) {
    char dir[576];
    const char *root = host_data_root();
    if (!root || !root[0]) {
        return;
    }
    snprintf(dir, sizeof dir, "%s/mesa-cache", root);
    setenv("MESA_SHADER_CACHE_DIR", dir, 1);
}

static int has_name(const VkExtensionProperties *exts, uint32_t count, const char *name) {
    uint32_t i;
    for (i = 0; i < count; i++) {
        if (strcmp(exts[i].extensionName, name) == 0) {
            return 1;
        }
    }
    return 0;
}

void ps5_vulkan_probe(void) {
    PFN_vkCreateInstance create;
    PFN_vkDestroyInstance destroy;
    PFN_vkEnumeratePhysicalDevices enum_devs;
    PFN_vkGetPhysicalDeviceProperties props_fn;
    PFN_vkEnumerateDeviceExtensionProperties enum_ext;
    VkApplicationInfo app;
    VkInstance instance = VK_NULL_HANDLE;
    VkInstanceCreateInfo info;
    VkResult result;
    uint32_t count = 0;
    VkPhysicalDevice devs[4];
    uint32_t i;

    host_log_sync("vulkan", "probe begin");
    mesa_cache_dir();
    /* RADV's global vkGetInstanceProcAddr(NULL, ...) does not resolve
     * vkCreateInstance on this console. The ICD entry does. */
    create = (PFN_vkCreateInstance)vk_icdGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");
    if (!create) {
        host_log_sync("vulkan", "vk_icdGetInstanceProcAddr vkCreateInstance missing");
        return;
    }
    memset(&app, 0, sizeof app);
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "sar-ps5";
    app.applicationVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    app.pEngineName = "sar-ps5";
    app.engineVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    app.apiVersion = VK_API_VERSION_1_3;
    memset(&info, 0, sizeof info);
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    result = create(&info, NULL, &instance);
    if (result != VK_SUCCESS || !instance) {
        host_log_sync("vulkan", "vkCreateInstance failed %d", (int)result);
        return;
    }
    destroy = (PFN_vkDestroyInstance)vk_icdGetInstanceProcAddr(instance, "vkDestroyInstance");
    enum_devs = (PFN_vkEnumeratePhysicalDevices)vk_icdGetInstanceProcAddr(
        instance, "vkEnumeratePhysicalDevices");
    props_fn = (PFN_vkGetPhysicalDeviceProperties)vk_icdGetInstanceProcAddr(
        instance, "vkGetPhysicalDeviceProperties");
    enum_ext = (PFN_vkEnumerateDeviceExtensionProperties)vk_icdGetInstanceProcAddr(
        instance, "vkEnumerateDeviceExtensionProperties");
    if (!destroy || !enum_devs || !props_fn || !enum_ext) {
        host_log_sync("vulkan", "device entry points missing");
        if (destroy) {
            destroy(instance, NULL);
        }
        return;
    }
    count = 4;
    result = enum_devs(instance, &count, devs);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        host_log_sync("vulkan", "enumerate devices failed %d", (int)result);
        destroy(instance, NULL);
        return;
    }
    host_log_sync("vulkan", "devices=%u", count);
    {
        int any_mesh = 0;
        for (i = 0; i < count && i < 4; i++) {
            VkPhysicalDeviceProperties props;
            VkExtensionProperties *exts = NULL;
            uint32_t ext_count = 0;
            int mesh = 0;
            props_fn(devs[i], &props);
            if (enum_ext(devs[i], NULL, &ext_count, NULL) == VK_SUCCESS && ext_count) {
                exts = calloc(ext_count, sizeof *exts);
                if (exts && enum_ext(devs[i], NULL, &ext_count, exts) == VK_SUCCESS) {
                    mesh = has_name(exts, ext_count, "VK_EXT_mesh_shader") ||
                           has_name(exts, ext_count, "VK_NV_mesh_shader");
                }
            }
            free(exts);
            any_mesh = any_mesh || mesh;
            host_log_sync("vulkan", "gpu%u name=%s exts=%u mesh_shader=%d", i, props.deviceName,
                          ext_count, mesh);
        }
        shader_set_mesh_native(any_mesh);
        host_log_sync("vulkan", any_mesh ? "mesh and task SPIR-V will be submitted"
                                         : "mesh and task SPIR-V will be skipped");
    }
    destroy(instance, NULL);
    host_log_sync("vulkan", "probe end");
}

#endif
