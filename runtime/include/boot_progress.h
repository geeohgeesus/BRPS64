#ifndef SAR_BOOT_PROGRESS_H
#define SAR_BOOT_PROGRESS_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum SarBootPhase {
    SAR_BOOT_START,
    SAR_BOOT_CODE,
    SAR_BOOT_LINK,
    SAR_BOOT_FILES,
    SAR_BOOT_MODULES,
    SAR_BOOT_BIND,
    SAR_BOOT_ENGINE,
    SAR_BOOT_ASSETS,
    SAR_BOOT_ERROR,
    SAR_BOOT_SETUP
};
#ifdef SAR_GAME_GPU
void sar_boot_progress(enum SarBootPhase phase, uint64_t done, uint64_t total);
void sar_boot_asset_read(uint32_t bytes);
void sar_boot_title_event(const char *message);
void sar_boot_tick(void);
int sar_boot_in_use(void);
#else
static inline void sar_boot_progress(enum SarBootPhase phase, uint64_t done, uint64_t total) {
    (void)phase;
    (void)done;
    (void)total;
}
static inline void sar_boot_asset_read(uint32_t bytes) { (void)bytes; }
static inline void sar_boot_title_event(const char *message) { (void)message; }
static inline void sar_boot_tick(void) {}
static inline int sar_boot_in_use(void) { return 0; }
#endif
#ifdef __cplusplus
}
#endif
#endif
