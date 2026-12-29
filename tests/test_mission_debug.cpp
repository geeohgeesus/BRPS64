#include "../games/spaceanimals/pause_debug.cpp"
#include <array>
#include <cassert>
#include <cstdio>

extern "C" { uint64_t guest_host_delta; }
static std::array<uint8_t, 8192> memory{};
static unsigned button_calls, paint_calls, field_calls, adjustments, revision=1;
static int input_direction, effect;
static unsigned expected_row=BrWingmen;
static bool focused;
constexpr unsigned frame=32, vm=64, widget=256, constants=2400, name=2700, field_arg=3000;

static void ptr(unsigned at, uint64_t value) { std::memcpy(&memory[at], &value, 8); }
static void cycle_index(int n) { std::memcpy(&memory[widget+choice_offset], &n, sizeof n); }
extern "C" void original_button_setup(CPUState*) { ++button_calls; }
extern "C" void barrel_mission_menu_event(unsigned i) { assert(i == 0); }
extern "C" void real_cycle_created(CPUState*) { cycle_index(1); }
extern "C" void real_cycle_tick(CPUState*) {
    memory[widget+focus_offset]=focused;
    if (input_direction) cycle_index(1+input_direction);
}
extern "C" void barrel_native_adjust(unsigned row, int step) {
    assert(row == expected_row && (step == 1 || step == -1)); ++adjustments; effect^=1; ++revision;
}
extern "C" unsigned barrel_native_revision() { return revision; }
extern "C" const char* barrel_native_caption(unsigned row) {
    assert(row == expected_row); return effect ? "On" : "Off";
}
extern "C" void barrel_native_painted(unsigned row) { assert(row == expected_row); ++paint_calls; }
extern "C" void real_set_field(CPUState* cpu) {
    ++field_calls;
    auto arg = *addr<Value>(cpu->x[4]);
    if (arg.type==15) assert(!std::strcmp(addr<const char>(arg.data), effect ? "On" : "Off"));
}
extern "C" void update_choice_text(CPUState* cpu) {
    cpu->x[0]=vm; cpu->x[2]=text_property; cpu->x[3]=text_field;
    cpu->x[4]=field_arg; cpu->x[30]=after_choice_text_write;
    br_set_field(cpu);
}

int main() {
    guest_host_delta=reinterpret_cast<uintptr_t>(memory.data());
    ptr(frame,vm); ptr(vm+0x18,widget); ptr(widget+0x30,constants);ptr(constants,name);
    CPUState cpu{}; cpu.x[0]=frame;
    memory[constants+16]=15;
    memory[widget+1416/8]=memory[widget+3920/8]=1;
    std::strcpy(reinterpret_cast<char*>(&memory[name]), "A regular pause button");
    barrel_pause_button(&cpu);
    assert(memory[widget+1416/8] && memory[widget+3920/8]);
    std::strcpy(reinterpret_cast<char*>(&memory[name]), "[Disabled on Shipping] - Debug Button Listener");
    barrel_pause_button(&cpu);
    assert(!memory[widget+1416/8] && !memory[widget+3920/8] && button_calls==2);
    br_cycle_created(&cpu); assert(!paint_calls);
    float mark=-9410.f - BrWingmen;
    std::memcpy(&memory[widget+mark_offset], &mark, sizeof mark);
    br_cycle_created(&cpu); assert(paint_calls==1 && !adjustments && memory[field_arg+16]==0);
    input_direction=1; focused=true; br_cycle_tick(&cpu);
    assert(effect && adjustments==1 && paint_calls==2 && memory[widget+choice_offset]==1);
    input_direction=0; br_cycle_tick(&cpu); assert(adjustments==1 && paint_calls==2);
    input_direction=-1; br_cycle_tick(&cpu); assert(!effect && adjustments==2 && paint_calls==3);
    focused=false; input_direction=1; br_cycle_tick(&cpu); assert(!effect && adjustments==2);
    expected_row=BrLanguageRow;
    mark=-9410.f - BrLanguageRow;
    std::memcpy(&memory[widget+mark_offset], &mark, sizeof mark);
    br_cycle_created(&cpu); assert(adjustments==2);
    focused=true; input_direction=1; br_cycle_tick(&cpu);
    assert(effect && adjustments==3 && memory[widget+choice_offset]==1);
    input_direction=-1; br_cycle_tick(&cpu);
    assert(!effect && adjustments==4 && memory[widget+choice_offset]==1);
    mark=-9410.f; std::memcpy(&memory[widget+mark_offset], &mark, sizeof mark);
    focused=true; br_cycle_tick(&cpu); assert(adjustments==4);
    cpu.x[0]=vm;cpu.x[4]=field_arg;cpu.x[30]=0; br_set_field(&cpu);
    assert(field_calls==paint_calls+1);
    puts("Original pause listener, native focus, both cycle directions, hidden and stock widgets passed");
}
