// Optional desktop integrations have no device implementation in this target.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "dlss.h"
#include "fsr.h"
#include "menu_vk.h"

namespace hos::dlss {
char modele_demande() { return 0; }
double echelle_dlss() { return 1.; }
const char *description() { return "disabled"; }
const char *technique() { return ""; }
bool pret() { return false; }
void couper(const char *) {}
void menage(uint64_t) {}
bool fonction_prete(uint32_t, uint32_t, uint32_t, uint32_t) { return false; }
bool evaluer(VkCommandBuffer, const Evaluation&, uint64_t) { return false; }
void extensions_instance(std::vector<const char*>&, const std::vector<VkExtensionProperties>&) {}
void extensions_peripherique(VkInstance, VkPhysicalDevice, const VkPhysicalDeviceProperties&,
                             const std::vector<VkExtensionProperties>&, std::vector<const char*>&) {}
bool init(VkInstance, VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr) { return false; }
}
namespace hos::fsr {
bool prevu() { return false; }
void fp8_actif() {}
bool init(VkInstance, VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr) { return false; }
}
namespace hos::menu::vk {
void images_fenetre(VkFormat, const std::vector<VkImage>&) {}
void init(const Acces&) {}
void presenter(VkCommandBuffer, uint32_t, uint32_t, uint32_t) {}
}
