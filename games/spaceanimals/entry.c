#include "ps5host.h"
#include "runtime.h"
#include "cheats.h"
#include "debug_menu.h"
#include <stdatomic.h>
#include <pthread.h>
#include "br_flight_timing.h"

/* The host polls the vehicle counters independently of the simulation. */
static _Atomic unsigned flight_entries, flight_returns, control_step = FlightControlsIdle;
#ifdef SAR_GAME_GPU
extern BrFlightTimer *barrel_task_timer(void);
#else
static BrFlightTimer *barrel_task_timer(void) {
    static _Thread_local BrFlightTimer timer;
    return &timer;
}
#endif

typedef struct {
    uint64_t running, longest, parked, gap;
    unsigned completed, measured, late;
} FlightStats;
static FlightStats stats;
static uint64_t previous_return;
static pthread_mutex_t stats_lock = PTHREAD_MUTEX_INITIALIZER;
extern uint64_t rt_window_dispatches(void);

// The frame presenter and simulation now consume one consistent snapshot.
unsigned barrel_flight_window(uint64_t frame) {
    const uint64_t calls = rt_window_dispatches();
#ifdef SAR_GAME_GPU
    extern void svc_handoff_window(uint64_t);
    svc_handoff_window(frame);
#endif
    pthread_mutex_lock(&stats_lock);
    FlightStats s = stats;
    stats = (FlightStats){0};
    if (!s.completed) previous_return = 0;
    pthread_mutex_unlock(&stats_lock);
    if (frame && s.completed) {
        host_log("sim","frame %llu, %llu worker calls, %u vehicle timings, mean %.3f ms, longest %.3f ms, parked %.2f ms, peak gap %.2f ms, over 25 ms %u, unmatched %u",
                 (unsigned long long)frame,(unsigned long long)calls,s.measured,
                 s.measured ? s.running / 1e6 / s.measured : 0.,s.longest / 1e6,
                 s.parked / 1e6,s.gap / 1e6,s.late,s.completed-s.measured);
    }
    return s.completed;
}

unsigned barrel_completed_ticks(void) {
    return atomic_load_explicit(&flight_returns, memory_order_relaxed);
}
static const char *const flight_steps[] = {
    [FlightControlsIdle] = "idle", [FlightCheckPlayer] = "identify player",
    [FlightSettings] = "game options", [FlightFindVehicle] = "resolve vehicle",
    [FlightBombs] = "bomb stock", [FlightLasers] = "equip laser",
    [FlightActions] = "vehicle actions"
};

void barrel_flight_step(unsigned step) {
    if (step == FlightTickEnter) {
        br_flight_begin(barrel_task_timer(), br_flight_now());
        atomic_fetch_add_explicit(&flight_entries, 1, memory_order_relaxed);
    } else if (step == FlightTickLeave) {
        uint64_t elapsed, parked;
        BrFlightTimer *timer = barrel_task_timer();
        const uint64_t now = br_flight_now();
        const int measured = br_flight_end(timer, now, &elapsed, &parked);
        atomic_fetch_add_explicit(&flight_returns, 1, memory_order_relaxed);
        pthread_mutex_lock(&stats_lock);
        if (measured) {
            stats.running += elapsed;
            stats.parked += parked;
            if (elapsed > stats.longest) stats.longest = elapsed;
            ++stats.measured;
        }
        if (now > previous_return) {
            if (previous_return) {
                const uint64_t gap = now - previous_return;
                if (gap > stats.gap) stats.gap = gap;
                if (gap > 25000000ull) ++stats.late;
            }
            previous_return = now;
        }
        ++stats.completed;
        pthread_mutex_unlock(&stats_lock);
    }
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
