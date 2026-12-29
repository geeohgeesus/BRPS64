#ifndef BRPS64_HID_COOP_H
#define BRPS64_HID_COOP_H

#include "runtime.h"

struct hid_pad {
    uint32_t buttons;
    uint8_t lx, ly, rx, ry, l2, r2;
    float gravity[3];
};

/* Zero style disconnects a slot. Buttons and axes use the guest layout. */
enum {
    HID_FULL = 1, HID_DUAL = 4, HID_LEFT = 8, HID_RIGHT = 16,
    HID_DUAL_MOUSE = 0x1000, HID_LEFT_MOUSE = 0x2000, HID_RIGHT_MOUSE = 0x4000
};
struct hid_sample {
    uint32_t style;
    uint64_t buttons;
    int32_t axes[4];
};
void hid_publish(const struct hid_sample samples[2], uint64_t primary, uint32_t hold);

void hid_set_controllers(const struct hid_pad pads[2], int second);
void hid_set_styles(uint32_t styles);
uint32_t hid_get_styles(void);
void hid_set_hold(uint32_t hold);
uint32_t hid_get_hold(void);
void hid_install_controller_services(void);

#endif
