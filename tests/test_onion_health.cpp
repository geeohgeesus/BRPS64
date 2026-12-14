#include "../games/spaceanimals/gameplay_cheats.cpp"
#include <cassert>
#include <vector>

extern "C" { uint64_t guest_host_delta; }

namespace {
std::vector<unsigned char> memory(0x300000);
constexpr uint64_t start = main_base + 0x0c000000;
constexpr uint64_t frame_addr = start + 0x240000, vm_addr = frame_addr + 0x200;
constexpr uint64_t args_addr = frame_addr + 0x600, out_addr = frame_addr + 0x800;
uint32_t wanted;
bool is_local = true, variables[6]{};
int tick_count, signals, hit_count = 52, laser_equipped, writes;
constexpr uint64_t controller_addr=frame_addr+0x1000, owner_addr=frame_addr+0x1600;
constexpr uint64_t handle_addr=frame_addr+0x1700, vehicle_addr=frame_addr+0x1800;
uint32_t ammo;
int pickups[4]{}, original_ticks[4]{}, field_writes;
bool ignore_laser;
float speed = 1.0f;

Value& out(CPUState* c) { return *host<Value>(c->x[8]); }
Value* args(CPUState* c) { return host<Value>(c->x[1]); }
unsigned lookup_id(CPUState* c) {
    assert(c->x[0] == vm_addr && args(c)[0].type == string);
    for (const auto& s : settings)
        if (args(c)[0].data == main_base + s.name_offset) return s.id;
    return 6;
}
void tick(CPUState& c) {
    CPUState before = c;
    barrel_tick(&c);
    assert(!std::memcmp(&before, &c, sizeof(c)));
}
}
extern "C" void barrel_flight_step(unsigned) {}
extern "C" uint32_t barrel_cheat_mask() { return wanted; }
extern "C" void barrel_cheat_applied(unsigned id, int) { assert(id < BarrelCount); }
extern "C" void original_tick(CPUState*) { ++tick_count; }
extern "C" void original_lookup(CPUState* c) {
    auto i=lookup_id(c);
    out(c) = i < 6 ? Value{uint64_t(variables[i]),0,boolean} : Value{93,0,integer};
}
extern "C" void set_variable(CPUState* c) {
    auto i=lookup_id(c); assert(i<6 && args(c)[1].type == boolean);
    variables[i] = !!args(c)[1].data; ++writes;
}
extern "C" void player_is_local(CPUState* c) {
    assert(c->x[0] == frame_addr); out(c) = {uint64_t(is_local),0,boolean};
}
extern "C" void resolve_script_component(CPUState* c) {
    const auto& ref=*host<Value>(c->x[0]);
    assert(c->x[1]==owner_addr && c->x[2]==vm_addr && c->x[3]==0);
    c->x[0]=ref.type==18 && ref.data==handle_addr ? handle_addr : 0;
}
static VehicleField checked_field(CPUState* c) {
    assert(c->x[0]==vm_addr && host<Value>(c->x[1])->type==18 && host<Value>(c->x[1])->data==handle_addr);
    for (auto field : {bomb_stock,laser_level})
        if (c->x[3]==field.token) {
            assert(c->x[2]==main_base+field.name_offset);
            return field;
        }
    std::abort();
}
extern "C" void get_script_field(CPUState* c) {
    auto f=checked_field(c);
    assert(c->x[4]==0);
    uint32_t v=f.token==bomb_stock.token ? ammo : uint32_t(laser_equipped);
    out(c)={v,0,f.type};
}
extern "C" void set_script_field(CPUState* c) {
    auto f=checked_field(c);const auto v=*host<Value>(c->x[4]);
    assert(f.type==v.type);
    ++field_writes;
    if (f.token==laser_level.token) {if (!ignore_laser) laser_equipped=int(v.data);}
    else std::abort();
}
static void pickup(CPUState* c, unsigned vehicle) {
    assert(c->x[0]==frame_addr && args(c)[0].type==integer);
    ammo=std::min(9u,ammo+uint32_t(args(c)[0].data));
    ++pickups[vehicle];
}
extern "C" void collect_bombs(CPUState* c) {pickup(c,0);}
extern "C" void arwing_is_local(CPUState* c) {player_is_local(c);}
extern "C" void arwing_collect_bombs(CPUState* c) {pickup(c,1);}
extern "C" void original_arwing_tick(CPUState*) {++original_ticks[1];}
extern "C" void landmaster_is_local(CPUState* c) {player_is_local(c);}
extern "C" void landmaster_collect_bombs(CPUState* c) {pickup(c,2);}
extern "C" void original_landmaster_tick(CPUState*) {++original_ticks[2];}
extern "C" void bluemarine_is_local(CPUState* c) {player_is_local(c);}
extern "C" void bluemarine_collect_bombs(CPUState* c) {pickup(c,3);}
extern "C" void original_bluemarine_tick(CPUState*) {++original_ticks[3];}
extern "C" void set_player_speed(CPUState* c) {
    assert(c->x[0]==frame_addr && args(c)[0].type==real);
    uint32_t v=static_cast<uint32_t>(args(c)[0].data);
    std::memcpy(&speed, &v, sizeof(v));
    std::memcpy(host<void>(frame_addr+0x1000+0x44), &speed, sizeof(speed));
}
extern "C" void add_mission_hit(CPUState* c) {
    assert(c->x[0]==frame_addr);hit_count=std::min(999,hit_count+1);
}
extern "C" void subtract_mission_hit(CPUState* c) {
    assert(c->x[0]==frame_addr);hit_count=std::max(0,hit_count-1);
}
extern "C" void find_singleton(CPUState* c) {
    assert(c->x[0]==vm_addr && args(c)[1].data==0xea18f55d);out(c)={11,0,16};
}
extern "C" void as_component(CPUState* c) {
    assert(c->x[0]==frame_addr+0x400 && args(c)[0].data==11);out(c)={11,0,16};
}
extern "C" void queue_component_event(CPUState* c) {
    assert(c->x[0]==vm_addr && args(c)[0].data==main_base+0xc1dd1a7 && args(c)[1].data==11);
    ++signals;
}

int main() {
    guest_host_delta=reinterpret_cast<uintptr_t>(memory.data())-start;
    for (const auto& s:settings) std::memcpy(host<char>(main_base+s.name_offset),s.name,s.size);
    *host<uint64_t>(frame_addr)=vm_addr; *host<uint64_t>(vm_addr+0x38)=frame_addr+0x400;
    *host<uint64_t>(vm_addr+0x18)=controller_addr;
    *host<uint64_t>(controller_addr+8)=owner_addr;
    *host<uint8_t>(controller_addr+672/8)=1;
    *host<Value>(controller_addr+1280/8)={handle_addr,0,18};
    *host<uint64_t>(handle_addr)=vehicle_addr;
    std::memcpy(host<void>(frame_addr+0x1000+0x44), &speed, sizeof(speed));
    CPUState c{};c.x[0]=frame_addr;c.sp=start+0x2f0000;
    tick(c);assert(tick_count==1 && writes==0);
    variables[BarrelWingmen]=true; // A setting already enabled by the game must survive an off switch.
    wanted=bit(BarrelSingleLaser)-1;
    is_local=false;tick(c);assert(writes==0);
    is_local=true;tick(c);assert(writes==5 && signals==1 && ammo==9 && pickups[0]==1);
    for (bool v:variables) assert(v);
    tick(c);assert(writes==5 && signals==1);
    wanted=0;tick(c);assert(writes==10 && signals==2);
    for (unsigned i=0;i<6;++i) assert(variables[i]==(i==BarrelWingmen));

    variables[BarrelWingmen]=false;
    wanted=bit(BarrelWingmen);tick(c);assert(variables[BarrelWingmen]);
    wanted=0;tick(c);assert(!variables[BarrelWingmen]);
    variables[BarrelWingmen]=true;

    wanted=bit(BarrelAddHit)|bit(BarrelHyperLaser)|bit(BarrelFaster);
    tick(c);assert(hit_count==53 && laser_equipped==2 && speed==1.1f);
    tick(c);assert(hit_count==53);
    wanted|=bit(BarrelRemoveHit)|bit(BarrelTwinLaser)|bit(BarrelNormalSpeed);
    tick(c);assert(hit_count==52 && laser_equipped==1 && speed==1.0f);
    wanted^=bit(BarrelAddHit);tick(c);assert(hit_count==53);
    wanted|=bit(BarrelSingleLaser);tick(c);assert(laser_equipped==0);
    for (int i=0;i<29;++i) {wanted^=bit(BarrelSlower);tick(c);}
    assert(speed==0.0f);
    for (int i=0;i<29;++i) {wanted^=bit(BarrelFaster);tick(c);}
    assert(speed==2.0f);

    // A requested level survives a missing vehicle and a setter which silently declined it.
    wanted=0;tick(c);
    laser_equipped=0;
    *host<uint64_t>(handle_addr)=0;
    wanted=bit(BarrelHyperLaser);
    tick(c);assert(laser_equipped==0 && !(applied&bit(BarrelHyperLaser)));
    *host<uint64_t>(handle_addr)=vehicle_addr;
    ignore_laser=true;tick(c);assert(laser_equipped==0 && !(applied&bit(BarrelHyperLaser)));
    ignore_laser=false;tick(c);assert(laser_equipped==2);
    wanted=bit(BarrelTwinLaser);tick(c);assert(laser_equipped==1);

    // Exercise each registered campaign vehicle and verify its own pickup is used.
    // Offsets from the 2.0.0 vehicle_state definition, independent of the implementation.
    float& heat = *host<float>(vehicle_addr + 160);
    auto& cooldown = *host<uint8_t>(vehicle_addr + 211);
    auto& tutorial = *host<uint8_t>(vehicle_addr + 210);
    auto& shield = *host<uint8_t>(vehicle_addr + 212);
    tutorial = 1;
    shield = 1;
    GameFunction missions[]={arwing_tick,landmaster_tick,bluemarine_tick};
    for (unsigned i=0;i<3;++i) {
        wanted=0;missions[i](&c);
        ammo=0;heat=100.0f;cooldown=1;laser_equipped=0;
        wanted=bit(BarrelBombs)|bit(BarrelHyperLaser);
        is_local=false;missions[i](&c);assert(ammo==0 && heat!=0 && cooldown && !laser_equipped);
        is_local=true;missions[i](&c);
        assert(ammo==9 && pickups[i+1]==1 && heat==100.0f && cooldown==1 && laser_equipped==2);
        int settled=field_writes;
        missions[i](&c);assert(field_writes==settled && pickups[i+1]==1);
        // The cheat update leaves the vehicle heat and cooldown to normal gameplay.
        for (int k=0;k<120;++k) {heat=10.0f;missions[i](&c);assert(heat==10.0f && cooldown==1);}
        assert(tutorial == 1 && shield == 1 && field_writes == settled);
        ammo=0;
        for (int k=0;k<35;++k) missions[i](&c);
        assert(ammo==9 && pickups[i+1]==2 && original_ticks[i+1]>150);
        wanted=0;missions[i](&c);ammo=0;heat=10.0f;cooldown=1;
        for (int k=0;k<35;++k) missions[i](&c);
        assert(!ammo && heat && cooldown && pickups[i+1]==2);
    }

    // The switches remain set in the overlay when the campaign resumes.
    const uint32_t campaign = bit(BarrelHealth) | bit(BarrelBombs) | bit(BarrelLives) |
                              bit(BarrelWingmen);
    wanted = campaign | bit(BarrelHyperLaser);
    arwing_tick(&c);
    assert(applied == wanted && laser_equipped == 2 && ammo == 9);
    wanted |= bit(BarrelTwinLaser);
    is_local = false;
    arwing_tick(&c);
    assert(laser_equipped == 2 && !(applied & bit(BarrelTwinLaser)));
    is_local = true;
    arwing_tick(&c);
    assert(applied == wanted && laser_equipped == 1);
    const int after_switch = field_writes;
    for (int k = 0; k < 120; ++k) arwing_tick(&c);
    assert(laser_equipped == 1 && field_writes == after_switch);
    wanted = 0;
    arwing_tick(&c);

    c.x[0]=vm_addr;c.x[8]=out_addr;c.x[1]=args_addr;
    for (const auto& s:settings) {
        host<Value>(args_addr)[0]={main_base+s.name_offset,0,string};
        wanted=bit(s.id);barrel_lookup(&c);assert(out(&c).type==boolean && out(&c).data==1);
        wanted=0;barrel_lookup(&c);assert(out(&c).data==uint64_t(s.id==BarrelWingmen));
    }
    host<Value>(args_addr)[0]={start+0x100,0,string};wanted=~uint32_t(0);
    barrel_lookup(&c);assert(out(&c).type==integer && out(&c).data==93);
}
