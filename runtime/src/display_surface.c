#define VK_NO_PROTOTYPES
#include "display_surface.h"
#include "render_extent.h"
#include <stdlib.h>

static int listed(VkResult r) {
    return r == VK_SUCCESS || r == VK_INCOMPLETE;
}

/* Use a plane already on this display first, then the first free plane that supports it. */
static VkResult display_plane(PFN_vkGetInstanceProcAddr get_proc, VkInstance instance, VkPhysicalDevice gpu,
                              VkDisplayKHR display, uint32_t *plane, uint32_t *stack) {
    PFN_vkGetPhysicalDeviceDisplayPlanePropertiesKHR properties =
        (PFN_vkGetPhysicalDeviceDisplayPlanePropertiesKHR)get_proc(instance, "vkGetPhysicalDeviceDisplayPlanePropertiesKHR");
    PFN_vkGetDisplayPlaneSupportedDisplaysKHR supported =
        (PFN_vkGetDisplayPlaneSupportedDisplaysKHR)get_proc(instance, "vkGetDisplayPlaneSupportedDisplaysKHR");
    if (!properties || !supported) return VK_ERROR_EXTENSION_NOT_PRESENT;
    uint32_t count = 0;
    VkResult r = properties(gpu, &count, NULL);
    if (r != VK_SUCCESS || !count) return r != VK_SUCCESS ? r : VK_ERROR_INCOMPATIBLE_DISPLAY_KHR;
    VkDisplayPlanePropertiesKHR *planes = calloc(count, sizeof(*planes));
    if (!planes) return VK_ERROR_OUT_OF_HOST_MEMORY;
    r = properties(gpu, &count, planes);
    if (listed(r)) {
        r = VK_ERROR_INCOMPATIBLE_DISPLAY_KHR;
        for (uint32_t i = 0; i < count; ++i) {
            if (planes[i].currentDisplay == display) {
                *plane = i;
                *stack = planes[i].currentStackIndex;
                r = VK_SUCCESS;
                break;
            }
            if (r == VK_SUCCESS || planes[i].currentDisplay) continue;
            uint32_t n = 0;
            if (supported(gpu, i, &n, NULL) != VK_SUCCESS || !n) continue;
            VkDisplayKHR *displays = calloc(n, sizeof(*displays));
            if (!displays) {
                r = VK_ERROR_OUT_OF_HOST_MEMORY;
                break;
            }
            if (listed(supported(gpu, i, &n, displays))) {
                for (uint32_t j = 0; j < n; ++j) {
                    if (displays[j] == display) {
                        *plane = i;
                        *stack = planes[i].currentStackIndex;
                        r = VK_SUCCESS;
                        break;
                    }
                }
            }
            free(displays);
        }
    }
    free(planes);
    return r;
}

static VkResult make_display_surface(PFN_vkGetInstanceProcAddr get_proc, VkInstance instance, VkPhysicalDevice gpu,
                                     VkExtent2D preferred, uint32_t refresh_mhz, VkSurfaceKHR *surface,
                                     VkExtent2D *extent, SarModesReady ready, int exact) {
    if (!get_proc || !instance || !gpu || !surface || !extent) return VK_ERROR_INITIALIZATION_FAILED;
    *surface = VK_NULL_HANDLE;
    *extent = (VkExtent2D){0, 0};
    PFN_vkGetPhysicalDeviceDisplayPropertiesKHR properties =
        (PFN_vkGetPhysicalDeviceDisplayPropertiesKHR)get_proc(instance, "vkGetPhysicalDeviceDisplayPropertiesKHR");
    PFN_vkGetDisplayModePropertiesKHR modes =
        (PFN_vkGetDisplayModePropertiesKHR)get_proc(instance, "vkGetDisplayModePropertiesKHR");
    PFN_vkCreateDisplayPlaneSurfaceKHR create =
        (PFN_vkCreateDisplayPlaneSurfaceKHR)get_proc(instance, "vkCreateDisplayPlaneSurfaceKHR");
    if (!properties || !modes || !create) return VK_ERROR_EXTENSION_NOT_PRESENT;

    VkDisplayPropertiesKHR display;
    uint32_t count = 1;
    VkResult r = properties(gpu, &count, &display);
    if (!listed(r) || !count) return !listed(r) ? r : VK_ERROR_INCOMPATIBLE_DISPLAY_KHR;
    count = 0;
    r = modes(gpu, display.display, &count, NULL);
    if (r != VK_SUCCESS || !count) return r != VK_SUCCESS ? r : VK_ERROR_INCOMPATIBLE_DISPLAY_KHR;
    VkDisplayModePropertiesKHR *available = calloc(count, sizeof(*available));
    if (!available) return VK_ERROR_OUT_OF_HOST_MEMORY;
    r = modes(gpu, display.display, &count, available);
    if (!listed(r) || !count) {
        free(available);
        return !listed(r) ? r : VK_ERROR_INCOMPATIBLE_DISPLAY_KHR;
    }
    if (!exact && !sar_output_size_supported(preferred.width, preferred.height))
        preferred = (VkExtent2D){1920, 1080};
    uint32_t pick = UINT32_MAX, best_rank = UINT32_MAX, best_diff = UINT32_MAX;
    for (uint32_t i = 0; i < count; ++i) {
        const VkDisplayModeParametersKHR m = available[i].parameters;
        if (!m.visibleRegion.width || !m.visibleRegion.height || !m.refreshRate) continue;
        const int supported = sar_output_size_supported(m.visibleRegion.width, m.visibleRegion.height);
        const int matches = preferred.width == m.visibleRegion.width && preferred.height == m.visibleRegion.height;
        const uint32_t diff = m.refreshRate > refresh_mhz ? m.refreshRate - refresh_mhz : refresh_mhz - m.refreshRate;
        if (exact && (!supported || !matches || diff)) continue;
        // If the display exposes only its native signal, use that for scanout.
        // The game's virtual display and render targets remain limited to 1080p.
        const uint32_t rank = matches ? 0 : !supported ? 3 : m.visibleRegion.height == 1080 ? 1 : 2;
        if (rank < best_rank || (rank == best_rank && diff < best_diff)) {
            pick = i;
            best_rank = rank;
            best_diff = diff;
        }
    }
    if (pick == UINT32_MAX) {
        free(available);
        return VK_ERROR_INCOMPATIBLE_DISPLAY_KHR;
    }
    VkDisplaySurfaceCreateInfoKHR info = {0};
    info.sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR;
    info.displayMode = available[pick].displayMode;
    info.imageExtent = available[pick].parameters.visibleRegion;
    info.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    info.globalAlpha = 1.0f;
    info.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
    r = display_plane(get_proc, instance, gpu, display.display, &info.planeIndex, &info.planeStackIndex);
    if (r != VK_SUCCESS) { free(available); return r; }
    VkSurfaceKHR created = VK_NULL_HANDLE;
    r = create(instance, &info, NULL, &created);
    if (r == VK_SUCCESS) {
        *surface = created;
        *extent = info.imageExtent;
        if (ready) ready(available, count, pick);
    }
    free(available);
    return r;
}

VkResult sar_display_surface_report(PFN_vkGetInstanceProcAddr get_proc, VkInstance instance, VkPhysicalDevice gpu,
                                    VkExtent2D preferred, uint32_t refresh_mhz, VkSurfaceKHR *surface,
                                    VkExtent2D *extent, SarModesReady ready) {
    return make_display_surface(get_proc, instance, gpu, preferred, refresh_mhz, surface, extent, ready, 0);
}

VkResult sar_display_surface_exact(PFN_vkGetInstanceProcAddr get_proc, VkInstance instance, VkPhysicalDevice gpu,
                                  VkExtent2D required, uint32_t refresh_mhz, VkSurfaceKHR *surface, VkExtent2D *extent) {
    return make_display_surface(get_proc, instance, gpu, required, refresh_mhz, surface, extent, NULL, 1);
}

VkResult sar_display_surface(PFN_vkGetInstanceProcAddr get_proc, VkInstance instance, VkPhysicalDevice gpu,
                             VkExtent2D preferred, uint32_t refresh_mhz, VkSurfaceKHR *surface, VkExtent2D *extent) {
    return sar_display_surface_report(get_proc, instance, gpu, preferred, refresh_mhz, surface, extent, NULL);
}
