import io
import _brtools


VECTOR_ARITHMETIC = r"""
// Execute a complete f32 vector operation on the host. Preserve the original
// operand ordering for NaN selection, signed zeros and fused multiply-adds.
using BrF32x4 = float __attribute__((vector_size(16)));

static inline __attribute__((always_inline)) BrF32x4 br_vector(V128 v) {
    BrF32x4 x;
    __builtin_memcpy(&x, &v, sizeof x);
    return x;
}

static inline __attribute__((always_inline)) V128 br_register(BrF32x4 x) {
    V128 out;
    __builtin_memcpy(&out, &x, sizeof out);
    return out;
}

template<bool Fused>
static __attribute__((noinline,cold)) BrF32x4 br_nan_lanes(
    const CPUState *ctx, BrF32x4 result, BrF32x4 x, BrF32x4 y, BrF32x4 d, unsigned mask) {
    for (unsigned i = 0; i < 4; ++i) {
        if ((mask & (1u << i)) == 0) continue;
        if constexpr (Fused) result[i] = fp_muladd(ctx, d[i], x[i], y[i]);
        else result[i] = fp_nan2(ctx, x[i], y[i]);
    }
    return result;
}

// 'a' and 's' accumulate and subtract a product, 'p' adds adjacent pairs.
// Index selects the broadcast lane of the right operand before truncation.
template<char Op, unsigned Lanes=4, int Index=-1>
static inline __attribute__((always_inline)) V128 brps64_arithmetic4(
    const CPUState *ctx, V128 left, V128 right, V128 acc = {}) {
    static_assert((Lanes == 2 || Lanes == 4) && Index >= -1 && Index < 4);
    constexpr bool fused = Op == 'a' || Op == 's';
    BrF32x4 x = br_vector(left), y = br_vector(right), d = br_vector(acc);
    const BrF32x4 zero{};
    if constexpr (Index >= 0)
        y = __builtin_shufflevector(y, y, Index, Index, Index, Index);
    if constexpr (Op == 'p') {
        BrF32x4 a = x;
        if constexpr (Lanes == 2) {
            x = __builtin_shufflevector(a, y, 0, 4, 0, 4);
            y = __builtin_shufflevector(a, y, 1, 5, 1, 5);
        } else {
            x = __builtin_shufflevector(a, y, 0, 2, 4, 6);
            y = __builtin_shufflevector(a, y, 1, 3, 5, 7);
        }
    }
    if constexpr (Op == 's') x = -x;
    if constexpr (Lanes == 2) {
        x = __builtin_shufflevector(x, zero, 0, 1, 4, 5);
        y = __builtin_shufflevector(y, zero, 0, 1, 4, 5);
        d = __builtin_shufflevector(d, zero, 0, 1, 4, 5);
    }
    BrF32x4 r;
    if constexpr (Op == '+' || Op == 'p') r = x + y;
    else if constexpr (Op == '-') r = x - y;
    else if constexpr (Op == '*') r = x * y;
    else {
        static_assert(fused);
        r = __builtin_elementwise_fma(x, y, d);
    }
    const unsigned mask = (unsigned)__builtin_ia32_movmskps((BrF32x4)(r != r));
    if (__builtin_expect(mask != 0, false))
        r = br_nan_lanes<fused>(ctx, r, x, y, d, mask);
    if constexpr (Lanes == 2)
        r = __builtin_shufflevector(r, zero, 0, 1, 4, 5);
    return br_register(r);
}

// SIMD masks and sign changes operate on raw bits, including NaN payloads.
template<char Op, unsigned Lanes>
static inline __attribute__((always_inline)) V128 brps64_bits(
    V128 left, V128 right, V128 acc = {}) {
    using U4 = unsigned __attribute__((vector_size(16)));
    const U4 x = (U4)br_vector(left), y = (U4)br_vector(right), d = (U4)br_vector(acc);
    U4 r;
    if constexpr (Op == '|') r = x | y;
    else if constexpr (Op == '&') r = x & y;
    else if constexpr (Op == '^') r = x ^ y;
    else if constexpr (Op == 'b') r = (d & x) | (~d & y);
    else if constexpr (Op == 'i') r = (d & ~y) | (x & y);
    else if constexpr (Op == 'f') r = (d & y) | (x & ~y);
    else if constexpr (Op == '-') r = x ^ 0x80000000U;
    else if constexpr (Op == 'a') r = x & 0x7fffffffU;
    else if constexpr (Op == '>') r = (U4)(br_vector(left) > br_vector(right));
    else if constexpr (Op == 'g') r = (U4)(br_vector(left) >= br_vector(right));
    else {
        static_assert(Op == '=');
        r = (U4)(br_vector(left) == br_vector(right));
    }
    if constexpr (Lanes == 2) r = __builtin_shufflevector(r, U4{}, 0, 1, 4, 5);
    return br_register((BrF32x4)r);
}

template<unsigned Lanes, int I, int J, int K, int L>
static inline __attribute__((always_inline)) V128 brps64_shuffle(V128 left, V128 right) {
    BrF32x4 r = __builtin_shufflevector(br_vector(left), br_vector(right), I, J, K, L);
    if constexpr (Lanes == 2) {
        const BrF32x4 zero{};
        r = __builtin_shufflevector(r, zero, 0, 1, 4, 5);
    }
    return br_register(r);
}
"""


class Output(io.StringIO):
    def __init__(self, path):
        super().__init__()
        self.path = path

    def __exit__(self, kind, value, trace):
        try:
            if kind is None:
                source = self.getvalue()
                if any(token in source for token in ("brps64_arithmetic4<", "brps64_shuffle<", "brps64_bits<")):
                    include = '#include "cpu.h"\n'
                    source = source.replace(include, include + VECTOR_ARITHMETIC, 1)
                _brtools.write_unit(self.path, source.encode("utf-8"))
        finally:
            self.close()
        return False
