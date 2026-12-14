#define VK_NO_PROTOTYPES
#include "display_surface.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int missing_modes, bound, fail_create, no_planes;
static unsigned qhd_refresh;
static unsigned last_plane, last_stack;
static VkDisplayModeKHR last_mode;

static VkResult VKAPI_CALL displays(VkPhysicalDevice gpu, uint32_t *n, VkDisplayPropertiesKHR *out) {
    (void)gpu;
    *n = 1;
    out->display = (VkDisplayKHR)(uintptr_t)17;
    return VK_INCOMPLETE;
}
static VkResult VKAPI_CALL modes(VkPhysicalDevice gpu, VkDisplayKHR display, uint32_t *n, VkDisplayModePropertiesKHR *out) {
    (void)gpu; (void)display;
    *n = qhd_refresh ? 4 : 3;
    if (out) {
        VkDisplayModePropertiesKHR list[4] = {
            {(VkDisplayModeKHR)(uintptr_t)1, {{3840, 2160}, 60000}},
            {(VkDisplayModeKHR)(uintptr_t)2, {{1920, 1080}, 59940}},
            {(VkDisplayModeKHR)(uintptr_t)3, {{1920, 1080}, 60000}},
            {(VkDisplayModeKHR)(uintptr_t)4, {{2560, 1440}, qhd_refresh}}
        };
        memcpy(out, list, *n*sizeof(*list));
    }
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL planes(VkPhysicalDevice gpu, uint32_t *n, VkDisplayPlanePropertiesKHR *out) {
    (void)gpu;
    *n = no_planes ? 0 : 3;
    if (out && *n) {
        out[0] = (VkDisplayPlanePropertiesKHR){(VkDisplayKHR)(uintptr_t)99, 6};
        out[1] = (VkDisplayPlanePropertiesKHR){VK_NULL_HANDLE, 7};
        out[2] = (VkDisplayPlanePropertiesKHR){bound ? (VkDisplayKHR)(uintptr_t)17 : VK_NULL_HANDLE, 8};
    }
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL supported(VkPhysicalDevice gpu, uint32_t i, uint32_t *n, VkDisplayKHR *out) {
    (void)gpu; (void)i; *n = 1;
    if (out) out[0] = (VkDisplayKHR)(uintptr_t)17;
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL create(VkInstance instance, const VkDisplaySurfaceCreateInfoKHR *info,
                                  const VkAllocationCallbacks *alloc, VkSurfaceKHR *out) {
    (void)instance; (void)alloc;
    last_mode = info->displayMode; last_plane = info->planeIndex; last_stack = info->planeStackIndex;
    if (fail_create) return VK_ERROR_INITIALIZATION_FAILED;
    *out = (VkSurfaceKHR)(uintptr_t)256;
    return VK_SUCCESS;
}
static PFN_vkVoidFunction VKAPI_CALL proc(VkInstance instance, const char *name) {
    (void)instance;
    if (!strcmp(name, "vkGetPhysicalDeviceDisplayPropertiesKHR")) return (PFN_vkVoidFunction)displays;
    if (!missing_modes && !strcmp(name, "vkGetDisplayModePropertiesKHR")) return (PFN_vkVoidFunction)modes;
    if (!strcmp(name, "vkGetPhysicalDeviceDisplayPlanePropertiesKHR")) return (PFN_vkVoidFunction)planes;
    if (!strcmp(name, "vkGetDisplayPlaneSupportedDisplaysKHR")) return (PFN_vkVoidFunction)supported;
    if (!strcmp(name, "vkCreateDisplayPlaneSurfaceKHR")) return (PFN_vkVoidFunction)create;
    return NULL;
}
int main(void) {
    VkInstance instance = (VkInstance)(uintptr_t)11;
    VkPhysicalDevice gpu = (VkPhysicalDevice)(uintptr_t)23;
    VkExtent2D preferred = {1920,1080}, extent;
    VkSurfaceKHR surface;
    bound = 1;
    if (sar_display_surface(proc,instance,gpu,preferred,60000,&surface,&extent) || !surface ||
        extent.width != 1920 || extent.height != 1080 || (uintptr_t)last_mode != 3 || last_plane != 2 || last_stack != 8) return 1;
    bound = 0;
    if (sar_display_surface(proc,instance,gpu,preferred,59930,&surface,&extent) ||
        (uintptr_t)last_mode != 2 || last_plane != 1 || last_stack != 7) return 2;
    if (sar_display_surface(proc,instance,gpu,(VkExtent2D){1280,720},60000,&surface,&extent) ||
        (uintptr_t)last_mode != 3 || extent.width != 1920) return 3;
    VkExtent2D qhd={2560,1440};
    if (sar_display_surface(proc,instance,gpu,qhd,60000,&surface,&extent) || (uintptr_t)last_mode!=3) return 7;
    qhd_refresh=30000;
    if (sar_display_surface(proc,instance,gpu,qhd,60000,&surface,&extent) || (uintptr_t)last_mode!=3) return 8;
    qhd_refresh=60000;
    if (sar_display_surface(proc,instance,gpu,qhd,60000,&surface,&extent) || (uintptr_t)last_mode!=3) return 9;
    qhd_refresh=119880;
    if (sar_display_surface(proc,instance,gpu,qhd,60000,&surface,&extent) || (uintptr_t)last_mode!=3) return 10;
    if (sar_display_surface_exact(proc,instance,gpu,qhd,119880,&surface,&extent) != VK_ERROR_INCOMPATIBLE_DISPLAY_KHR || surface) return 11;
    if (sar_display_surface_exact(proc,instance,gpu,qhd,60000,&surface,&extent) != VK_ERROR_INCOMPATIBLE_DISPLAY_KHR ||
        surface || extent.width || extent.height) return 12;
    qhd_refresh=0;
    fail_create = 1;
    if (sar_display_surface(proc,instance,gpu,preferred,60000,&surface,&extent) != VK_ERROR_INITIALIZATION_FAILED ||
        surface || extent.width || extent.height) return 4;
    fail_create = 0; no_planes = 1;
    if (sar_display_surface(proc,instance,gpu,preferred,60000,&surface,&extent) != VK_ERROR_INCOMPATIBLE_DISPLAY_KHR ||
        surface) return 5;
    no_planes = 0; missing_modes = 1;
    if (sar_display_surface(proc,instance,gpu,preferred,60000,&surface,&extent) != VK_ERROR_EXTENSION_NOT_PRESENT ||
        surface) return 6;
    puts("display surface: 12 cases passed");
    return 0;
}
