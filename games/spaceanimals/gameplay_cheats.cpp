// These are native script entry points in Barrel Roll's supported 2.0.0 lift.
// The game owns variable registration, entity selection, inventory, and scoring.
#include "cpu.h"
#include "cheats.h"
#include <algorithm>
#include <cstring>

extern "C" uint64_t guest_host_delta;
using GameFunction = void (*)(CPUState*);
extern "C" void original_lookup(CPUState*) __asm__("__real__Z12f_710f6b1430P8CPUState");
extern "C" void original_tick(CPUState*) __asm__("__real__Z12f_710da54080P8CPUState");
#define GAME_FUNCTION(local, symbol) extern "C" void local(CPUState*) __asm__("_Z12f_" #symbol "P8CPUState")
GAME_FUNCTION(set_variable, 710f6b1560);
GAME_FUNCTION(player_is_local, 710da53d50);
GAME_FUNCTION(collect_bombs, 710da56450);
GAME_FUNCTION(arwing_is_local, 710cfa0870);
GAME_FUNCTION(arwing_collect_bombs, 710cfa2a70);
GAME_FUNCTION(landmaster_is_local, 710dc393f0);
GAME_FUNCTION(landmaster_collect_bombs, 710dc3b940);
GAME_FUNCTION(bluemarine_is_local, 710d513bb0);
GAME_FUNCTION(bluemarine_collect_bombs, 710d516250);
GAME_FUNCTION(resolve_script_component, 710f700350);
GAME_FUNCTION(get_script_field, 710f7373c0);
GAME_FUNCTION(set_script_field, 710f737810);
GAME_FUNCTION(set_player_speed, 710e3ebd30);
GAME_FUNCTION(add_mission_hit, 710e3ea3a0);
GAME_FUNCTION(subtract_mission_hit, 710e3e9890);
GAME_FUNCTION(find_singleton, 710f72f6d0);
GAME_FUNCTION(as_component, 710f736960);
GAME_FUNCTION(queue_component_event, 710f72fbc0);
#undef GAME_FUNCTION

// The shot event and the local vehicle tick share the same vehicle_state component.
namespace {
constexpr uint64_t main_base = 0x7104000000ULL;
constexpr uint8_t integer = 1, boolean = 3, real = 4, string = 15;

struct Value {
    uint64_t data;
    uint64_t extra;
    uint8_t type;
    uint8_t optional;
    uint8_t reserved[6];
};
static_assert(sizeof(Value) == 24 && offsetof(Value, type) == 16);

struct Setting {
    BarrelCheat id;
    uint32_t name_offset;
    const char* name;
    size_t size;
};
template<size_t N>
constexpr Setting setting(BarrelCheat id, uint32_t offset, const char (&name)[N]) {
    return {id, offset, name, N};
}
constexpr Setting settings[] = {
    setting(BarrelHealth, 0x0c1bbc1f, "eclipse.god_mode"),
    setting(BarrelBombs, 0x0c0adb69, "eclipse.infinite_bombs"),
    setting(BarrelLives, 0x0c1ca551, "eclipse.infinite_lives"),
    setting(BarrelWingmen, 0x0c071f1f, "eclipse.wingmen_invulnerable"),
    setting(BarrelUnkillable, 0x0c1bbc30, "eclipse.unkillable_mode"),
    setting(BarrelDeathTouch, 0x0c1318ba, "eclipse.debug_death_touch"),
};

template<typename T> T* host(uint64_t address) {
    return reinterpret_cast<T*>(static_cast<uintptr_t>(address + guest_host_delta));
}

template<typename T> uint64_t guest(T* pointer) {
    return reinterpret_cast<uintptr_t>(pointer) - guest_host_delta;
}

constexpr uint32_t bit(unsigned i) { return 1u << i; }

bool same_name(const Setting& setting, uint64_t name) {
    return name == main_base + setting.name_offset &&
           !std::memcmp(host<const char>(name), setting.name, setting.size);
}

// Property names and typed field tokens from vehicle_state.vscript in the supported lift.
struct VehicleField {
    uint32_t name_offset;
    uint32_t token;
    uint8_t type;
};
constexpr VehicleField bomb_stock{0x0c026291, 0x202409, integer};
constexpr VehicleField laser_level{0x0c0ad807, 0x202c0b, integer};
// Byte-aligned mutables in the supported vehicle_state definition.
constexpr uint32_t bomb_capacity = 9; // vehicle_controller.k_bomb_count_max

struct Scratch {
    Value args[4];
    Value output;
    Value saved;
    Value vehicle;
};

// On the vehicle's own script thread, reserve a normal nested guest stack frame.
// The original tick receives exactly the registers and stack with which it was called.
class ScriptCall {
public:
    explicit ScriptCall(const CPUState& current) : cpu(current), frame(cpu.x[0]) {
        cpu.sp = (cpu.sp - sizeof(Scratch)) & ~uint64_t(15);
        scratch = host<Scratch>(cpu.sp);
        std::memset(scratch, 0, sizeof(*scratch));
        std::memcpy(&vm, host<const void>(frame), sizeof(vm));
    }
    Value run(GameFunction fn, uint64_t context) {
        scratch->output = {};
        cpu.x[0] = context;
        cpu.x[1] = guest(scratch->args);
        cpu.x[8] = guest(&scratch->output);
        fn(&cpu);
        return scratch->output;
    }
    bool select_vehicle_state() {
        uint64_t controller;
        std::memcpy(&controller, host<const void>(vm + 0x18), sizeof(controller));
        // Each vehicle acquires this typed component on its own initialization schedule.
        if (!controller) return false;
        std::memcpy(&scratch->vehicle, host<const void>(controller + 1280 / 8), sizeof(Value));
        if (scratch->vehicle.type != 18) return false;
        cpu.x[0] = guest(&scratch->vehicle);
        std::memcpy(&cpu.x[1], host<const void>(controller + 8), sizeof(uint64_t));
        cpu.x[2] = vm;
        cpu.x[3] = 0;
        resolve_script_component(&cpu);
        if (!cpu.x[0]) return false;
        uint64_t vehicle_instance;
        std::memcpy(&vehicle_instance, host<const void>(cpu.x[0]), sizeof(vehicle_instance));
        return vehicle_instance != 0;
    }
    bool field_value(VehicleField field, uint32_t& value) {
        scratch->output = {};
        cpu.x[0] = vm;
        cpu.x[1] = guest(&scratch->vehicle);
        cpu.x[2] = main_base + field.name_offset;
        cpu.x[3] = field.token;
        cpu.x[4] = 0;
        cpu.x[8] = guest(&scratch->output);
        get_script_field(&cpu);
        if (scratch->output.type != field.type) return false;
        value = static_cast<uint32_t>(scratch->output.data);
        return true;
    }
    bool set_field_checked(VehicleField field, uint32_t desired) {
        uint32_t current;
        if (!field_value(field, current)) return false;
        if (current == desired) return true;
        scratch->args[0] = {desired, 0, field.type};
        cpu.x[0] = vm;
        cpu.x[1] = guest(&scratch->vehicle);
        cpu.x[2] = main_base + field.name_offset;
        cpu.x[3] = field.token;
        cpu.x[4] = guest(&scratch->args[0]);
        set_script_field(&cpu);
        return field_value(field, current) && current == desired;
    }
    void notify_enemies() {
        constexpr uint64_t name = main_base + 0x0c0e7243;
        constexpr uint64_t event = main_base + 0x0c1dd1a7;
        constexpr uint32_t enemy_helper_type = 0xea18f55d;
        scratch->args[0] = {name, 0, string};
        scratch->args[1] = {enemy_helper_type, 0, integer};
        scratch->args[2] = {0, 0, 16, 1};
        scratch->saved = run(find_singleton, vm);
        if (!scratch->saved.data) return;
        uint64_t world;
        std::memcpy(&world, host<const void>(vm + 0x38), sizeof(world));
        if (!world) return;
        cpu.x[0] = world;
        cpu.x[1] = guest(&scratch->saved);
        cpu.x[2] = name;
        cpu.x[3] = enemy_helper_type;
        cpu.x[4] = main_base + 0x0c08ce6e; // Empty diagnostic prefix used by the game.
        cpu.x[8] = guest(&scratch->output);
        as_component(&cpu);
        scratch->args[0] = {event, 0, string};
        scratch->args[1] = scratch->output;
        scratch->args[2] = {0, 0, 20, 1};
        scratch->args[3] = {0, 0, boolean, 1};
        run(queue_component_event, vm);
    }

    CPUState cpu;
    Scratch* scratch;
    uint64_t frame, vm;
};

uint32_t applied;
uint32_t previous_game_values;

uint8_t processing;

bool read_setting(ScriptCall& call, const Setting& setting, bool& enabled) {
    const uint64_t name = main_base + setting.name_offset;
    if (!same_name(setting, name)) return false;
    call.scratch->args[0] = {name, 0, string};
    // The script requests a boolean using the same type ID as the native game.
    call.scratch->args[1] = {0x1d4b79fb, 0, integer};
    Value result = call.run(original_lookup, call.vm);
    enabled = result.data != 0;
    return result.type == boolean;
}

bool apply_setting(ScriptCall& call, const Setting& setting, bool enable) {
    bool current;
    if (!read_setting(call, setting, current)) return false;
    const uint32_t flag = bit(setting.id);
    if (enable) {
        if (current) previous_game_values |= flag;
        else previous_game_values &= ~flag;
    }
    const bool desired = enable || (previous_game_values & flag);
    if (desired != current) {
        call.scratch->args[1] = {uint64_t(desired), 0, boolean};
        call.run(set_variable, call.vm);
        bool actual;
        if (!read_setting(call, setting, actual) || actual != desired) {
            call.scratch->args[1] = {uint64_t(current), 0, boolean};
            call.run(set_variable, call.vm);
            return false;
        }
        if (setting.id == BarrelDeathTouch) call.notify_enemies();
    }
    barrel_cheat_applied(setting.id, desired);
    return true;
}

bool refill_bombs(ScriptCall& call, GameFunction pickup) {
    uint32_t count;
    if (!call.field_value(bomb_stock, count)) return false;
    if (count >= bomb_capacity) return true;
    call.scratch->args[0] = {bomb_capacity - count, 0, integer};
    call.run(pickup, call.frame);
    if (!call.field_value(bomb_stock, count) || count != bomb_capacity) return false;
    barrel_cheat_applied(BarrelBombs, int(count));
    return true;
}

bool run_action(ScriptCall& call, unsigned id) {
    int value = 0;
    if (id >= BarrelSlower && id <= BarrelNormalSpeed) {
        int speed_tenths = 10;
        if (id != BarrelNormalSpeed) {
            // vehicle_controller.vscript declares debug_movement_multiplier at bit 544.
            // Read the currently selected local vehicle when applying a relative change.
            uint64_t controller;
            std::memcpy(&controller, host<const void>(call.vm + 0x18), sizeof(controller));
            if (!controller) return false;
            float current;
            std::memcpy(&current, host<const void>(controller + 544 / 8), sizeof(current));
            if (!std::isfinite(current)) return false;
            speed_tenths = int(std::clamp(current, 0.0f, 2.0f) * 10.0f + .5f);
            speed_tenths = std::clamp(speed_tenths + (id == BarrelFaster ? 1 : -1), 0, 20);
        }
        float speed = speed_tenths / 10.0f;
        uint32_t bits;
        std::memcpy(&bits, &speed, sizeof(bits));
        call.scratch->args[0] = {bits, 0, real};
        call.run(set_player_speed, call.frame);
        value = speed_tenths;
    } else if (id == BarrelAddHit || id == BarrelRemoveHit) {
        call.run(id == BarrelAddHit ? add_mission_hit : subtract_mission_hit, call.frame);
        value = id == BarrelAddHit ? 1 : -1;
    }
    barrel_cheat_applied(id, value);
    return true;
}

constexpr uint32_t lasers = bit(BarrelSingleLaser) | bit(BarrelTwinLaser) | bit(BarrelHyperLaser);
unsigned bomb_check_delay;

uint32_t apply_to_local_vehicle(ScriptCall& call, uint32_t requested, uint32_t changed,
                                bool check_bombs, GameFunction pickup) {
    uint32_t finished = 0;
    barrel_flight_step(FlightSettings);
    for (const auto& setting : settings) {
        const uint32_t flag = bit(setting.id);
        if ((changed & flag) && apply_setting(call, setting, requested & flag)) finished |= flag;
    }
    barrel_flight_step(FlightFindVehicle);
    if ((check_bombs || (changed & lasers)) && call.select_vehicle_state()) {
        if (check_bombs) {
            barrel_flight_step(FlightBombs);
            if (refill_bombs(call, pickup)) bomb_check_delay = 30;
        }
        if (changed & lasers) {
            barrel_flight_step(FlightLasers);
            // A newly selected level wins when the player also clears an old selection.
            uint32_t choices = requested & changed & lasers;
            if (!choices) choices = changed & lasers;
            const auto choice = (choices & bit(BarrelHyperLaser)) ? BarrelHyperLaser
                              : (choices & bit(BarrelTwinLaser)) ? BarrelTwinLaser : BarrelSingleLaser;
            uint32_t level = choice - BarrelSingleLaser;
            if (call.set_field_checked(laser_level, level)) {
                barrel_cheat_applied(choice, int(level));
                finished |= changed & lasers;
            }
        }
    }
    barrel_flight_step(FlightActions);
    for (unsigned id = BarrelSlower; id <= BarrelRemoveHit; ++id) {
        if ((changed & bit(id)) && run_action(call, id)) finished |= bit(id);
    }
    return finished;
}

void apply_pending(const CPUState& cpu, uint32_t requested, GameFunction is_local, GameFunction pickup) {
    if (!cpu.x[0] || !cpu.sp || __atomic_test_and_set(&processing, __ATOMIC_ACQUIRE)) return;
    const uint32_t old = __atomic_load_n(&applied, __ATOMIC_RELAXED);
    const uint32_t changed = requested ^ old;
    const bool bombs = (requested & bit(BarrelBombs)) != 0;
    const bool check_bombs = bombs && (bomb_check_delay == 0 || (changed & bit(BarrelBombs)));
    if (!bombs) bomb_check_delay = 0;
    else if (bomb_check_delay) --bomb_check_delay;
    if (changed || check_bombs) {
        barrel_flight_step(FlightCheckPlayer);
        ScriptCall call(cpu);
        if (call.vm) {
            const auto local = call.run(is_local, call.frame);
            if (local.type == boolean && local.data) {
                uint32_t finished = apply_to_local_vehicle(call, requested, changed, check_bombs, pickup);
                __atomic_store_n(&applied, old ^ finished, __ATOMIC_RELEASE);
            }
        }
    }
    barrel_flight_step(FlightControlsIdle);
    __atomic_clear(&processing, __ATOMIC_RELEASE);
}
} // namespace

// The script lookup also covers transitions before the first local vehicle tick.
extern "C" void barrel_lookup(CPUState*) __asm__("__wrap__Z12f_710f6b1430P8CPUState");
extern "C" void barrel_lookup(CPUState* ctx) {
    uint64_t result = ctx->x[8];
    Value name{};
    if (ctx->x[1] && result) std::memcpy(&name, host<const void>(ctx->x[1]), sizeof(name));
    original_lookup(ctx);
    if (name.type != string || !result) return;
    for (const auto& setting : settings) {
        if (same_name(setting, name.data)) {
            auto* out = host<unsigned char>(result);
            if (out[offsetof(Value, type)] == boolean && (barrel_cheat_mask() & bit(setting.id)))
                out[0] = 1;
            return;
        }
    }
}

// Each concrete controller has its own registered script event in this title build.
static void vehicle_tick(CPUState* ctx, GameFunction is_local, GameFunction pickup, GameFunction original) {
    barrel_flight_step(FlightTickEnter);
    const auto requested = barrel_cheat_mask();
    if (requested != __atomic_load_n(&applied, __ATOMIC_ACQUIRE) ||
        (requested & bit(BarrelBombs)))
        apply_pending(*ctx, requested, is_local, pickup);
    original(ctx);
    barrel_flight_step(FlightTickLeave);
}

extern "C" void barrel_tick(CPUState*) __asm__("__wrap__Z12f_710da54080P8CPUState");
extern "C" void barrel_tick(CPUState* ctx) {
    vehicle_tick(ctx, player_is_local, collect_bombs, original_tick);
}

extern "C" void original_arwing_tick(CPUState*) __asm__("__real__Z12f_710cfa0ba0P8CPUState");
extern "C" void arwing_tick(CPUState*) __asm__("__wrap__Z12f_710cfa0ba0P8CPUState");
extern "C" void arwing_tick(CPUState* ctx) {
    vehicle_tick(ctx, arwing_is_local, arwing_collect_bombs, original_arwing_tick);
}

extern "C" void original_landmaster_tick(CPUState*) __asm__("__real__Z12f_710dc33cd0P8CPUState");
extern "C" void landmaster_tick(CPUState*) __asm__("__wrap__Z12f_710dc33cd0P8CPUState");
extern "C" void landmaster_tick(CPUState* ctx) {
    vehicle_tick(ctx, landmaster_is_local, landmaster_collect_bombs, original_landmaster_tick);
}

extern "C" void original_bluemarine_tick(CPUState*) __asm__("__real__Z12f_710d514350P8CPUState");
extern "C" void bluemarine_tick(CPUState*) __asm__("__wrap__Z12f_710d514350P8CPUState");
extern "C" void bluemarine_tick(CPUState* ctx) {
    vehicle_tick(ctx, bluemarine_is_local, bluemarine_collect_bombs, original_bluemarine_tick);
}
