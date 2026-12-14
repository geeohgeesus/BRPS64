#include "runtime.h"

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
#define LIFO_OFF 0x28u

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

struct pad_sample {
    uint64_t buttons;
    int32_t axes[4];
};

static void put_u32(uint8_t *p, uint32_t v) { __atomic_store_n((uint32_t *)(void *)p, v, __ATOMIC_RELEASE); }
static void put_u64(uint8_t *p, uint64_t v) { __atomic_store_n((uint64_t *)(void *)p, v, __ATOMIC_RELEASE); }
static uint64_t get_u64(uint8_t *p) { return __atomic_load_n((uint64_t *)(void *)p, __ATOMIC_ACQUIRE); }

static void init_pad(uint8_t *memory) {
    uint8_t *pad = memory + NPAD_BASE;
    put_u32(pad, 1u);  /* FullKey style and device */
    put_u64(pad + LIFO_OFF + 8, 17);
    put_u32(pad + 0x4188, 1u);
    put_u64(pad + 0x4190, 7u << 13);
    for (int i = 0; i < 3; ++i) put_u32(pad + 0x419c + 4*i, 4u);
    uint8_t *condition = memory + 0x3e200;
    condition[4] = condition[12] = 1;
    put_u32(condition + 8, 1);
}

static void push_sample(uint8_t *memory, const struct pad_sample *state) {
    uint8_t *ring = memory + NPAD_BASE + LIFO_OFF;
    uint64_t next = (get_u64(ring + 16) + 1) % 17;
    uint64_t count = get_u64(ring + 24);
    uint8_t *entry = ring + 32 + next * 0x30;
    uint64_t seq = (get_u64(entry) | 1ull) + 1;
    put_u64(entry, seq - 1);
    put_u64(entry + 8, g_sample);
    put_u64(entry + 16, state->buttons);
    for (int i = 0; i < 4; ++i) put_u32(entry + 24 + 4*i, (uint32_t)state->axes[i]);
    put_u32(entry + 40, 1u); /* connected */
    put_u64(entry, seq);
    put_u64(ring, g_sample);
    put_u64(ring + 16, next);
    put_u64(ring + 24, count < 16 ? count + 1 : 16);
}

static int32_t axis_value(uint8_t v, int invert) {
    int32_t scaled = ((int32_t)v - 128) * (invert ? -256 : 256);
    return scaled > 32767 ? 32767 : scaled;
}

void hid_set_ps5(uint32_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry, uint8_t l2,
                 uint8_t r2) {
    struct pad_sample state = {hid_from_ps5(buttons, l2, r2),
        {axis_value(lx, 0), axis_value(ly, 1), axis_value(rx, 0), axis_value(ry, 1)}};
    pthread_mutex_lock(&g_pad_lock);
    if (!g_sample) init_pad(g_hid);
    g_buttons = state.buttons;
    ++g_sample;
    push_sample(g_hid, &state);
    for (struct pad_mapping *m = g_mapped; m; m = m->next) push_sample(m->mem, &state);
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
        const struct pad_sample neutral = {0};
        init_pad(g_hid);
        ++g_sample;
        push_sample(g_hid, &neutral);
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
