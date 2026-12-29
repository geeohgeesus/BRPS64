#include "hid_coop.h"

#include <string.h>
#include <pthread.h>
#include <stdlib.h>

/* Switch NpadButton bits. Positions, not labels: Cross is the bottom button (A). */
enum {
    SW_A = 1u << 0,
    SW_B = 1u << 1,
    SW_X = 1u << 2,
    SW_Y = 1u << 3,
    SW_LSTICK = 1u << 4,
    SW_RSTICK = 1u << 5,
    SW_L = 1u << 6,
    SW_R = 1u << 7,
    SW_ZL = 1u << 8,
    SW_ZR = 1u << 9,
    SW_PLUS = 1u << 10,
    SW_MINUS = 1u << 11,
    SW_LEFT = 1u << 12,
    SW_UP = 1u << 13,
    SW_RIGHT = 1u << 14,
    SW_DOWN = 1u << 15
};

enum {
    PS_L3 = 0x000002,
    PS_R3 = 0x000004,
    PS_OPTIONS = 0x000008,
    PS_UP = 0x000010,
    PS_RIGHT = 0x000020,
    PS_DOWN = 0x000040,
    PS_LEFT = 0x000080,
    PS_L1 = 0x000400,
    PS_R1 = 0x000800,
    PS_TRIANGLE = 0x001000,
    PS_CIRCLE = 0x002000,
    PS_CROSS = 0x004000,
    PS_SQUARE = 0x008000,
    PS_TOUCH = 0x100000
};

#define HID_SIZE 0x40000u
#define NPAD_BASE 0x9A00u
#define NPAD_STRIDE 0x5000u
#define NPAD_CONDITION 0x3e200u

struct pad_mapping {
    uint8_t *mem;
    struct pad_mapping *next;
};

static pthread_mutex_t g_pad_lock = PTHREAD_MUTEX_INITIALIZER;
static struct pad_mapping *g_mapped;
static _Alignas(8) uint8_t g_hid[HID_SIZE];
static uint64_t g_buttons;
static uint64_t g_sample;

uint64_t hid_from_ps5(uint32_t buttons, uint8_t l2, uint8_t r2) {
    uint64_t sw = 0;
    if (buttons & PS_CROSS) sw |= SW_A;
    if (buttons & PS_CIRCLE) sw |= SW_B;
    if (buttons & PS_SQUARE) sw |= SW_X;
    if (buttons & PS_TRIANGLE) sw |= SW_Y;
    if (buttons & PS_L3) sw |= SW_LSTICK;
    if (buttons & PS_R3) sw |= SW_RSTICK;
    if (buttons & PS_L1) sw |= SW_L;
    if (buttons & PS_R1) sw |= SW_R;
    if (l2 > 30) sw |= SW_ZL;
    if (r2 > 30) sw |= SW_ZR;
    if (buttons & PS_OPTIONS) sw |= SW_PLUS;
    if (buttons & PS_TOUCH) sw |= SW_MINUS;
    if (buttons & PS_LEFT) sw |= SW_LEFT;
    if (buttons & PS_UP) sw |= SW_UP;
    if (buttons & PS_RIGHT) sw |= SW_RIGHT;
    if (buttons & PS_DOWN) sw |= SW_DOWN;
    return sw;
}

static void put_u32(uint8_t *p, uint32_t v) { __atomic_store_n((uint32_t *)(void *)p, v, __ATOMIC_RELEASE); }
static void put_u64(uint8_t *p, uint64_t v) { __atomic_store_n((uint64_t *)(void *)p, v, __ATOMIC_RELEASE); }
static uint64_t get_u64(uint8_t *p) { return __atomic_load_n((uint64_t *)(void *)p, __ATOMIC_ACQUIRE); }

static uint8_t *ring_for(uint8_t *pad, uint32_t style) {
    /* Mouse-capable styles share the ordinary Joy-Con sample rings. */
    unsigned index = style == HID_FULL ? 0 :
        (style == HID_DUAL || style == HID_DUAL_MOUSE) ? 2 :
        (style == HID_LEFT || style == HID_LEFT_MOUSE) ? 3 : 4;
    return pad + 0x28 + index * 0x350;
}

static void push_sample(uint8_t *ring, const struct hid_sample *state, unsigned attrs) {
    uint64_t next = (get_u64(ring + 16) + 1) % 17;
    uint64_t count = get_u64(ring + 24);
    uint8_t *entry = ring + 32 + next * 0x30;
    uint64_t seq = (get_u64(entry) | 1ull) + 1;
    put_u64(entry, seq - 1);
    put_u64(entry + 8, g_sample);
    put_u64(entry + 16, state->buttons);
    for (int i = 0; i < 4; ++i) put_u32(entry + 24 + 4*i, (uint32_t)state->axes[i]);
    put_u32(entry + 40, attrs);
    put_u64(entry, seq);
    put_u64(ring, g_sample);
    put_u64(ring + 16, next);
    put_u64(ring + 24, count < 16 ? count + 1 : 16);
}

static void write_pad(uint8_t *pad, const struct hid_sample *state) {
    const uint32_t old = __atomic_load_n((uint32_t *)(void *)pad, __ATOMIC_ACQUIRE);
    const uint32_t style = state->style;
    if (!old && !style) return;
    if (old != style && old) {
        /* Retire the old ring with a release. Discard pre-reconnect edges. */
        uint8_t *old_ring = ring_for(pad, old);
        push_sample(old_ring, &(struct hid_sample){0}, 0);
        put_u64(old_ring + 24, 1);
        put_u32(pad, 0);
    }
    int left = style == HID_LEFT || style == HID_LEFT_MOUSE;
    int right = style == HID_RIGHT || style == HID_RIGHT_MOUSE;
    if (old != style) {
        uint32_t device = !style ? 0 : style == HID_FULL ? 1 : left ? 16 : right ? 32 : 48;
        put_u32(pad + 4, left || right);
        put_u32(pad + 0x4188, device);
        put_u64(pad + 0x4190, !style ? 0 : left ? 5u << 13 : right ? 3u << 13 : 7u << 13);
        for (int i = 0; i < 3; ++i) put_u32(pad + 0x419c + 4*i, style ? 4u : 0u);
        if (!style) return;
        put_u64(ring_for(pad, style) + 8, 17);
    }
    push_sample(ring_for(pad, style), state, style == HID_FULL ? 1 : left ? 5 : right ? 17 : 21);
    if (old != style) put_u32(pad, style);
}

static void publish_to(uint8_t *memory, const struct hid_sample samples[2], uint32_t hold) {
    uint8_t *condition = memory + NPAD_CONDITION;
    put_u32(condition + 8, hold);
    condition[4] = condition[12] = 1;
    for (int i = 0; i < 2; ++i)
        write_pad(memory + NPAD_BASE + NPAD_STRIDE*i, &samples[i]);
}

void hid_publish(const struct hid_sample samples[2], uint64_t primary, uint32_t hold) {
    pthread_mutex_lock(&g_pad_lock);
    g_buttons = primary; /* Debug and setup remain on the initial user. */
    ++g_sample;
    publish_to(g_hid, samples, hold);
    for (struct pad_mapping *m = g_mapped; m; m = m->next) publish_to(m->mem, samples, hold);
    pthread_mutex_unlock(&g_pad_lock);
}

int hid_map_shared(void *memory, size_t size) {
    if (!memory || size != HID_SIZE) return -1;
    pthread_mutex_lock(&g_pad_lock);
    for (struct pad_mapping *m = g_mapped; m; m = m->next) {
        if (m->mem == memory) { pthread_mutex_unlock(&g_pad_lock); return 0; }
    }
    struct pad_mapping *m = malloc(sizeof *m);
    if (!m) { pthread_mutex_unlock(&g_pad_lock); return -1; }
    if (!g_sample) {
        const struct hid_sample neutral[2] = {{.style = HID_FULL}, {0}};
        ++g_sample;
        publish_to(g_hid, neutral, 1);
    }
    memcpy(memory, g_hid, HID_SIZE);
    m->mem = memory;
    m->next = g_mapped;
    g_mapped = m;
    pthread_mutex_unlock(&g_pad_lock);
    return 0;
}

void hid_unmap_shared(void *memory) {
    pthread_mutex_lock(&g_pad_lock);
    struct pad_mapping **link = &g_mapped;
    while (*link && (*link)->mem != memory) link = &(*link)->next;
    if (*link) {
        struct pad_mapping *m = *link;
        *link = m->next;
        free(m);
    }
    pthread_mutex_unlock(&g_pad_lock);
}

uint64_t hid_switch_buttons(void) {
    pthread_mutex_lock(&g_pad_lock);
    uint64_t value = g_buttons;
    pthread_mutex_unlock(&g_pad_lock);
    return value;
}
void *hid_shared(void) { return g_hid; }
uint32_t hid_shared_size(void) { return HID_SIZE; }
