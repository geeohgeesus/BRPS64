#ifndef BARREL_GAMEPLAY_CHEATS_H
#define BARREL_GAMEPLAY_CHEATS_H

#include <stdint.h>

enum BarrelCheat {
#define CHEAT(id, label, hint, slot) Barrel##id,
#include "cheats.def"
#undef CHEAT
    BarrelCount
};

enum BarrelFlightStep {
    FlightTickEnter, FlightTickLeave, FlightControlsIdle, FlightCheckPlayer, FlightSettings,
    FlightFindVehicle, FlightBombs, FlightLasers, FlightActions = 9
};

#ifdef __cplusplus
extern "C" {
#endif
void barrel_mission_menu_event(unsigned event);
void barrel_flight_step(unsigned step);
void barrel_flight_report(const char *reason);
uint32_t barrel_cheat_mask(void);
void barrel_cheat_applied(unsigned id, int value);
void barrel_aim_parts(unsigned kind, int actors, int health_count, int target_count);
void barrel_aim_damage(unsigned kind, unsigned part, int before, int after);
void barrel_aim_sample(unsigned candidates, unsigned eligible, unsigned visible, unsigned kind, unsigned target, float screen_x, float screen_y, float screen_z);
#ifdef __cplusplus
}
#endif
#endif
