// Adapter for the original mission pause screen in the supported 2.0.0 game.
#include "cpu.h"
#include <cstdint>
#include <cstring>
extern "C" uint64_t guest_host_delta;
#include "debug_menu.h"
extern "C" void original_button_setup(CPUState*) __asm__("__real__Z12f_710eb45b90P8CPUState");
namespace {
template<class T> T* addr(uint64_t p) { return reinterpret_cast<T*>(p + guest_host_delta); }
uint64_t pointer(uint64_t p) {
    uint64_t value;
    std::memcpy(&value, addr<void>(p), sizeof(value));
    return value;
}
bool enable_mission_button(uint64_t frame) {
    if (!frame) return false;
    const uint64_t vm = pointer(frame);
    if (!vm) return false;
    const uint64_t instance = pointer(vm + 0x18);
    if (!instance) return false;
    // The script's constant block begins with its typed component_name. Only
    // the two mission pause layouts use this listener name in the game assets.
    const uint64_t constants = pointer(instance + 0x30);
    if (!constants || *addr<uint8_t>(constants + 16) != 15) return false;
    const uint64_t name = pointer(constants);
    if (!name) return false;
    const char* actual = addr<const char>(name);
    for (char expected : "[Disabled on Shipping] - Debug Button Listener") {
        if (*actual++ != expected) return false;
    }
    // Fields in button_with_visuals_listener.vscript. The owning pause panel
    // still controls visibility and the game's normal input and release event.
    *addr<uint8_t>(instance + 1416/8) = 0;
    *addr<uint8_t>(instance + 3920/8) = 0;
    return true;
}
}
extern "C" void barrel_pause_button(CPUState*) __asm__("__wrap__Z12f_710eb45b90P8CPUState");
extern "C" void barrel_pause_button(CPUState* c) {
    if (enable_mission_button(c->x[0])) barrel_mission_menu_event(0);
    original_button_setup(c);
}

// The added rows are real instances of eclipse_ui_cycle_button_widget.
// Their ordinary input event moves a three-entry selector left or right from
// its middle value. The game handles focus, wrapping, sound and highlighting.
extern "C" void real_cycle_created(CPUState*) __asm__("__real__Z12f_710eba3400P8CPUState");
extern "C" void real_cycle_tick(CPUState*) __asm__("__real__Z12f_710eba36f0P8CPUState");
extern "C" void update_choice_text(CPUState*) __asm__("_Z12f_710eb8bd00P8CPUState");
extern "C" void real_set_field(CPUState*) __asm__("__real__Z12f_710f737810P8CPUState");

namespace {
struct Value { uint64_t data, extra; uint8_t type, flags, reserved[6]; };
static_assert(sizeof(Value) == 24);
constexpr uint64_t text_property = 0x7104000000ULL + 0x0c0d9d6f;
constexpr uint64_t after_choice_text_write = 0x7104000000ULL + 0x0ab8c160;
constexpr uint64_t text_field = 0x3000000;
constexpr unsigned mark_offset = 1792/8, choice_offset = 5088/8, focus_offset = 512/8;

int native_row(uint64_t instance) {
    if (!instance) return -1;
    float marker;
    std::memcpy(&marker, addr<void>(instance + mark_offset), sizeof marker);
    for (int i = BrRender; i < BrRowCount; ++i)
        if (marker == -9410.f - i) return i;
    return -1;
}
uint64_t widget_instance(uint64_t frame) {
    if (!frame) return 0;
    const uint64_t vm = pointer(frame);
    return vm ? pointer(vm + 0x18) : 0;
}
// Split-screen widgets can share a row number. An instance change forces a
// refresh. The game owns each widget's lifetime and its nested text component.
struct LastPaint { uint64_t instance; unsigned revision; };
LastPaint last[BrRowCount]{};

void sync_cycle(const CPUState& state, uint64_t frame, bool created) {
    const uint64_t instance = widget_instance(frame);
    int row = native_row(instance);
    if (row < 0) return;
    int32_t choice;
    std::memcpy(&choice, addr<void>(instance + choice_offset), sizeof choice);
    if (!created && (choice == 0 || choice == 2) && *addr<uint8_t>(instance + focus_offset))
        barrel_native_adjust(row, choice == 0 ? -1 : 1);
    const bool recenter = choice != 1;
    if (recenter) {
        const int32_t middle = 1;
        std::memcpy(addr<void>(instance + choice_offset), &middle, sizeof middle);
    }
    const unsigned revision = barrel_native_revision();
    auto& prev = last[row];
    if (!created && !recenter && __atomic_load_n(&prev.instance, __ATOMIC_RELAXED) == instance &&
        __atomic_load_n(&prev.revision, __ATOMIC_RELAXED) == revision) return;
    CPUState call = state;
    call.x[0] = frame;
    update_choice_text(&call);
    __atomic_store_n(&prev.instance, instance, __ATOMIC_RELAXED);
    __atomic_store_n(&prev.revision, revision, __ATOMIC_RELAXED);
}
}
extern "C" void br_cycle_created(CPUState*) __asm__("__wrap__Z12f_710eba3400P8CPUState");
extern "C" void br_cycle_created(CPUState* cpu) {
    const uint64_t frame = cpu->x[0];
    real_cycle_created(cpu);
    sync_cycle(*cpu, frame, true);
}
extern "C" void br_cycle_tick(CPUState*) __asm__("__wrap__Z12f_710eba36f0P8CPUState");
extern "C" void br_cycle_tick(CPUState* cpu) {
    const uint64_t frame = cpu->x[0];
    real_cycle_tick(cpu);
    sync_cycle(*cpu, frame, false);
}
extern "C" void br_set_field(CPUState*) __asm__("__wrap__Z12f_710f737810P8CPUState");
extern "C" void br_set_field(CPUState* cpu) {
    // The widget supplies a fully resolved text component to this setter.
    // Keep its regular field notification, native font and animation.
    if (cpu->x[30] != after_choice_text_write || cpu->x[2] != text_property ||
        cpu->x[3] != text_field || !cpu->x[0] || !cpu->x[4]) {
        real_set_field(cpu);
        return;
    }
    const int row = native_row(pointer(cpu->x[0] + 0x18));
    if (row < 0) { real_set_field(cpu); return; }
    auto* argument = addr<Value>(cpu->x[4]);
    const Value old = *argument;
    const char* title = barrel_native_caption(row);
    *argument = {reinterpret_cast<uintptr_t>(title) - guest_host_delta, 0, 15, 0, {}};
    real_set_field(cpu);
    *argument = old;
    barrel_native_painted(row);
}
