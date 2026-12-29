#include "ps5host.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

extern int32_t sceUserServiceInitialize(const void *params);
extern int32_t sceUserServiceGetInitialUser(int32_t *user_id);
extern int32_t scePadInit(void);
extern int32_t scePadOpen(int32_t user_id, int32_t type, int32_t index, const void *param);
extern int32_t scePadReadState(int32_t handle, void *data);

/* Second player and motion. */
extern int32_t sceUserServiceGetLoginUserIdList(void *list);
extern int32_t scePadGetHandle(int32_t user_id, int32_t type, int32_t index);
extern int32_t scePadClose(int32_t handle);
extern int32_t scePadSetMotionSensorState(int32_t handle, int enable);

static int32_t g_handle = -1;
static atomic_uint g_buttons;
static atomic_int g_sample_valid;
int ps5_pad_sample_valid(void) {
    return atomic_load_explicit(&g_sample_valid, memory_order_relaxed);
}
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

/* One scePadReadState sample: 120 bytes. buttons, sticks, triggers, two pad
 * bytes, the orientation quaternion, acceleration and angular velocity (float,
 * acceleration in g), touch data from 0x34, connected at 0x4c. */
struct pad_head {
    uint32_t buttons;
    uint8_t axes[8];
    float orientation[4];
    float acceleration[3];
    float angular_velocity[3];
    uint8_t touch[0x18];
    int32_t connected;
    uint8_t rest[40];
};

_Static_assert(sizeof(struct pad_head) == 120, "pad sample is 120 bytes");
_Static_assert(offsetof(struct pad_head, acceleration) == 0x1c, "acceleration at 0x1c");
_Static_assert(offsetof(struct pad_head, connected) == 0x4c, "connected at 0x4c");

/* Latest raw acceleration per pad (0 = P1, 1 = P2), valid only while that pad
 * is connected, and the once-per-process "first stable gravity" log. */
static float g_gravity[2][3];
static int g_gravity_valid[2];
static unsigned g_gravity_stable[2];
static int g_gravity_logged[2];
#define GRAVITY_STABLE_READS 30u

static void gravity_store(int pad, const struct pad_head *data, int connected) {
    if (!connected) {
        g_gravity_valid[pad] = 0;
        g_gravity_stable[pad] = 0;
        return;
    }
    memcpy(g_gravity[pad], data->acceleration, sizeof g_gravity[pad]);
    g_gravity_valid[pad] = 1;
    if (g_gravity_logged[pad]) {
        return;
    }
    const float x = data->acceleration[0], y = data->acceleration[1], z = data->acceleration[2];
    const float square = x * x + y * y + z * z;
    if (square >= 0.8f * 0.8f && square <= 1.2f * 1.2f) {
        if (++g_gravity_stable[pad] >= GRAVITY_STABLE_READS) {
            g_gravity_logged[pad] = 1;
            host_log("pad", "pad %d first stable gravity %.3f %.3f %.3f g", pad, (double)x, (double)y,
                     (double)z);
        }
    } else {
        g_gravity_stable[pad] = 0;
    }
}

static void motion_enable(int pad, int32_t handle) {
    const int32_t result = scePadSetMotionSensorState(handle, 1);
    if (result < 0) {
        host_log("pad", "pad %d motion sensor enable failed 0x%x", pad, (unsigned)result);
    }
}

void ps5_pad_gravity(int player, float xyz[3]) {
    if (!xyz) {
        return;
    }
    if ((player == 0 || player == 1) && g_gravity_valid[player]) {
        memcpy(xyz, g_gravity[player], sizeof g_gravity[player]);
        return;
    }
    xyz[0] = xyz[1] = xyz[2] = 0.0f;
}

/* ---- second player -------------------------------------------------------
 * P2 is another logged-in local user, never P1's user. The signed-in user list
 * is read at most once a second. A P2 handle stays open while its user stays
 * signed in, so a controller that drops and comes back reuses it; the handle is
 * closed only when that user signs out, becomes P1's user, or a read fails. */
struct user_list {
    int32_t user_id[4];
};

static int32_t g_p1_user = -1;
static int32_t g_p2_user = -1;
static int32_t g_p2_handle = -1;
static int g_p2_connected;
static int g_p2_ever_connected;
static uint32_t g_p2_buttons;
static uint8_t g_p2_axes[6] = {128, 128, 128, 128, 0, 0};
static uint64_t g_p2_next_scan_us;
static int32_t g_p2_open_failed_user = -1;
static int32_t g_p2_read_failed_user = -1;

#define P2_SCAN_INTERVAL_US 1000000ull

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000ull + (uint64_t)t.tv_nsec / 1000u;
}

static void p2_set_connected(int connected) {
    if (connected == g_p2_connected) {
        return;
    }
    g_p2_connected = connected;
    if (connected) {
        host_log("pad", "P2 %s", g_p2_ever_connected ? "reconnected" : "connected");
        g_p2_ever_connected = 1;
    } else {
        host_log("pad", "P2 disconnected");
    }
    if (!connected) {
        gravity_store(1, NULL, 0);
    }
}

static void p2_release(void) {
    if (g_p2_handle >= 0) {
        scePadClose(g_p2_handle);
    }
    g_p2_handle = -1;
    g_p2_user = -1;
    p2_set_connected(0);
}

static void p2_scan(uint64_t now) {
    struct user_list list = {{-1, -1, -1, -1}};
    g_p2_next_scan_us = now + P2_SCAN_INTERVAL_US;
    if (sceUserServiceGetLoginUserIdList(&list) < 0) {
        return;
    }
    /* P1 keeps the user it opened with; if that user signed out, P1's pad may
     * now belong to whoever uses that controller, so treat the foreground user
     * as P1's too. */
    int32_t p1_now = -1;
    int p1_signed_in = g_p1_user < 0;
    for (int i = 0; i < 4; i++) {
        p1_signed_in |= g_p1_user >= 0 && list.user_id[i] == g_p1_user;
    }
    if (!p1_signed_in) {
        sceUserServiceGetInitialUser(&p1_now);
    }
    if (g_p2_handle >= 0) {
        int signed_in = 0;
        for (int i = 0; i < 4; i++) {
            signed_in |= list.user_id[i] >= 0 && list.user_id[i] == g_p2_user;
        }
        if (!signed_in || g_p2_user == g_p1_user || (p1_now >= 0 && g_p2_user == p1_now) ||
            g_p2_handle == g_handle) {
            p2_release();
        }
    }
    if (g_p2_handle >= 0) {
        return;
    }
    for (int i = 0; i < 4; i++) {
        const int32_t user = list.user_id[i];
        if (user < 0 || user == g_p1_user || user == p1_now) {
            continue;
        }
        int32_t handle = scePadOpen(user, 0, 0, NULL);
        if (handle < 0) {
            handle = scePadGetHandle(user, 0, 0);
        }
        if (handle < 0 || (g_handle >= 0 && handle == g_handle)) {
            if (g_p2_open_failed_user != user) {
                g_p2_open_failed_user = user;
                host_log("pad", "P2 open failed 0x%x (user slot %d)", (unsigned)handle, i);
            }
            continue;
        }
        g_p2_user = user;
        g_p2_handle = handle;
        g_p2_open_failed_user = -1;
        g_p2_read_failed_user = -1;
        motion_enable(1, handle);
        return;
    }
}

static void p2_update(void) {
    const uint64_t now = now_us();
    if (now >= g_p2_next_scan_us) {
        p2_scan(now);
    }
    if (g_p2_handle < 0) {
        return;
    }
    struct pad_head data;
    memset(&data, 0, sizeof data);
    const int32_t result = scePadReadState(g_p2_handle, &data);
    if (result != 0) {
        /* Rate-limit retries by dropping the handle until the next scan. */
        if (g_p2_read_failed_user != g_p2_user) {
            g_p2_read_failed_user = g_p2_user;
            host_log("pad", "P2 read failed 0x%x", (unsigned)result);
        }
        p2_release();
        return;
    }
    if (!data.connected) {
        p2_set_connected(0);
        return;
    }
    g_p2_buttons = data.buttons;
    memcpy(g_p2_axes, data.axes, sizeof g_p2_axes);
    gravity_store(1, &data, 1);
    p2_set_connected(1);
}

int ps5_pad_second(uint32_t *buttons, uint8_t *lx, uint8_t *ly, uint8_t *rx, uint8_t *ry, uint8_t *l2,
                   uint8_t *r2) {
    p2_update();
    const int connected = g_p2_connected;
    if (buttons) *buttons = connected ? g_p2_buttons : 0;
    if (lx) *lx = connected ? g_p2_axes[0] : 128;
    if (ly) *ly = connected ? g_p2_axes[1] : 128;
    if (rx) *rx = connected ? g_p2_axes[2] : 128;
    if (ry) *ry = connected ? g_p2_axes[3] : 128;
    if (l2) *l2 = connected ? g_p2_axes[4] : 0;
    if (r2) *r2 = connected ? g_p2_axes[5] : 0;
    return connected ? 1 : 0;
}

void ps5_pad_open(void) {
    int32_t uid = -1;
    int32_t handle;
    sceUserServiceInitialize(NULL);
    scePadInit();
    sceUserServiceGetInitialUser(&uid);
    handle = scePadOpen(uid, 0, 0, NULL);
    g_handle = handle;
    host_log_sync("pad", "user=%d handle=%d", (int)uid, (int)handle);
    g_p1_user = uid;
    if (handle >= 0) {
        motion_enable(0, handle);
    }
}

void ps5_pad_poll(void) {
    struct pad_head data;
    memset(&data, 0, sizeof data);
    if (g_handle < 0 || scePadReadState(g_handle, &data) != 0 || !(uint8_t)data.connected) {
        atomic_store_explicit(&g_sample_valid, 0, memory_order_relaxed);
        atomic_store_explicit(&g_buttons, 0, memory_order_relaxed);
        g_lx = g_ly = g_rx = g_ry = 128;
        g_l2 = g_r2 = 0;
        gravity_store(0, NULL, 0);
        return;
    }
    atomic_store_explicit(&g_sample_valid, 1, memory_order_relaxed);
    gravity_store(0, &data, 1);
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
