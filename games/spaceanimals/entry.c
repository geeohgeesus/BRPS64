#include "ps5host.h"
#include "runtime.h"
#include "cheats.h"
#include "debug_menu.h"
#include <stdatomic.h>

/* The host polls the vehicle counters independently of the simulation. */
static _Atomic unsigned flight_entries, flight_returns, control_step = FlightControlsIdle;
static const char *const flight_steps[] = {
    [FlightControlsIdle] = "idle", [FlightCheckPlayer] = "identify player",
    [FlightSettings] = "game options", [FlightFindVehicle] = "resolve vehicle",
    [FlightBombs] = "bomb stock", [FlightLasers] = "equip laser",
    [FlightActions] = "vehicle actions"
};

void barrel_flight_step(unsigned step) {
    if (step == FlightTickEnter) atomic_fetch_add_explicit(&flight_entries, 1, memory_order_relaxed);
    else if (step == FlightTickLeave) atomic_fetch_add_explicit(&flight_returns, 1, memory_order_relaxed);
    else if (step <= FlightActions && flight_steps[step]) atomic_store_explicit(&control_step, step, memory_order_relaxed);
}

void barrel_flight_report(const char *reason) {
    const unsigned entered = atomic_load_explicit(&flight_entries, memory_order_relaxed);
    const unsigned returned = atomic_load_explicit(&flight_returns, memory_order_relaxed);
    const unsigned control = atomic_load_explicit(&control_step, memory_order_relaxed);
    host_log("flight", "%s. Vehicle callbacks entered=%u returned=%u, controls=%s",
             reason, entered, returned, flight_steps[control]);
}

static void poll_vehicle_updates(void) {
    static unsigned last, quiet_polls;
    const unsigned current = atomic_load_explicit(&flight_returns, memory_order_relaxed);
    if (!current && !atomic_load_explicit(&flight_entries, memory_order_relaxed)) return;
    if (current != last) {
        if (quiet_polls >= 80) barrel_flight_report("Vehicle updates resumed");
        last = current;
        quiet_polls = 0;
    } else if (quiet_polls < 320) {
        ++quiet_polls;
        if (quiet_polls == 80 || quiet_polls == 320) {
            rt_request_flight_sample();
            barrel_flight_report("No vehicle update completed");
            svc_report_address_waits();
        }
    }
}

/* The shell continues ticking if the campaign stops updating its vehicle. */
void barrel_poll_cheat_requests(void) {
    static uint32_t previous;
    uint32_t mask = barrel_cheat_mask();
    uint32_t changed = mask ^ previous;
    poll_vehicle_updates();
    if (!changed) return;
    previous = mask;
    barrel_flight_report("Menu selection changed");
    for (unsigned id = 0; id < BarrelCount; ++id) {
        uint32_t flag = 1u << id;
        if (changed & flag)
            host_log("game", "Menu switch %s %s", barrel_debug_labels[id], mask & flag ? "on" : "off");
    }
}

void barrel_cheat_applied(unsigned id, int value) {
    if (id == BarrelBombs && value > 1)
        host_log("game", "Debug menu bomb stock refilled to %d", value);
    else if (id < BarrelCount)
        host_log("game", "Debug menu %s: %d", barrel_debug_labels[id], value);
}

/* Passive imports for previously built guest images. */
void barrel_aim_parts(unsigned kind, int actors, int health_count, int target_count) {
    (void)kind; (void)actors; (void)health_count; (void)target_count;
}
void barrel_aim_damage(unsigned kind, unsigned part, int before, int after) {
    (void)kind; (void)part; (void)before; (void)after;
}
void barrel_aim_sample(unsigned candidates, unsigned eligible, unsigned visible, unsigned kind,
                       unsigned target, float x, float y, float z) {
    (void)candidates; (void)eligible; (void)visible; (void)kind;
    (void)target; (void)x; (void)y; (void)z;
}

/* Star Fox Switch 2 application id. The runtime itself stays game-agnostic. */
void sar_runtime_enter(void) {
    host_log("game", "BRPS64 mission debug menu ready");
    runtime_set_program_id(0x0400E88025B1A000ull);
    if (runtime_boot() != 0) {
        host_log_sync("game", "runtime self-test failed; shell stays up for the debug port");
    } else {
        host_log_sync("game", "runtime self-test passed");
    }
}
