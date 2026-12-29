#include "hid_coop.h"
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

static _Alignas(8) unsigned char first[0x40000], second[0x40000], ram[1024];
static RecompFn hooks[10];
void host_log(const char *tag, const char *fmt, ...) { (void)tag; (void)fmt; }
void host_log_sync(const char *tag, const char *fmt, ...) { (void)tag; (void)fmt; }
int guest_range_committed(uint64_t address, uint64_t size) {
    return address && address < sizeof ram && size <= sizeof ram - address;
}
void *guest_ptr(uint64_t guest) { return ram + guest; }
uint64_t sar_guest_export(const char *name) {
    static unsigned n;
    if (strstr(name, "OpenSessionWithMatchmakeSupport")) return 9;
    assert(name && ++n < 9);
    return n;
}
void rt_register_functions(const uint64_t *addr, const RecompFn *fn, size_t n) {
    assert(n == 8 || (n == 1 && addr[0] == 9));
    for (unsigned i = 0; i < n; ++i) hooks[addr[i]] = fn[i];
}
static uint32_t word(const unsigned char *p) {
    uint32_t x;
    memcpy(&x, p, 4);
    return x;
}
static unsigned char *last(unsigned char *pad, unsigned ring) {
    unsigned char *r = pad + 0x28 + ring * 0x350;
    assert(word(r+8) == 17 && word(r+16) < 17 && word(r+24) > 0 && word(r+24) <= 16);
    return r + 32 + 48*word(r+16);
}
static uint32_t pair(unsigned min, unsigned max, int single) {
    CPUState ctx = {0};
    ram[16] = min; ram[17] = max; ram[20] = single;
    ctx.x[0] = 8; ctx.x[1] = 16;
    hooks[1](&ctx);
    return ctx.x[0];
}
static void check_inactive_option(void) {
    assert(hooks[9]);
    const uint32_t styles = hid_get_styles();
    static unsigned char before[sizeof first];
    memcpy(before, first, sizeof first);
    unsigned char saved[sizeof ram];
    memcpy(saved, ram, sizeof ram);
    assert(!memcmp(first, second, sizeof first));
    for (int i = 0; i < 8; ++i) {
        CPUState ctx = {0};
        ctx.x[0] = 8;
        ctx.x[1] = 16;
        hooks[9](&ctx);
        assert(ctx.x[0] == 0x3d1f && ctx.x[1] == 16);
        assert(hid_get_styles() == styles && !memcmp(saved, ram, sizeof ram));
        assert(!memcmp(before, first, sizeof first) && !memcmp(before, second, sizeof second));
    }
}
int main(void) {
    struct hid_pad p[2] = {
        {.buttons=0x4000, .lx=190, .ly=128, .rx=128, .ry=128, .gravity={0,1,0}},
        {.buttons=0x2000, .lx=128, .ly=0, .rx=255, .ry=128, .gravity={0,0,1}}
    };
    hid_install_controller_services();
    assert(hid_map_shared(first, sizeof first) == 0);
    unsigned char *a = first + 0x9a00, *b = a + 0x5000;
    assert(word(a) == 1 && !word(b));
    assert(pair(2,2,0) != 0);
    hid_set_controllers(p, 1);
    assert(word(last(a,0)+16) == 1 && word(last(b,0)+16) == 2);
    assert(word(last(b,0)+28) == 32767 && hid_switch_buttons() == 1);
    assert(hid_map_shared(second, sizeof second) == 0 && !memcmp(first, second, sizeof first));
    hid_set_controllers(p, 0);
    check_inactive_option();
    assert(!word(b) && !word(last(b,0)+40) && !word(last(b,0)+16));
    assert(!memcmp(first, second, sizeof first));
    hid_set_controllers(p, 1);
    assert(word(b) == 1);
    hid_set_styles(0x6000);
    assert(pair(2,2,0) == 0 && ram[8] == 2 && !word(ram+12));
    check_inactive_option();
    assert(word(a) == 0x2000 && word(b) == 0x4000 && !word(last(a,0)+40));
    assert(word(last(a,3)+40) == 5 && word(last(b,4)+40) == 17);
    assert(word(last(a,3)+16) & (1<<15));
    CPUState ctx = {0};
    ram[40] = 1; ram[41] = 1;
    ctx.x[0]=64; ctx.x[1]=30; ctx.x[2]=40;
    hooks[7](&ctx);
    assert(ctx.x[0] > 0 && ctx.x[0] <= 16 && word(ram+80) > 0 && word(ram+88) == 3);
    ram[41] = 1; ram[42] = 1;
    ctx.x[0]=64; ctx.x[1]=40; hooks[8](&ctx);
    float ax; memcpy(&ax,ram+80,4);
    assert(ax == -1.0f);
    p[0].gravity[1]=0; p[0].gravity[2]=1;
    p[1].gravity[1]=1; p[1].gravity[2]=0;
    for (int i=0;i<17;i++) hid_set_controllers(p,1);
    assert(word(last(a,3)+16) & (1<<15));
    hid_set_controllers(p,1);
    assert(word(last(a,3)+16) & (1<<12));
    assert(word(last(b,4)+16) & (1<<9));
    /* Same pose, motion noise and a controller with no sensor must all
     * preserve the last assignment. */
    p[1].gravity[1]=0; p[1].gravity[2]=1;
    for (int i=0;i<25;i++) hid_set_controllers(p,1);
    p[1].gravity[2]=3;
    for (int i=0;i<25;i++) hid_set_controllers(p,1);
    p[1].gravity[2]=0;
    for (int i=0;i<25;i++) hid_set_controllers(p,1);
    assert(word(last(a,3)+16) & (1<<12));
    p[1].gravity[1]=1;
    p[0].buttons |= 6;
    for (int i=0;i<35;i++) hid_set_controllers(p,1);
    assert(word(last(a,3)+16) & (1<<15));
    assert(!memcmp(first, second, sizeof first));
    hid_set_controllers(p,0);
    assert(!word(b) && !word(last(b,4)+40));
    ctx.x[0]=64; ctx.x[1]=16; ctx.x[2]=40;
    hooks[7](&ctx);
    assert(ctx.x[0] == 0);
    p[0].buttons &= ~6;
    hid_set_controllers(p,1);
    assert(word(a)==0x2000 && word(b)==0x4000);
    hid_unmap_shared(second);
    hid_set_styles(0x1000);
    assert(pair(1,1,1) == 0 && ram[8] == 1);
    assert(word(a) == 0x1000 && !word(b) && word(last(a,2)+40) == 21);
    hid_set_styles(7);
    assert(word(a) == 1 && word(b) == 1);
    assert(word(second+0x9a00)==0x2000);
    hid_unmap_shared(first);
    puts("BRPS64 controller and role tests passed");
    return 0;
}
