#include "cpu.h"
#include "ps5_vector_arithmetic.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

template <char Op>
__attribute__((noinline)) V128 reference(const CPUState *state, V128 left, V128 right) {
    V128 result{};
    for (unsigned lane = 0; lane < 4; ++lane) {
        const float x = left.f32[lane], y = right.f32[lane];
        if constexpr (Op == '+') result.f32[lane] = fp_add(state, x, y);
        else if constexpr (Op == '-') result.f32[lane] = fp_sub(state, x, y);
        else result.f32[lane] = fp_mul(state, x, y);
    }
    return result;
}

template <char Op>
void compare(const CPUState *state, V128 left, V128 right) {
    const V128 expected = reference<Op>(state, left, right);
    const V128 actual = brps64_arithmetic4<Op>(state, left, right);
    if (std::memcmp(&actual, &expected, sizeof actual) != 0) {
        std::fprintf(stderr, "Bit mismatch for guest vector operation %c\n", Op);
        std::abort();
    }
}

static uint32_t random_bits(uint32_t &seed) {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

int main() {
    const uint32_t edge[] = {0, 0x80000000, 1, 0x80000001, 0x7f7fffff, 0xff7fffff,
                             0x00800000, 0x807fffff, 0x7f800000, 0xff800000, 0x7f800001,
                             0xff812345, 0x7fc00000, 0xffc54321, 0x3f800000, 0xbf800000};
    uint32_t seed = 0x27f3814a;
    CPUState state{};
    for (unsigned default_nan_mode : {0u, 1u << 25}) {
        state.fpcr = default_nan_mode;
        for (unsigned sample = 0; sample < 140000; ++sample) {
            V128 left{}, right{};
            for (unsigned lane = 0; lane < 4; ++lane) {
                if (sample < 1024 || (sample + lane) % 7 == 0) {
                    left.u32[lane] = edge[(sample + lane) % 16];
                    right.u32[lane] = edge[(sample / 16 + 7 * lane) % 16];
                } else {
                    left.u32[lane] = random_bits(seed);
                    right.u32[lane] = random_bits(seed);
                }
            }
            compare<'+'>(&state, left, right);
            compare<'-'>(&state, left, right);
            compare<'*'>(&state, left, right);
        }
    }
}
