#ifndef BARREL_DEBUG_MENU_H
#define BARREL_DEBUG_MENU_H
#include <stdint.h>
#include "cheats.h"
#ifdef __cplusplus
extern "C" {
#endif

enum BarrelNativeRow { BrRender = 2, BrOutput, BrRefresh, BrTarget, BrWingmen, BrLanguageRow, BrRowCount };
typedef struct { uint32_t width, height, millihertz; } BarrelMode;
typedef struct { BarrelMode output; int render_height, target_fps; } BarrelDisplay;

void barrel_debug_init(void);
int barrel_shortcut_event(unsigned event);
int barrel_active_fps(void);
int barrel_render_height(void);
unsigned barrel_pending_output(BarrelMode *mode);
void barrel_output_finished(unsigned sequence, BarrelMode mode, int success);
void barrel_debug_set_modes(const BarrelMode *, unsigned, BarrelMode);
BarrelDisplay barrel_debug_preference(void);
void barrel_debug_measured_fps(int millifps);
void barrel_native_adjust(unsigned row, int direction);
const char *barrel_native_caption(unsigned row);
unsigned barrel_native_revision(void);
void barrel_native_painted(unsigned row);
void barrel_mission_menu_event(unsigned event);
extern const char *const barrel_debug_labels[BarrelCount];
#ifdef __cplusplus
}
#endif
#endif
