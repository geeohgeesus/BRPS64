/* Local controller bridge. Sensor records follow the SDK layouts documented
 * in SpaceAnimalsRecomp's svc_hid.cpp and hle_kbm.cpp (see NOTICE.md). */
#include "hid_coop.h"
#include "ps5host.h"

#include <pthread.h>
#include <string.h>

enum { STANDARD, SPLIT, PAIR };
enum { HISTORY = 16, TILT_FRAMES = 18 };
enum { A = 1, B = 2, X = 4, Y = 8, L = 64, R = 128, ZL = 256, ZR = 512,
       PLUS = 1024, MINUS = 2048, LEFT = 4096, UP = 8192, RIGHT = 16384, DOWN = 32768,
       LEFT_SL = 1 << 24, LEFT_SR = 1 << 25, RIGHT_SL = 1 << 26, RIGHT_SR = 1 << 27 };

struct optical {
    uint64_t tick, number;
    int32_t dx, dy;
    uint32_t attributes, reserved;
};
struct motion {
    uint64_t interval, number;
    float accel[3], gyro[3], angle[3], direction[9];
    uint32_t attributes, reserved;
};
_Static_assert(sizeof(struct optical) == 32, "optical record");
_Static_assert(sizeof(struct motion) == 96, "motion record");

/* Host polling and the guest's input worker run on different threads.
 * Only acquire the shared-memory lock inside this lock, never in reverse. */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    struct hid_pad pads[2];
    uint32_t styles, hold;
    int second, mode, paired, pilot, chord, pending, stable, last_tilt;
    int history;
    uint64_t counter, motion_number;
    struct optical mouse[HISTORY];
} state = {.styles = HID_FULL, .hold = 1, .last_tilt = -1};

static struct hid_sample standard(const struct hid_pad *pad) {
    struct hid_sample s = {.style = HID_FULL, .buttons = hid_from_ps5(pad->buttons, pad->l2, pad->r2)};
    s.axes[0] = ((int)pad->lx - 128) * 256;
    s.axes[1] = (128 - (int)pad->ly) * 256;
    s.axes[2] = ((int)pad->rx - 128) * 256;
    s.axes[3] = (128 - (int)pad->ry) * 256;
    for (int i = 1; i <= 3; i += 2) if (s.axes[i] > 32767) s.axes[i] = 32767;
    return s;
}

/* The pad's Y axis points out of its face. Ignore shaking, sideways
 * positions and the entire band between "flat" and "upright". */
static int pose(const float g[3]) {
    float y = g[1]*g[1], z = g[2]*g[2], mag = g[0]*g[0] + y + z;
    if (!(mag >= 0.55f && mag <= 1.55f)) return -1;
    if (y > 0.74f*mag) return 0;
    if (z > 0.74f*mag) return 1;
    return -1;
}

static void swap_to(int pilot, const char *source) {
    if (state.pilot == pilot) return;
    state.pilot = pilot;
    state.history = 0;
    host_log("coop", "%s: pilot P%d, gunner P%d", source, pilot+1, 2-pilot);
}

static void roles(void) {
    int a = pose(state.pads[0].gravity), b = pose(state.pads[1].gravity);
    int desired = a >= 0 && b >= 0 && a != b ? a : -1;
    int chord = (state.pads[0].buttons & 6u) == 6u || (state.pads[1].buttons & 6u) == 6u;
    if (chord && !state.chord) {
        swap_to(1-state.pilot, "L3+R3");
        state.last_tilt = desired;
        state.stable = 0;
    }
    state.chord = chord;
    if (desired != state.pending) {
        state.pending = desired;
        state.stable = 0;
    }
    /* Require a deliberate new pose before overriding a manual swap. */
    if (state.stable < TILT_FRAMES && ++state.stable == TILT_FRAMES) {
        if (desired >= 0 && desired != state.last_tilt) swap_to(desired, "tilt");
        state.last_tilt = desired;
    }
}

static int delta(int raw) {
    int v = raw - 128, distance = (v < 0 ? -v : v) - 19;
    if (distance <= 0) return 0;
    int speed = 1 + distance * distance / 420;
    return v < 0 ? -speed : speed;
}

static void sample_mouse(const struct hid_pad *gunner) {
    if (state.history < HISTORY) ++state.history;
    memmove(state.mouse + 1, state.mouse, (state.history - 1) * sizeof *state.mouse);
    struct optical *e = state.mouse;
    e->tick = e->number = ++state.counter;
    e->attributes = 3; /* present, in contact */
    e->dx = delta(gunner->rx);
    e->dy = delta(gunner->ry);
    if (!e->dx && !e->dy) {
        e->dx = delta(gunner->lx);
        e->dy = delta(gunner->ly);
    }
}

/* Keep the two virtual halves in their respective roles and exchange the
 * physical inputs. This also works when the host has no motion sensors. */
static void map_roles(struct hid_sample out[2]) {
    struct hid_sample pilot = out[state.pilot], gunner = out[1-state.pilot];
    uint64_t p = pilot.buttons, g = gunner.buttons;
    uint64_t flight = p & (LEFT | RIGHT | UP | DOWN | PLUS | MINUS | ZL | L);
    if (p & A) flight |= DOWN;
    if (p & B) flight |= LEFT;
    if (p & X) flight |= RIGHT;
    if (p & Y) flight |= UP;
    if (p & (L | ZL)) flight |= LEFT_SL;
    if (p & (R | ZR)) flight |= LEFT_SR;
    uint64_t aim = g & (A | B | X | Y | R | ZR | PLUS);
    if (g & A) aim |= ZR;
    if (g & (B | ZL)) aim |= R;
    if (g & L) aim |= RIGHT_SL;
    if (g & R) aim |= RIGHT_SR;

    /* The left half is held sideways. The right half rests on a surface. */
    int32_t x = pilot.axes[0], y = pilot.axes[1];
    out[0] = (struct hid_sample){.buttons = flight, .axes = {y, x == -32768 ? 32767 : -x, 0, 0}};
    if (state.mode == PAIR) {
        out[0].style = HID_DUAL_MOUSE;
        out[0].buttons |= aim;
        out[1] = (struct hid_sample){0};
    } else {
        out[0].style = (state.styles & HID_LEFT_MOUSE) ? HID_LEFT_MOUSE : HID_LEFT;
        out[1] = (struct hid_sample){.style = (state.styles & HID_RIGHT_MOUSE) ? HID_RIGHT_MOUSE : HID_RIGHT,
                                    .buttons = aim};
    }
}

static int select_mode(void) {
    if (!state.second) return STANDARD;
    uint32_t styles = state.styles;
    int split = (styles & HID_LEFT_MOUSE) && (styles & HID_RIGHT_MOUSE);
    if (split && (state.paired == 2 || !(styles & (HID_FULL | HID_DUAL | HID_DUAL_MOUSE))))
        return SPLIT;
    if ((styles & HID_DUAL_MOUSE) && (state.paired == 1 || !(styles & (HID_FULL | HID_DUAL))))
        return PAIR;
    if (state.paired == 2 && (styles & HID_LEFT) && (styles & HID_RIGHT)) return SPLIT;
    return STANDARD;
}

static void publish(int tick) {
    int mode = select_mode();
    if (state.mode != mode) {
        state.mode = mode;
        state.history = state.chord = state.stable = state.pilot = 0;
        state.last_tilt = state.pending = -1;
        host_log_sync("coop", "layout=%s styles=0x%x P2=%d",
                      mode == SPLIT ? "split" : mode == PAIR ? "pair" : "standard", state.styles, state.second);
    }
    struct hid_sample out[2] = {standard(&state.pads[0]), {0}};
    uint64_t primary = out[0].buttons;
    if (state.second) out[1] = standard(&state.pads[1]);
    if (mode != STANDARD) {
        if (tick) roles();
        map_roles(out);
        if (tick || !state.history) sample_mouse(&state.pads[1-state.pilot]);
    }
    hid_publish(out, primary, state.hold);
}

void hid_set_controllers(const struct hid_pad pads[2], int second) {
    pthread_mutex_lock(&lock);
    memcpy(state.pads, pads, sizeof state.pads);
    state.second = !!second;
    publish(1);
    pthread_mutex_unlock(&lock);
}

void hid_set_ps5(uint32_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry, uint8_t l2, uint8_t r2) {
    struct hid_pad pads[2] = {{buttons, lx, ly, rx, ry, l2, r2, {0}}, {0}};
    hid_set_controllers(pads, 0);
}

void hid_set_styles(uint32_t styles) {
    pthread_mutex_lock(&lock);
    if (styles != state.styles) {
        host_log("coop", "requested styles=0x%x P2=%d", styles, state.second);
        state.styles = styles;
        if (styles && !(styles & (HID_LEFT_MOUSE | HID_RIGHT_MOUSE | HID_DUAL_MOUSE))) state.paired = 0;
        if (styles) publish(0);
    }
    pthread_mutex_unlock(&lock);
}

uint32_t hid_get_styles(void) {
    pthread_mutex_lock(&lock);
    uint32_t styles = state.styles;
    pthread_mutex_unlock(&lock);
    return styles;
}

void hid_set_hold(uint32_t hold) {
    pthread_mutex_lock(&lock);
    state.hold = hold & 1;
    pthread_mutex_unlock(&lock);
}

uint32_t hid_get_hold(void) {
    pthread_mutex_lock(&lock);
    uint32_t hold = state.hold;
    pthread_mutex_unlock(&lock);
    return hold;
}

#if defined(SAR_GAME_GPU) || defined(BR_HID_TEST)
/* Bind the existing SDK entry points while the player's export table is live.
 * No game images, generated game code or save files are changed. */
extern uint64_t sar_guest_export(const char *name);
static void *record(uint64_t address, size_t size) {
    return guest_range_committed(address, size) ? guest_ptr(address) : NULL;
}

static void controller_support(CPUState *ctx) {
    uint8_t *out = record(ctx->x[0], 8);
    const uint8_t *arg = record(ctx->x[1], 7);
    ctx->x[0] = 0x3aca; /* controller support cancelled */
    if (!out || !arg) {
        host_log_sync("coop", "pairing: unavailable result or argument buffer");
        return;
    }
    unsigned min = arg[0], max = arg[1], single = arg[4];
    pthread_mutex_lock(&lock);
    unsigned available = 1u + state.second;
    unsigned count = single ? 1 : available < max ? available : max;
    uint32_t styles = state.styles;
    int split = (styles & (HID_LEFT_MOUSE | HID_LEFT)) && (styles & (HID_RIGHT_MOUSE | HID_RIGHT));
    int mouse_only = (styles & (HID_LEFT_MOUSE | HID_RIGHT_MOUSE | HID_DUAL_MOUSE)) &&
                     !(styles & (HID_FULL | HID_DUAL));
    if (count && count >= min && count <= available && (!mouse_only || state.second)) {
        state.paired = state.second && (mouse_only || count == 2) ? (split && count == 2 ? 2 : 1) : 0;
        publish(0);
        memset(out, 0, 8); /* selected Npad ID = No1 */
        out[0] = (uint8_t)count;
        ctx->x[0] = 0;
    }
    host_log_sync("coop", "pairing styles=0x%x min=%u max=%u single=%u P2=%d accepted=%u",
                  styles, min, max, single, state.second, ctx->x[0] ? 0 : count);
    pthread_mutex_unlock(&lock);
}

static void optical_noop(CPUState *ctx) { ctx->x[0] = 0; }

static void optical_handle(CPUState *ctx) {
    const uint8_t *id = record(ctx->x[0], 4), *side = record(ctx->x[1], 1);
    ctx->x[0] = id && side ? (uint32_t)*id | ((uint32_t)*side << 8) : UINT32_MAX;
}

static int has_mouse(unsigned pad, unsigned side) {
    return state.mode != STANDARD && pad == (unsigned)(state.mode == SPLIT) && side == 1;
}

static void optical_states(CPUState *ctx) {
    int count = (int32_t)ctx->x[1];
    const uint8_t *handle = record(ctx->x[2], 4);
    if (count > HISTORY) count = HISTORY;
    struct optical *out = count > 0 ? record(ctx->x[0], count * sizeof *out) : NULL;
    ctx->x[0] = 0;
    if (!handle || !out) return;
    pthread_mutex_lock(&lock);
    if (has_mouse(handle[0], handle[1])) {
        if (count > state.history) count = state.history;
        memcpy(out, state.mouse, count * sizeof *out);
        ctx->x[0] = count;
    } else if (state.mode != STANDARD && !handle[0] && !handle[1]) {
        struct optical lifted = {state.counter, state.counter, 0, 0, 1, 0};
        memcpy(out, &lifted, sizeof lifted);
        ctx->x[0] = 1;
    }
    pthread_mutex_unlock(&lock);
}

static void motion_state(CPUState *ctx) {
    struct motion *out = record(ctx->x[0], sizeof *out);
    const uint8_t *handle = record(ctx->x[1], 4);
    if (!out) return;
    struct motion m = {.interval = 16666667};
    pthread_mutex_lock(&lock);
    m.number = ++state.motion_number;
    if (handle && (handle[1] == 0 || (handle[1] == 1 && state.second))) {
        m.attributes = 1;
        m.direction[0] = m.direction[4] = m.direction[8] = 1.0f;
        m.accel[has_mouse(handle[1], handle[2]) ? 0 : 2] = -1.0f;
    }
    pthread_mutex_unlock(&lock);
    memcpy(out, &m, sizeof m);
}

/* The third campaign row still has its localized label. Treat a request
 * from that row exactly like cancelling before selecting any players. */
static void cancel_online_selection(CPUState *ctx) {
    ctx->x[0] = 0x3d1f; /* session cancelled */
}

void hid_install_controller_services(void) {
    const uint64_t session = sar_guest_export(
        "_ZN2nn10streamplay31OpenSessionWithMatchmakeSupportEPNS0_11SessionInfoERKNS0_15MatchmakeConfigE");
    if (session) {
        const RecompFn cancel = cancel_online_selection;
        rt_register_functions(&session, &cancel, 1);
    }

    static const struct { const char *symbol; RecompFn fn; } services[] = {
        {"_ZN2nn3hid21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE", controller_support},
        {"_ZN2nn3hid14InitializeJcmsEPvm", optical_noop},
        {"_ZN2nn3hid12FinalizeJcmsEv", optical_noop},
        {"_ZN2nn3hid13GetJcmsHandleERKjRKNS0_8JcmsTypeE", optical_handle},
        {"_ZN2nn3hid9StartJcmsERKNS0_10JcmsHandleE", optical_noop},
        {"_ZN2nn3hid8StopJcmsERKNS0_10JcmsHandleE", optical_noop},
        {"_ZN2nn3hid13GetJcmsStatesEPNS0_9JcmsStateEiRKNS0_10JcmsHandleE", optical_states},
        {"_ZN2nn3hid21GetSixAxisSensorStateEPNS0_18SixAxisSensorStateERKNS0_19SixAxisSensorHandleE", motion_state},
    };
    enum { N = sizeof services / sizeof *services };
    uint64_t addr[N];
    RecompFn fn[N];
    for (int i = 0; i < N; ++i) {
        addr[i] = sar_guest_export(services[i].symbol);
        fn[i] = services[i].fn;
        if (!addr[i]) {
            host_log_sync("coop", "missing controller export %d, keeping original input services", i);
            return;
        }
    }
    rt_register_functions(addr, fn, N);
    host_log_sync("coop", "installed %d controller services", N);
}
#endif
