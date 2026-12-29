#pragma once
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <pthread.h>
#include <sys/mman.h>
#include "sar_fiber_machine.h"
#include "../include/br_flight_timing.h"
#include "sar_cpu_pages.h"
#ifdef SAR_GAME_GPU
#include <atomic>
#endif
#include <unistd.h>

// Stackful contexts for the game's cooperative task scheduler. A short scheduler
// stack per worker lets a migrating task publish its saved context after the
// stack switch is complete, even when two workers exchange tasks at once.
#define WINAPI
constexpr unsigned FIBER_FLAG_FLOAT_SWITCH = 1;
// Keep full guarded stack capacity for game jobs and engine coroutines.
// Both the nn::os task pool and the engine coroutines use this size.
constexpr size_t sar_game_task_stack_bytes = 2u << 20;

struct SarFiberStack {
    void *base = nullptr;
    size_t length = 0;
#ifdef PS5_TARGET
    sar::CpuPages pages;
#if defined(SAR_GAME_GPU)
    static inline std::atomic<size_t> live{0};
#endif
#endif
    SarFiberStack() = default;
    SarFiberStack(const SarFiberStack &) = delete;
    ~SarFiberStack() {
#ifdef PS5_TARGET
#if defined(SAR_GAME_GPU)
        if (base) live.fetch_sub(1, std::memory_order_relaxed);
#endif
#else
        if (base) munmap(base, length);
#endif
    }

    bool prepare(SarFiberMachine &cpu, size_t bytes, SarFiberMachine::Entry entry, void *argument) {
#ifdef PS5_TARGET
        const int32_t rc = pages.allocate_stack(bytes);
        if (rc != 0) {
#if defined(SAR_GAME_GPU)
            host_log_sync("fiber", "Guarded stack allocation failed: bytes=%zu rc=0x%08x",
                          bytes, static_cast<unsigned>(rc));
#endif
            errno = rc == EINVAL ? EINVAL : ENOMEM;
            return false;
        }
        base = pages.data - PS5_KERNEL_DIRECT_ALIGNMENT;
        length = pages.size + 2 * PS5_KERNEL_DIRECT_ALIGNMENT;
#if defined(SAR_GAME_GPU)
        const size_t count = live.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count == 1 || (count % 16) == 0)
            host_log_sync("fiber", "Guarded task stacks active=%zu; new stack=%zu KiB (%s)",
                          count, pages.size >> 10, pages.uses_flexible_memory() ? "flexible" : "direct");
#endif
        return cpu.initialize(reinterpret_cast<char*>(pages.data), pages.size, entry, argument);
#else
        const long page_size = sysconf(_SC_PAGESIZE);
        if (page_size <= 0 || !bytes) { errno = EINVAL; return false; }
        const size_t page = static_cast<size_t>(page_size);
        if (bytes > SIZE_MAX - 3 * page) { errno = EINVAL; return false; }
        const size_t usable = ((bytes + page - 1) / page) * page;
        length = usable + 2 * page;
        void *mapping = mmap(nullptr, length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapping == MAP_FAILED) return false;
        base = mapping;
        auto *stack = static_cast<char *>(base) + page;
        if (mprotect(stack, usable, PROT_READ | PROT_WRITE) != 0) return false;
        return cpu.initialize(stack, usable, entry, argument);
#endif
    }
};

struct SarFiberContext {
    SarFiberMachine cpu;
    BrFlightTimer flight{};
    SarFiberStack stack;
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
    bool parked = true;
    void (*entry)(void *) = nullptr;
    void *argument = nullptr;
    ~SarFiberContext() {
        pthread_cond_destroy(&ready);
        pthread_mutex_destroy(&lock);
    }
};

struct SarFiberWorker {
    SarFiberContext root;
    SarFiberMachine scheduler;
    SarFiberStack stack;
    SarFiberContext *active = nullptr;
    SarFiberContext *next = nullptr;
    void *game_state = nullptr;
    void (*release_state)(void *) = nullptr;
    ~SarFiberWorker() { if (release_state) release_state(game_state); }
};
inline pthread_key_t sar_worker_key;
inline pthread_once_t sar_worker_once = PTHREAD_ONCE_INIT;
inline void sar_make_worker_key() {
    if (pthread_key_create(&sar_worker_key, [](void *p) { delete static_cast<SarFiberWorker *>(p); }))
        std::abort();
}
// A host stack can resume on another pthread. Keep each worker lookup at the
// point of use so the compiler cannot reuse a TLS address from before a switch.
__attribute__((noinline)) inline SarFiberWorker &sar_current_worker() {
    pthread_once(&sar_worker_once, sar_make_worker_key);
    auto *worker = static_cast<SarFiberWorker *>(pthread_getspecific(sar_worker_key));
    if (!worker) {
        worker = new SarFiberWorker;
        if (pthread_setspecific(sar_worker_key, worker)) std::abort();
    }
    return *worker;
}

inline void sar_claim_fiber(SarFiberContext *fiber) {
    pthread_mutex_lock(&fiber->lock);
    while (!fiber->parked)
        pthread_cond_wait(&fiber->ready, &fiber->lock);
    fiber->parked = false;
    pthread_mutex_unlock(&fiber->lock);
}

inline void sar_fiber_scheduler(void *) {
    // This stack always belongs to the same worker, including after a task migrates.
    auto &worker = sar_current_worker();
    for (;;) {
        SarFiberContext *from = worker.active;
        SarFiberContext *to = worker.next;
        if (from->flight.depth) br_flight_park(&from->flight, br_flight_now());
        pthread_mutex_lock(&from->lock);
        from->parked = true;
        pthread_cond_broadcast(&from->ready);
        pthread_mutex_unlock(&from->lock);
        sar_claim_fiber(to);
        worker.active = to;
        if (to->flight.depth) br_flight_resume(&to->flight, br_flight_now());
        worker.scheduler.switch_to(to->cpu);
    }
}

inline bool IsThreadAFiber() { return sar_current_worker().active != nullptr; }
inline void *GetCurrentFiber() { return sar_current_worker().active; }
inline void *ConvertThreadToFiberEx(void *, unsigned) {
    auto &worker = sar_current_worker();
    if (!worker.active) {
        if (!worker.stack.prepare(worker.scheduler, 128u << 10, sar_fiber_scheduler, nullptr))
            return nullptr;
        worker.root.parked = false;
        worker.active = &worker.root;
    }
    return worker.active;
}

inline void sar_fiber_start(void *argument) {
    auto *fiber = static_cast<SarFiberContext *>(argument);
#ifdef SAR_GAME_GPU
    static std::atomic_flag seen = ATOMIC_FLAG_INIT;
    if (!seen.test_and_set(std::memory_order_relaxed))
        host_log_sync("fiber", "First game task entered on its own stack");
#endif
    fiber->entry(fiber->argument);
    sar_fiber_failure("Game task returned without handing off");
}

inline void *CreateFiberEx(size_t, size_t reserve, unsigned, void (*entry)(void *), void *arg) {
    if (!entry) { errno = EINVAL; return nullptr; }
    auto *fiber = new (std::nothrow) SarFiberContext;
    if (!fiber) { errno = ENOMEM; return nullptr; }
    if (!fiber->stack.prepare(fiber->cpu, reserve, sar_fiber_start, fiber)) {
        int saved = errno;
        delete fiber;
        errno = saved;
        return nullptr;
    }
    fiber->entry = entry;
    fiber->argument = arg;
    return fiber;
}
inline void SwitchToFiber(void *target) {
    auto &worker = sar_current_worker();
    auto *to = static_cast<SarFiberContext *>(target);
    if (!worker.active) sar_fiber_failure("Worker has no active task");
    if (!to) sar_fiber_failure("Missing destination task");
    if (worker.active == to) return;
    worker.next = to;
    worker.active->cpu.switch_to(worker.scheduler);
    // The task may now be on another thread. The destination scheduler already
    // selected this context and owns all writes to its worker's active pointer.
}
inline void DeleteFiber(void *handle) {
    auto *fiber = static_cast<SarFiberContext *>(handle);
    if (!fiber || !fiber->stack.base) return;
    if (fiber == GetCurrentFiber()) std::abort();
    sar_claim_fiber(fiber);
    delete fiber;
}
inline unsigned long GetLastError() { return static_cast<unsigned long>(errno); }
inline void *_aligned_malloc(size_t size, size_t alignment) {
    void *p = nullptr;
    return posix_memalign(&p, alignment, size) == 0 ? p : nullptr;
}
inline void _aligned_free(void *p) { std::free(p); }

extern "C" void host_set_guest_pc(uint64_t);
extern "C" int guest_range_committed(uint64_t, uint64_t);
