#include "runtime.h"
#include "ps5host_internal.h"

#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void cpu_state_require(const CPUState *ctx) {
    if (((uintptr_t)ctx & 15u) != 0) {
        host_log_sync("rt", "CPUState %p is not 16-byte aligned", (const void *)ctx);
        abort();
    }
}

static uint64_t *g_addrs;
static RecompFn *g_fns;
static size_t g_n;
static size_t g_cap;
static int g_sorted;

// Built after registrations have been sorted and deduplicated. A compact
// index keeps the authoritative name/function table untouched. Entries are
// immutable during execution and every hit checks the entire address.
static uint32_t *dispatch_slots;
static size_t dispatch_mask;

// Each worker repeatedly visits a small set of controllers and engine jobs.
// Keep both the exact key and the result in the worker's own cache line.
// Registration is serialized before execution just like the main lookup table.
typedef struct { uint64_t address; RecompFn fn; } DispatchHint;
static DispatchHint hot_calls[64][256] __attribute__((aligned(64)));
static inline size_t hot_slot(uint64_t addr) {
    return ((addr >> 2) ^ (addr >> 10) ^ (addr >> 18)) & 255u;
}
static size_t dispatch_home(uint64_t addr, size_t mask) {
    addr ^= addr >> 33;
    addr *= UINT64_C(0xff51afd7ed558ccd);
    addr ^= addr >> 33;
    return (size_t)addr & mask;
}
static void prepare_dispatch_slots(void) {
    if (dispatch_slots || !g_sorted || !g_n || g_n > 1000000u) return;
    size_t count = 16;
    while (count < g_n + (g_n+1)/2) count *= 2;
    uint32_t *slots = (uint32_t *)calloc(count, sizeof(*slots));
    if (!slots) return;
    const size_t mask = count - 1;
    for (size_t i = 0; i < g_n; ++i) {
        size_t pos = dispatch_home(g_addrs[i],mask);
        while (slots[pos]) pos = (pos + 1) & mask;
        slots[pos] = (uint32_t)(i + 1);
    }
    dispatch_mask = mask;
    dispatch_slots = slots;
    host_log("rt","Dispatch index ready for %zu calls (%zu KiB)", g_n, count * sizeof(*slots) / 1024);
}

/* One writer per native game worker. Only the title's watchdog reads these
 * records. It never suspends another thread or inspects its live stack. */
typedef struct __attribute__((aligned(64))) {
    atomic_uint_fast64_t id, target, caller;
    atomic_uint sequence, service;
    DispatchHint *hints;
    unsigned sample_epoch;
} WorkerTrace;
static WorkerTrace workers[64];
static atomic_uint flight_sample_epoch;

void rt_request_flight_sample(void) {
    atomic_fetch_add_explicit(&flight_sample_epoch, 1, memory_order_relaxed);
}

/* The sampled worker reads its own guest frames at a normal service boundary.
 * This also records workers making progress inside a polling loop. */
static void trace_flight_sample(WorkerTrace *worker, const CPUState *ctx, unsigned service) {
    if (!ctx || !worker || !service) return;
    unsigned epoch = atomic_load_explicit(&flight_sample_epoch, memory_order_relaxed);
    if (epoch == worker->sample_epoch) return;
    worker->sample_epoch = epoch;
    uint64_t fp = ctx->x[29], sp = ctx->sp;
    unsigned long long frames[5] = {0};
    for (unsigned i = 0; i < 5 && fp >= sp && fp - sp < (2u << 20) &&
         !(fp & 15u) && guest_range_committed(fp, 16); ++i) {
        uint64_t pair[2];
        memcpy(pair, guest_ptr(fp), sizeof pair);
        frames[i] = pair[1];
        if (pair[0] <= fp) break;
        fp = pair[0];
    }
    host_log("flight", "Active worker %llu sample %u service %u arg %llx caller %llx parents %llx %llx %llx %llx %llx",
             (unsigned long long)atomic_load_explicit(&worker->id, memory_order_relaxed), epoch,
             service - 1, (unsigned long long)ctx->x[0], (unsigned long long)ctx->x[30],
             frames[0], frames[1], frames[2], frames[3], frames[4]);
}


void rt_trace_thread(unsigned slot, uint64_t id) {
    WorkerTrace *worker = slot < 64 ? &workers[slot] : NULL;
    if (worker) {
        worker->hints = hot_calls[slot];
        worker->sample_epoch = 0;
        atomic_store_explicit(&worker->id, id, memory_order_release);
    }
    host_bind_guest_worker(worker);
}

// Sample existing per-worker progress counters once per display window.
// This adds no shared counter updates to the hot dispatch path.
uint64_t rt_window_dispatches(void) {
    static unsigned previous[64];
    uint64_t total = 0;
    for (unsigned i = 0; i < 64; ++i) {
        unsigned seq = atomic_load_explicit(&workers[i].sequence, memory_order_relaxed) & ~1u;
        total += (seq - previous[i]) / 2;
        previous[i] = seq;
    }
    return total;
}

void rt_report_flight_workers(void) {
    for (unsigned i = 0; i < 64; ++i) {
        const WorkerTrace *worker = &workers[i];
        const uint64_t id = atomic_load_explicit(&worker->id, memory_order_acquire);
        if (!id) continue;
        const unsigned before = atomic_load_explicit(&worker->sequence, memory_order_acquire);
        const uint64_t target = atomic_load_explicit(&worker->target, memory_order_relaxed);
        const uint64_t caller = atomic_load_explicit(&worker->caller, memory_order_relaxed);
        const unsigned service = atomic_load_explicit(&worker->service, memory_order_relaxed);
        host_log("flight", "Worker %llu last call=%llx from=%llx service=%d sample=%u%s",
                 (unsigned long long)id, (unsigned long long)target, (unsigned long long)caller,
                 service ? (int)service - 1 : -1, before,
                 (before & 1u) || before != atomic_load_explicit(&worker->sequence, memory_order_acquire)
                     ? " (moving)" : "");
    }
}

static inline WorkerTrace *note_pc(CPUState *ctx, uint64_t pc, unsigned service) {
    WorkerTrace *worker = host_record_guest_pc(pc);
    if (service) trace_flight_sample(worker, ctx, service);
    if (worker) {
        const unsigned seq = atomic_load_explicit(&worker->sequence, memory_order_relaxed);
        atomic_store_explicit(&worker->sequence, seq + 1, memory_order_relaxed);
        atomic_store_explicit(&worker->target, pc, memory_order_relaxed);
        atomic_store_explicit(&worker->caller, ctx ? ctx->x[30] : 0, memory_order_relaxed);
        atomic_store_explicit(&worker->service, service, memory_order_relaxed);
        atomic_store_explicit(&worker->sequence, seq + 2, memory_order_release);
    }
    if (ctx) {
        ctx->pc = pc;
    }
    return worker;
}

static int ensure(size_t more) {
    size_t need = g_n + more;
    size_t cap;
    uint64_t *addrs;
    RecompFn *fns;
    if (need <= g_cap) {
        return 0;
    }
    cap = g_cap ? g_cap : 1024;
    while (cap < need) {
        cap *= 2;
    }
    addrs = (uint64_t *)realloc(g_addrs, cap * sizeof(uint64_t));
    if (!addrs) {
        return -1;
    }
    g_addrs = addrs;
    fns = (RecompFn *)realloc(g_fns, cap * sizeof(RecompFn));
    if (!fns) {
        return -1;
    }
    g_fns = fns;
    g_cap = cap;
    return 0;
}

size_t rt_registered_count(void) { return g_n; }

void rt_register_functions(const uint64_t *addrs, const RecompFn *fns, size_t n) {
    size_t i;
    if (ensure(n) != 0) {
        host_log("rt", "dispatch table growth failed");
        return;
    }
    for (i = 0; i < n; i++) {
        g_addrs[g_n] = addrs[i];
        g_fns[g_n] = fns[i];
        g_n++;
    }
    if (dispatch_slots) memset(hot_calls, 0, sizeof hot_calls);
    free(dispatch_slots);
    dispatch_slots = NULL;
    dispatch_mask = 0;
    g_sorted = 0;
    host_log("rt", "registered %zu functions (total %zu)", n, g_n);
}

static int cmp_addr(const void *a, const void *b) {
    size_t ia = *(const size_t *)a;
    size_t ib = *(const size_t *)b;
    if (g_addrs[ia] < g_addrs[ib]) return -1;
    if (g_addrs[ia] > g_addrs[ib]) return 1;
    return (ia < ib) ? -1 : (ia > ib);
}

static void sort_table(void) {
    size_t *order;
    size_t i, w;
    uint64_t *addrs;
    RecompFn *fns;
    if (g_sorted || g_n == 0) {
        g_sorted = 1;
        return;
    }
    order = (size_t *)malloc(g_n * sizeof(size_t));
    addrs = (uint64_t *)malloc(g_n * sizeof(uint64_t));
    fns = (RecompFn *)malloc(g_n * sizeof(RecompFn));
    if (!order || !addrs || !fns) {
        free(order);
        free(addrs);
        free(fns);
        return;
    }
    for (i = 0; i < g_n; i++) {
        order[i] = i;
    }
    qsort(order, g_n, sizeof(size_t), cmp_addr);
    w = 0;
    for (i = 0; i < g_n; i++) {
        size_t src = order[i];
        if (w > 0 && addrs[w - 1] == g_addrs[src]) {
            fns[w - 1] = g_fns[src];
            continue;
        }
        addrs[w] = g_addrs[src];
        fns[w] = g_fns[src];
        w++;
    }
    free(g_addrs);
    free(g_fns);
    free(order);
    g_addrs = addrs;
    g_fns = fns;
    g_n = w;
    g_cap = w;
    g_sorted = 1;
}

void rt_dispatch_finalize(void) {
    sort_table();
    prepare_dispatch_slots();
    uint64_t digest = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < g_n; ++i)
        digest = (digest ^ g_addrs[i]) * UINT64_C(1099511628211);
    host_log("rt", "dispatch finalized %zu functions, address fingerprint %016llx", g_n,
             (unsigned long long)digest);
}

static RecompFn lookup_worker(uint64_t addr, WorkerTrace *worker) {
    size_t lo, hi;
    if (!g_sorted) {
        sort_table();
    }
    if (dispatch_slots) {
        DispatchHint *hint = worker ? worker->hints + hot_slot(addr) : NULL;
        if (hint && hint->address == addr && hint->fn) return hint->fn;
        size_t pos = dispatch_home(addr,dispatch_mask);
        while (dispatch_slots[pos]) {
            const size_t i = dispatch_slots[pos] - 1;
            if (g_addrs[i] == addr) {
                const RecompFn fn = g_fns[i];
                if (hint) *hint = (DispatchHint){addr,fn};
                return fn;
            }
            pos = (pos + 1) & dispatch_mask;
        }
        return NULL;
    }
    lo = 0;
    hi = g_n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (g_addrs[mid] < addr) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo < g_n && g_addrs[lo] == addr) {
        return g_fns[lo];
    }
    return NULL;
}

RecompFn rt_lookup(uint64_t addr) {
    return lookup_worker(addr, host_guest_worker());
}

static void missing(const char *what, CPUState *ctx, uint64_t target) {
    host_log_sync("rt", "%s unknown target=0x%llx lr=0x%llx", what,
                  (unsigned long long)target,
                  (unsigned long long)(ctx ? ctx->x[30] : 0));
}

static void flag_unrelocated(const char *what, CPUState *ctx, uint64_t target) {
    if (target != 0 && target < 0x7100000000ull) {
        host_log_sync("rt", "%s unrelocated? target=0x%llx lr=0x%llx", what,
                      (unsigned long long)target,
                      (unsigned long long)(ctx ? ctx->x[30] : 0));
    }
}

static const char *rtld_site(uint64_t target) {
    uint64_t off;
    if (target < 0x7100000000ull || target >= 0x7100020000ull) {
        return NULL;
    }
    off = target - 0x7100000000ull;
    if (off == 0x1c64) {
        return "rtld+0x1c64";
    }
    if (off == 0x1460) {
        return "rtld+0x1460";
    }
    if (off == 0x14e0) {
        return "rtld+0x14e0";
    }
    if (off == 0x88) {
        return "rtld+0x88";
    }
    return "rtld";
}

static void note_rtld(const char *what, uint64_t target) {
    const char *name = rtld_site(target);
    if (!name) {
        return;
    }
    host_log_sync("rt", "%s %s target=0x%llx", what, name, (unsigned long long)target);
}

void rt_call(CPUState *ctx, uint64_t target) {
    RecompFn fn;
    WorkerTrace *worker = note_pc(ctx, target, 0);
    flag_unrelocated("rt_call", ctx, target);
    note_rtld("rt_call", target);
    fn = lookup_worker(target, worker);
    if (!fn) {
        missing("rt_call", ctx, target);
        rt_trap(ctx, target, 0);
        return;
    }
    fn(ctx);
}

void rt_tailcall(CPUState *ctx, uint64_t target) {
    RecompFn fn;
    WorkerTrace *worker = note_pc(ctx, target, 0);
    flag_unrelocated("rt_tailcall", ctx, target);
    note_rtld("rt_tailcall", target);
    fn = lookup_worker(target, worker);
    if (!fn) {
        missing("rt_tailcall", ctx, target);
        rt_trap(ctx, target, 0);
        return;
    }
    fn(ctx);
}

void rt_tailjump(CPUState *ctx) {
    uint64_t target = ctx ? ctx->pad : 0;
    rt_tailcall(ctx, target);
}

void rt_svc(CPUState *ctx, uint32_t imm, uint64_t pc) {
    WorkerTrace *worker = note_pc(ctx, pc, imm + 1);
    extern void svc_dispatch(CPUState *ctx, uint32_t imm, uint64_t pc);
    svc_dispatch(ctx, imm, pc);
    if (worker) atomic_store_explicit(&worker->service, 0, memory_order_relaxed);
}

static void die(const char *what, uint64_t pc, uint32_t word) {
    host_log_sync("rt", "%s word=0x%08x pc=0x%llx", what, word, (unsigned long long)pc);
    host_set_guest_pc(pc);
    raise(SIGABRT);
}

void rt_trap(CPUState *ctx, uint64_t pc, uint32_t word) {
    (void)ctx;
    die("trap", pc, word);
}

void rt_undefined(CPUState *ctx, uint64_t pc, uint32_t word) {
    (void)ctx;
    die("undefined", pc, word);
}

void rt_unimpl(CPUState *ctx, uint64_t pc, uint32_t word) {
    (void)ctx;
    die("unimplemented", pc, word);
}

uint64_t rt_mrs(CPUState *ctx, uint32_t enc, uint64_t pc) {
    (void)ctx;
    if (enc == 0xD801) {
        return 0x8444C004ull; /* CTR_EL0, 64-byte lines */
    }
    host_log("rt", "mrs 0x%x at 0x%llx -> 0", enc, (unsigned long long)pc);
    return 0;
}

void rt_msr(CPUState *ctx, uint32_t enc, uint64_t val, uint64_t pc) {
    (void)ctx;
    (void)val;
    host_log("rt", "msr 0x%x at 0x%llx ignored", enc, (unsigned long long)pc);
}

void rt_set_fpcr(CPUState *ctx, uint32_t v) {
    if (ctx) {
        ctx->fpcr = v;
    }
}

uint64_t rt_cntfrq(void) {
#ifdef PS5_TARGET
    // This is a hardware constant on the console. Guest clock reads are hot.
    return 31250000ull;
#else
    const char *e = getenv("RECOMP_CNTFRQ");
    if (e && *e) {
        unsigned long long f = strtoull(e, NULL, 10);
        if (f >= 1000000ull && f <= 1000000000ull) {
            return (uint64_t)f;
        }
    }
    return 31250000ull;
#endif
}

uint64_t rt_cntvct(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t frequency = rt_cntfrq();
    return (uint64_t)ts.tv_sec * frequency + (uint64_t)ts.tv_nsec * frequency / 1000000000ull;
}
