#include "../runtime/include/br_frame_clock.h"
#include "../runtime/graphics/sar_frame_overlap.h"
#include "../runtime/include/br_flight_timing.h"
#include "../runtime/graphics/sar_memory_budget.h"
#include "../runtime/graphics/sar_shader_plan.h"
#include <cassert>
#include <array>
#include <map>
#include "../runtime/graphics/sar_draw_state.h"

static void test_draw_work() {
    using namespace sar;
    const int ids[] = {2,3,4,9,12,13,14,15,29,30,31,32,3,3};
    const int runs[] = {3,1,4,2,1,1,1,1};
    int i = 0;
    assert(uniform_run(nullptr,0)==0);
    for (int n : runs) {
        assert(uniform_run(ids+i, 14-i)==n);
        i += n;
    }
    assert(i==14);
    struct Info { uint64_t buffer, offset, range; };
    UniformSets<Info,int> cache{};
    Info a[] = {{8,0x100,0x180},{9,0x200,0x100}};
    Info b[] = {a[0],{10,0x400,0x100}};
    assert(!cache.candidate(0,nullptr,nullptr));
    assert(!cache.candidate(13,nullptr,nullptr));
    auto *first = cache.candidate(2,ids,a);
    auto *other = cache.candidate(2,ids,b);
    assert(first && other && first!=other && !first->matches(1,2,ids,a));
    first->store(1,2,ids,a,55);
    other->store(1,2,ids,b,66);
    assert(first->matches(1,2,ids,a) && first->set==55);
    assert(other->matches(1,2,ids,b) && other->set==66);
    assert(!first->matches(2,2,ids,a) && !first->matches(1,1,ids,a));
    assert(!first->matches(1,2,ids+1,a));
    b[1] = a[1];
    b[1].buffer++;
    assert(cache.candidate(2,ids,b)==first && !first->matches(1,2,ids,b));
    b[1] = a[1];
    b[1].range++;
    assert(!first->matches(1,2,ids,b));
    b[1] = a[1];
    b[1].offset++;
    assert(!first->matches(1,2,ids,b));
    std::array<uint8_t,0x682> expected{}, actual;
    actual.fill(0xaf);
    expected.front()=expected.back()=0xaf;
    for (auto span : {std::array<int,2>{0x20,0x100},{0x120,0x40},{0x168,0x200},{0x568,0x100}})
        for (int j=0; j<span[1]; ++j) expected[1+span[0]+j]=uint8_t(j*29+span[0]+3);
    auto *p = expected.data()+1;
    texture_block(actual.data()+1, p+0x20, p+0x120, p+0x168, p+0x568);
    assert(actual==expected);
    unsigned checks=0;
    char bytes[] = "ABCDEFGH";
    const auto start = uintptr_t(bytes);
    auto valid = [&](uintptr_t addr, uint64_t n) {
        ++checks;
        return addr>=start && addr<=start+8 && n<=start+8-addr;
    };
    assert(copy_mapped(0,0,0,valid) && !checks);
    assert(copy_mapped(start+2,start,6,valid) && !std::strcmp(bytes,"ABABCDEF"));
    assert(copy_mapped(start,start+2,6,valid) && !std::strcmp(bytes,"ABCDEFEF"));
    assert(!copy_mapped(start-1,start,1,valid) && !copy_mapped(start,start+7,2,valid));
    assert(!copy_mapped(start,start,UINT64_MAX,valid) && !std::strcmp(bytes,"ABCDEFEF"));
}

static void test_frame_overlap() {
    using namespace sar;
    // No extra submission for menus, already smooth scenes or a single
    // long transition. Reproduce the recorded Macbeth workload at 47.7 fps.
    FrameOverlap split;
    uint64_t usec = 1000;
    auto window = [&](unsigned draws, unsigned dt) {
        for (int i=0; i<8; ++i) split.present(usec+=dt,draws,60);
    };
    split.present(usec,0,60);
    window(544,23000);
    assert(!split.due(544));
    window(2237,16667);
    assert(!split.due(2237));
    window(2237,20964);
    assert(!split.due(744) && split.due(745) && !split.due(2070));
    split.present(usec+=21000,2237,60);
    assert(split.due(745));
    split.accepted();
    assert(!split.due(744,1489) && split.due(745,1490));
    split.accepted();
    assert(!split.due(745,2235)); // At most two, in order.
    split.present(usec+=21000,2237,60);
    assert(split.due(745));
    split.accepted();
    assert(!split.due(745,2010)); // Natural intervening flush.
    split.present(usec+=510000,2237,60);
    assert(!split.due(2237));
    window(4096,20000);
    assert(!split.due(1023) && split.due(1024));
    split.present(usec+=33333,4096,30);
    assert(!split.due(4096));
    split.present(usec+=20000,2237,60);
    window(2237,20000);
    assert(split.due(745));
    window(1200,20000);
    assert(split.due(400));
    split.accepted();
    assert(!split.due(400,800));
    window(300,20000);
    assert(!split.due(800));

    // Exercise the real 1- and 2-set pattern, an almost full pool and a
    // slot reset. A handle must never be delivered twice.
    BankBatch<unsigned> bank;
    unsigned cursor=0, calls=0, limit=512, sets[2]{};
    bool handed[1024]{};
    auto allocate=[&](unsigned n,unsigned *out) {
        ++calls;
        if (cursor+n>limit) return false;
        for (unsigned i=0;i<n;++i) out[i]=++cursor;
        return true;
    };
    auto take=[&](unsigned n) {
        if (!bank.take(n,sets,allocate)) return false;
        for (unsigned i=0;i<n;++i) {
            assert(sets[i] && sets[i] <= cursor && !handed[sets[i]]);
            handed[sets[i]]=true;
        }
        return true;
    };
    for (int i=0;i<256;++i) assert(take(2));
    assert(cursor==512 && calls==16 && !bank.available);
    assert(!take(1));
    limit+=33;
    assert(take(1));
    for (unsigned i=0;i<16;++i) assert(take(2));
    assert(cursor==545 && !bank.available);
    assert(!take(2));
    limit+=32;
    assert(take(1) && bank.available==31);
    for (unsigned i=0;i<15;++i) assert(take(2));
    assert(!take(2) && bank.available==1);
    limit+=32;
    assert(take(2) && bank.available==30);
    const unsigned prev=cursor;
    bank.reset();
    assert(!bank.available);
    limit+=32;
    assert(take(2) && sets[0]>prev && sets[1]>prev);
    assert(!take(0) && !take(33));
}

int main(int argc,char **argv) {
    using namespace sar;
    uint64_t out[16*5+1]{};
    out[80] = 123;
    DisplayHistory history;
    assert(history.read(0,100,out,1)==0);
    history.push(1,10,100);
    history.push(2,110,200);
    assert(history.read(99,100,nullptr,0)==0);
    // Test 4 lost frame 1 here when the caller requested one display.
    assert(history.read(191,100,out,1)==1 && out[1]==1 && out[3]==100 && out[4]==200);
    assert(history.read(191,100,nullptr,0)==1);
    for (unsigned i=3;i<=35;++i) history.push(i,100*i-20,100*i);
    assert(history.read(3390,100,out,2)==2 && out[1]==32 && out[6]==33);
    assert(history.read(3500,100,out,20)==16 && out[1]==20 && out[76]==35 && out[80]==123);
    assert(history.read(3500,100,out,-5)==16);
    for (auto rate : {30,60,120}) {
        auto p=31250000ull/rate;
        assert(br_next_refresh(p-1,p)==p);
        assert(br_next_refresh(p,p)==2*p);
        assert(br_next_refresh(25*p+3,p)==26*p);
        assert(br_next_refresh(1ull<<47,p)>(1ull<<47));
    }
    test_draw_work();
    test_frame_overlap();
    BrFlightTimer task{};
    uint64_t run=0, suspended=0;
    br_flight_begin(&task,20);
    br_flight_begin(&task,26);
    br_flight_park(&task,30);
    br_flight_resume(&task,130);
    assert(br_flight_end(&task,134,&run,&suspended) && run==8 && suspended==100);
    br_flight_park(&task,140);
    br_flight_resume(&task,154);
    assert(br_flight_end(&task,170,&run,&suspended) && run==36 && suspended==114);
    assert(!br_flight_end(&task,180,&run,&suspended));
    for (int i=0; i<10; ++i) br_flight_begin(&task,200+i);
    for (int i=9; i>=0; --i) {
        assert(br_flight_end(&task,220,&run,&suspended)==(i<8));
        if (i<8) assert(run==uint64_t(20-i) && !suspended);
    }
    MaterialRecovery rate;
    uint64_t ra=0,rb=0,rc=0;
    rate.begin(false);
    assert(rate.take(2,ra) && !rate.take(2,rb) && !rb);
    rate.begin(false);
    assert(!rate.take(3,ra) && rate.take(3,rb));
    rate.begin(true);
    assert(rate.take(4,ra) && rate.take(4,rb) && !rate.take(4,rc));
    rate.begin(true);
    assert(!rate.take(5,ra) && rate.take(5,rc));
    assert(rate.take(8,ra));
    RecoveryFence fence;
    assert(!fence.needed(0,true,false));
    assert(!fence.needed(0,false,true));
    assert(fence.needed(0,true,true));
    for (unsigned i=1;i<8;++i) assert(!fence.needed(i,true,true));
    assert(fence.needed(8,true,true));
    assert(compiler_in_danger(4055*MiB,4104*MiB));
    assert(!compiler_in_danger(4380*MiB,4550*MiB));
    assert(!compiler_in_danger(0,0));
    assert(material_reserve(false)==80*MiB && material_reserve(true)==16*MiB);
    assert(material_delay(true)<material_delay(false));
    // Before the Sector Y burst the heap had 90 MiB free with the
    // compiler block parked. It later dropped to 35 MiB after release.
    assert(cold_target(true)>90*MiB);
    assert(cold_age(false,35*MiB,false,false)==4);
    assert(cold_age(false,35*MiB,false,true)>=30);
    assert(cold_age(false,360*MiB,true,false)==90);
    struct Block {
        bool mem = true;
        uint32_t type = 2;
        bool visible_reserve = false, tail_only = false;
        uint64_t utilise = 0;
        std::map<uint64_t,uint64_t> trous;
    };
    const uint64_t big=5504*1024, small=2752*1024, slab=8*MiB+256*1024;
    Block b;
    b.trous={{0,slab}};
    std::vector<Block> blocks(7,b);
    blocks[1].trous={{big,slab-big}};
    blocks[2].visible_reserve=true; blocks[2].tail_only=true;
    for(int i=3;i<7;++i) blocks[i].visible_reserve=true;
    auto best=best_texture_slot(blocks,2,small,256*1024,false,false);
    assert(best.block==1 && best.offset==big+128*1024 && best.bytes==slab-big);
    assert(best_texture_slot(blocks,2,big,256*1024,false,false).block==0);
    assert(best_texture_slot(blocks,2,big,256*1024,true,false).block==3);
    assert(best_texture_slot(blocks,2,512,256,true,true).block==2);
    assert(best_texture_slot(blocks,7,512,256,true,true).block==SIZE_MAX);
    assert(best_texture_slot(blocks,2,slab+1,256,true,false).block==SIZE_MAX);
    assert(!can_lend_texture_block(blocks[0]) && !can_lend_texture_block(blocks[2]));
    auto available=[&](){return std::count_if(blocks.begin(),blocks.end(),can_lend_texture_block<Block>)*slab;};
    assert(available()==33*MiB && !compiler_in_danger(4216*MiB,4251*MiB+available()));
    blocks[3].utilise = small;
    assert(compiler_in_danger(4216*MiB,4251*MiB+available()));
    blocks[4].mem=false;
    assert(available()==2*slab);
    blocks.resize(1);
    blocks[0].trous={{12,128},{512,160},{UINT64_MAX-4,98}};
    assert(best_texture_slot(blocks,2,119,32,false,false).offset==512);
    assert(best_texture_slot(blocks,2,108,32,false,false).offset==32);
    assert(best_texture_slot(blocks,2,130,1024,false,false).block==SIZE_MAX);
    assert(best_texture_slot(blocks,2,0,32,false,false).block==SIZE_MAX);
    using Binder = DrawBindings<unsigned,unsigned,unsigned,unsigned>;
    Binder bindings;
    unsigned sets[]={7,9,11};
    for (int command=0;command<2;++command) {
        bindings = {};
        assert(bindings.bind_pipeline(4) && !bindings.bind_pipeline(4) && bindings.bind_pipeline(5));
        assert(bindings.bind_sets(1,sets).count==3 && !bindings.bind_sets(1,sets).count);
        sets[1]++;
        auto delta = bindings.bind_sets(1,sets);
        assert(delta.first==1 && delta.count==1);
        sets[0]++; sets[2]++;
        assert(bindings.bind_sets(1,sets).count==3);
        assert(bindings.bind_sets(2,sets).count==3);
        assert(bindings.bind_vertex(3,1,0) && !bindings.bind_vertex(3,1,0));
        assert(bindings.bind_vertex(3,1,128) && bindings.bind_vertex(4,1,128));
        assert(bindings.bind_vertex(3,2,128) && bindings.bind_vertex(32,1,128));
        assert(bindings.bind_index(1,0,0) && !bindings.bind_index(1,0,0));
        assert(bindings.bind_index(1,0,1) && bindings.bind_index(1,128,1) && bindings.bind_index(2,128,1));
    }
    // Reconstruct the driver-visible sets for every changed subset.
    unsigned driver[3]{};
    for(unsigned n=0; n<4096; ++n) {
        if(n%120==0) bindings={};
        for (int k=0;k<3;++k) if(n & (1u<<k)) ++sets[k];
        auto span=bindings.bind_sets(1+(n/45)%2,sets);
        for(unsigned i=span.first;i<span.first+span.count;++i) driver[i]=sets[i];
        assert(std::equal(sets,sets+3,driver));
    }
    WindowHints wh;
    struct Pool { uint64_t base,size; };
    const std::array<Pool,2> buffers{{{0x2000,0x1000},{0x8000,0x1000}}};
    wh.remember(0x2100,1,0);
    assert(wh.lookup(0x2400,0xc00,1,buffers)==0);
    assert(wh.lookup(0x2400,0xc01,1,buffers)==SIZE_MAX);
    assert(wh.lookup(0x1fff,1,1,buffers)==SIZE_MAX);
    assert(wh.lookup(0x2100,1,2,buffers)==SIZE_MAX);
    assert(wh.lookup(0x2100,UINT64_MAX,1,buffers)==SIZE_MAX);
    assert(wh.lookup(0x8000,32,1,buffers)==SIZE_MAX);
    if (argc==3) {
        auto plan=shader_plan(argv[1],argv[2]);
        for(auto& hash: plan) std::puts(hash.c_str());
    }
}
