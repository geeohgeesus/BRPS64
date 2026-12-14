#include "ps5host.h"

#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

extern int32_t sceUserServiceInitialize(const void *params);
extern int32_t sceUserServiceGetInitialUser(int32_t *user_id);
extern int32_t scePadInit(void);
extern int32_t scePadOpen(int32_t user_id, int32_t type, int32_t index, const void *param);
extern int32_t scePadReadState(int32_t handle, void *data);

static int32_t g_handle = -1;
static atomic_uint g_buttons;
static uint8_t g_lx = 128, g_ly = 128, g_rx = 128, g_ry = 128, g_l2, g_r2;
static int g_logged;

uint32_t ps5_pad_buttons(void) {
    return atomic_load_explicit(&g_buttons, memory_order_relaxed);
}

void ps5_pad_sticks(uint8_t *lx, uint8_t *ly, uint8_t *rx, uint8_t *ry, uint8_t *l2, uint8_t *r2) {
    if (lx) *lx = g_lx;
    if (ly) *ly = g_ly;
    if (rx) *rx = g_rx;
    if (ry) *ry = g_ry;
    if (l2) *l2 = g_l2;
    if (r2) *r2 = g_r2;
}

struct pad_head {
    uint32_t buttons;
    uint8_t axes[8];
    uint8_t rest[108];
};

void ps5_pad_open(void) {
    int32_t uid = -1;
    int32_t handle;
    sceUserServiceInitialize(NULL);
    scePadInit();
    sceUserServiceGetInitialUser(&uid);
    handle = scePadOpen(uid, 0, 0, NULL);
    g_handle = handle;
    host_log_sync("pad", "user=%d handle=%d", (int)uid, (int)handle);
}

void ps5_pad_poll(void) {
    struct pad_head data;
    if (g_handle < 0) {
        return;
    }
    memset(&data, 0, sizeof data);
    if (scePadReadState(g_handle, &data) != 0) {
        return;
    }
    const uint32_t previous = atomic_exchange_explicit(&g_buttons, data.buttons, memory_order_relaxed);
    static unsigned startup_cross_edges;
    if (((previous ^ data.buttons) & 0x4000u) && startup_cross_edges < 48 && host_frame_count() < 10800) {
        ++startup_cross_edges;
        host_log("pad", "Startup Cross %s, frame %llu", (data.buttons & 0x4000u) ? "pressed" : "released",
                 (unsigned long long)host_frame_count());
    }
    if ((data.buttons & ~previous) & 0x100000u)
        host_log_sync("pad", "Touchpad click, frame %llu", (unsigned long long)host_frame_count());
    g_lx = data.axes[0];
    g_ly = data.axes[1];
    g_rx = data.axes[2];
    g_ry = data.axes[3];
    g_l2 = data.axes[4];
    g_r2 = data.axes[5];
    if (!g_logged) {
        g_logged = 1;
        host_log("pad", "first read buttons=0x%x", data.buttons);
    }
}
