/* Weak stand-ins for the recompiled program's runtime calls.
 * SpaceAnimalsRecomp's own runtime replaces these when it is linked.
 * Hitting one of them means the lifted game is running without that runtime. */
#include "ps5host.h"

#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

struct cpu_head {
    uint64_t x[31];
    uint64_t sp;
    uint64_t pc;
};

static atomic_int g_notes;

static void note(const char *what, uint64_t pc) {
    if (atomic_fetch_add(&g_notes, 1) < 8) {
        host_log("rt", "stub %s pc=0x%llx", what, (unsigned long long)pc);
    }
    host_set_guest_pc(pc);
}

static void note_ctx(const char *what, void *ctx, uint64_t pc) {
    if (ctx) {
        ((struct cpu_head *)ctx)->pc = pc;
    }
    note(what, pc);
}

__attribute__((weak)) void rt_call(void *ctx, uint64_t target) {
    note_ctx("rt_call", ctx, target);
}

__attribute__((weak)) void rt_tailcall(void *ctx, uint64_t target) {
    note_ctx("rt_tailcall", ctx, target);
}

__attribute__((weak)) void rt_svc(void *ctx, uint32_t imm, uint64_t pc) {
    (void)imm;
    note_ctx("rt_svc", ctx, pc);
}

__attribute__((weak)) void rt_unimpl(void *ctx, uint64_t pc, uint32_t word) {
    (void)word;
    note_ctx("rt_unimpl", ctx, pc);
}

__attribute__((weak)) void rt_trap(void *ctx, uint64_t pc, uint32_t word) {
    (void)word;
    note_ctx("rt_trap", ctx, pc);
    raise(SIGABRT);
}

__attribute__((weak)) void rt_undefined(void *ctx, uint64_t pc, uint32_t word) {
    (void)word;
    note_ctx("rt_undefined", ctx, pc);
    raise(SIGABRT);
}

__attribute__((weak)) uint64_t rt_mrs(void *ctx, uint32_t enc, uint64_t pc) {
    (void)enc;
    note_ctx("rt_mrs", ctx, pc);
    return 0;
}

__attribute__((weak)) void rt_msr(void *ctx, uint32_t enc, uint64_t val, uint64_t pc) {
    (void)enc;
    (void)val;
    note_ctx("rt_msr", ctx, pc);
}

__attribute__((weak)) void rt_set_fpcr(void *ctx, uint32_t v) {
    (void)v;
    note_ctx("rt_set_fpcr", ctx, 0);
}

__attribute__((weak)) uint64_t rt_cntfrq(void) {
    return 19200000ull;
}

__attribute__((weak)) uint64_t rt_cntvct(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 19200000ull + (uint64_t)ts.tv_nsec * 19200000ull / 1000000000ull;
}

__attribute__((weak)) void *rt_lookup(uint64_t addr) {
    note("rt_lookup", addr);
    return 0;
}

__attribute__((weak)) void rt_register_functions(const uint64_t *addrs, const void *fns, size_t n) {
    (void)addrs;
    (void)fns;
    host_log("rt", "stub rt_register_functions n=%zu", n);
}
