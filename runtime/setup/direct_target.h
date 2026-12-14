#pragma once
#include <stdint.h>

/* Only direct branches can introduce new entry points during discovery.
   Register branches and jump tables are still decoded by the emission pass. */
static inline int brps64_direct_target(uint32_t word, uint32_t pc, uint32_t begin, uint32_t end,
                                       uint32_t text_bytes, uint32_t *encoded) {
    uint32_t displacement, sign;
    int is_call = 0;
    if ((word & 0x7c000000u) == 0x14000000u) {
        displacement = word & 0x03ffffffu;
        sign = 1u << 25;
        is_call = (int)(word >> 31);
    } else if ((word >> 24) == 0x54u || (word & 0x7e000000u) == 0x34000000u) {
        displacement = (word >> 5) & 0x7ffffu;
        sign = 1u << 18;
    } else if ((word & 0x7e000000u) == 0x36000000u) {
        displacement = (word >> 5) & 0x3fffu;
        sign = 1u << 13;
    } else {
        return 0;
    }
    const int64_t relative = (int64_t)(displacement ^ sign) - (int64_t)sign;
    const int64_t target = (int64_t)pc + 4 * relative;
    if (target < 0 || target >= text_bytes || (!is_call && target >= begin && target < end)) return 0;
    *encoded = (uint32_t)target | ((uint32_t)is_call << 31);
    return 1;
}
