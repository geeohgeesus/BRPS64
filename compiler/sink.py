import io
import _brtools


VECTOR_ARITHMETIC = r"""
// Four guest f32 lanes fit in a PS5 SIMD register. Preserve the guest's
// NaN payload and default-NaN rules on any lane that requires them.
template <char Op>
static inline V128 brps64_arithmetic4(const CPUState *ctx, V128 a, V128 b) {
    using F4 = float __attribute__((vector_size(16)));
    F4 x, y, result;
    __builtin_memcpy(&x, &a, sizeof x);
    __builtin_memcpy(&y, &b, sizeof y);
    if constexpr (Op == '+') result = x + y;
    else if constexpr (Op == '-') result = x - y;
    else {
        static_assert(Op == '*');
        result = x * y;
    }
    V128 out;
    __builtin_memcpy(&out, &result, sizeof out);
    const unsigned nan_lanes = (unsigned)__builtin_ia32_movmskps((F4)(result != result));
    if (__builtin_expect(nan_lanes != 0, false)) {
        for (unsigned lane = 0; lane < 4; ++lane)
            if (nan_lanes & (1u << lane))
                out.f32[lane] = fp_nan2(ctx, a.f32[lane], b.f32[lane]);
    }
    return out;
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
                if "brps64_arithmetic4<" in source:
                    include = '#include "cpu.h"\n'
                    source = source.replace(include, include + VECTOR_ARITHMETIC, 1)
                _brtools.write_unit(self.path, source.encode("utf-8"))
        finally:
            self.close()
        return False
