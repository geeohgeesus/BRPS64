#ifndef SAR_DISPLAY_SURFACE_H
#define SAR_DISPLAY_SURFACE_H

#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*SarModesReady)(const VkDisplayModePropertiesKHR *, uint32_t count, uint32_t selected);
VkResult sar_display_surface_report(PFN_vkGetInstanceProcAddr get_proc, VkInstance instance, VkPhysicalDevice gpu,
                                    VkExtent2D preferred, uint32_t refresh_mhz, VkSurfaceKHR *surface,
                                    VkExtent2D *extent, SarModesReady ready);
VkResult sar_display_surface_exact(PFN_vkGetInstanceProcAddr get_proc, VkInstance instance, VkPhysicalDevice gpu,
                                  VkExtent2D required, uint32_t refresh_mhz, VkSurfaceKHR *surface, VkExtent2D *extent);
VkResult sar_display_surface(PFN_vkGetInstanceProcAddr get_proc, VkInstance instance, VkPhysicalDevice gpu,
                             VkExtent2D preferred, uint32_t refresh_mhz, VkSurfaceKHR *surface, VkExtent2D *extent);

#ifdef __cplusplus
}
#endif

#endif
