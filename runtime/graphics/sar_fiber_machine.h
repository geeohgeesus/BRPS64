#pragma once
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#ifdef SAR_FIBER_FCONTEXT
struct SarFiberTransfer {
    void *context;
    void *data;
};
extern "C" void *make_fcontext(void *, size_t, void (*)(SarFiberTransfer));
extern "C" SarFiberTransfer jump_fcontext(void *, void *);
#else
#include <ucontext.h>
#endif

#ifdef SAR_GAME_GPU
extern "C" void host_log_sync(const char *, const char *, ...);
#endif

[[noreturn]] inline void sar_fiber_failure(const char *reason, int error = 0) {
#ifdef SAR_GAME_GPU
    host_log_sync("fiber", "%s (error %d)", reason, error);
#else
    std::fprintf(stderr, "fiber: %s (error %d)\n", reason, error);
#endif
    std::abort();
}

// The scheduler only publishes a task to other workers after its context is saved.
struct SarFiberMachine {
    using Entry = void (*)(void *);
    Entry entry = nullptr;
    void *argument = nullptr;

#ifdef SAR_FIBER_FCONTEXT
    void *saved = nullptr;

    struct Handoff {
        SarFiberMachine *from;
        SarFiberMachine *to;
    };
    static void first_entry(SarFiberTransfer transfer) {
        auto *handoff = static_cast<Handoff *>(transfer.data);
        auto *to = handoff->to;
        handoff->from->saved = transfer.context;
        to->entry(to->argument);
        sar_fiber_failure("Task entry returned");
    }
    bool initialize(char *stack, size_t bytes, Entry fn, void *arg) {
        entry = fn;
        argument = arg;
        saved = make_fcontext(stack + bytes, bytes, first_entry);
        if (!saved) errno = ENOMEM;
        return saved != nullptr;
    }
    void switch_to(SarFiberMachine &to) {
        if (!to.saved) sar_fiber_failure("Destination task has no saved context");
        Handoff handoff{this, &to};
        SarFiberTransfer arrival = jump_fcontext(to.saved, &handoff);
        // This stack can resume on a different worker. Record the context that
        // actually sent control here, as reported by this transfer.
        static_cast<Handoff *>(arrival.data)->from->saved = arrival.context;
    }
#else
    ucontext_t saved{};

    static void first_entry(unsigned low, unsigned high) {
        auto *to = reinterpret_cast<SarFiberMachine *>((uint64_t(high) << 32) | low);
        to->entry(to->argument);
        sar_fiber_failure("Task entry returned");
    }
    bool initialize(char *stack, size_t bytes, Entry fn, void *arg) {
        if (getcontext(&saved) != 0) return false;
        entry = fn;
        argument = arg;
        saved.uc_link = nullptr;
        saved.uc_stack.ss_sp = stack;
        saved.uc_stack.ss_size = bytes;
        saved.uc_stack.ss_flags = 0;
        const auto address = uint64_t(reinterpret_cast<uintptr_t>(this));
        makecontext(&saved, reinterpret_cast<void (*)()>(first_entry), 2,
                    unsigned(address), unsigned(address >> 32));
        return true;
    }
    void switch_to(SarFiberMachine &to) {
        if (swapcontext(&saved, &to.saved) != 0) sar_fiber_failure("swapcontext failed", errno);
    }
#endif
};
