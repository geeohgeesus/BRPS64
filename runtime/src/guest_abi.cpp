// C++-linkage entry points the recompiled guest objects link against.
//
// The recompiled code is C++ and calls the runtime through the declarations in SpaceAnimalsRecomp's
// cpu.h, so every one of these has a C++ mangled name. This runtime's own implementations
// (runtime/src/dispatch.c, memory.c) are plain C with unmangled names. Each function here forwards to
// its C counterpart through an asm label, so no C++ and C declaration share a name in this file.
//
// This file also provides crc32_update (ARM CRC32 / CRC32C instructions). fp_recpe32, fp_rsqrte32 and
// f64_to_f16 come from SpaceAnimalsRecomp's runtime/fp.cpp, which the builder compiles next to this file.
#include "cpu.h"

#include <cstddef>
#include <cstdint>

static_assert(alignof(CPUState) == 16 && alignof(V128) == 16 && sizeof(CPUState) == 864 &&
                  offsetof(CPUState, v) == 352,
              "CPUState ABI");

extern "C" {
void sar_c_rt_call(void *ctx, uint64_t target) __asm__("rt_call");
void sar_c_rt_svc(void *ctx, uint32_t imm, uint64_t pc) __asm__("rt_svc");
void sar_c_rt_trap(void *ctx, uint64_t pc, uint32_t word) __asm__("rt_trap");
void sar_c_rt_undefined(void *ctx, uint64_t pc, uint32_t word) __asm__("rt_undefined");
void sar_c_rt_unimpl(void *ctx, uint64_t pc, uint32_t word) __asm__("rt_unimpl");
uint64_t sar_c_rt_mrs(void *ctx, uint32_t enc, uint64_t pc) __asm__("rt_mrs");
void sar_c_rt_msr(void *ctx, uint32_t enc, uint64_t val, uint64_t pc) __asm__("rt_msr");
void sar_c_rt_set_fpcr(void *ctx, uint32_t v) __asm__("rt_set_fpcr");
uint64_t sar_c_rt_cntvct(void) __asm__("rt_cntvct");
uint64_t sar_c_rt_cntfrq(void) __asm__("rt_cntfrq");
void sar_c_rt_tailjump(void *ctx) __asm__("rt_tailjump");
void sar_c_rt_register_functions(const uint64_t *addrs, const void *fns, size_t n)
    __asm__("rt_register_functions");
}

void rt_call(CPUState *ctx, uint64_t target) { sar_c_rt_call(ctx, target); }
void rt_svc(CPUState *ctx, uint32_t imm, uint64_t pc) { sar_c_rt_svc(ctx, imm, pc); }
void rt_trap(CPUState *ctx, uint64_t pc, uint32_t word) {
    sar_c_rt_trap(ctx, pc, word);
    __builtin_trap();
}
void rt_undefined(CPUState *ctx, uint64_t pc, uint32_t word) {
    sar_c_rt_undefined(ctx, pc, word);
    __builtin_trap();
}
void rt_unimpl(CPUState *ctx, uint64_t pc, uint32_t word) { sar_c_rt_unimpl(ctx, pc, word); }
uint64_t rt_mrs(CPUState *ctx, uint32_t enc, uint64_t pc) { return sar_c_rt_mrs(ctx, enc, pc); }
void rt_msr(CPUState *ctx, uint32_t enc, uint64_t val, uint64_t pc) {
    sar_c_rt_msr(ctx, enc, val, pc);
}
void rt_set_fpcr(CPUState *ctx, uint32_t v) { sar_c_rt_set_fpcr(ctx, v); }
uint64_t rt_cntvct() { return sar_c_rt_cntvct(); }
uint64_t rt_cntfrq() { return sar_c_rt_cntfrq(); }
void rt_tailjump(CPUState *ctx) { sar_c_rt_tailjump(ctx); }
void rt_register_functions(const uint64_t *addrs, const RecompFn *fns, size_t n) {
    sar_c_rt_register_functions(addrs, fns, n);
}

namespace {
struct CrcTables {
    uint32_t t32[256];
    uint32_t t32c[256];
    constexpr CrcTables() : t32(), t32c() {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t a = i, b = i;
            for (int k = 0; k < 8; k++) {
                a = (a & 1) ? (a >> 1) ^ 0xEDB88320u : (a >> 1);
                b = (b & 1) ? (b >> 1) ^ 0x82F63B78u : (b >> 1);
            }
            t32[i] = a;
            t32c[i] = b;
        }
    }
};
constexpr CrcTables kCrc{};
}  // namespace

// ARM CRC32{B,H,W,X} / CRC32C{B,H,W,X}: reflected update over the low 'bytes' bytes of data, no
// initial or final inversion (the guest code does that itself).
// Single-threaded Itanium guards. Constructors run on the main thread before any guest thread.
extern "C" int __cxa_guard_acquire(uint64_t *guard) {
    if (*guard) {
        return 0;
    }
    *guard = 1;
    return 1;
}
extern "C" void __cxa_guard_release(uint64_t *) {}
extern "C" void __cxa_guard_abort(uint64_t *guard) { *guard = 0; }
extern "C" int __cxa_atexit(void (*)(void *), void *, void *) { return 0; }

uint32_t crc32_update(uint32_t crc, uint64_t data, int bytes, bool castagnoli) {
    const uint32_t *tab = castagnoli ? kCrc.t32c : kCrc.t32;
    for (int i = 0; i < bytes; i++) {
        crc = tab[(crc ^ (uint32_t)(data >> (8 * i))) & 0xffu] ^ (crc >> 8);
    }
    return crc;
}
