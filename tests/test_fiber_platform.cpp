#include "sar_fiber_platform.h"
#include "sar_parked_tasks.h"
#include <array>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <cfenv>
#include <thread>

struct Migration {
    void *task = nullptr;
    void *root[2]{};
    std::atomic<unsigned> phase{0};
    std::atomic<unsigned> entries{0};
    std::atomic<unsigned> errors{0};
};

static pthread_key_t worker_id;

static unsigned worker_number() {
    return unsigned(reinterpret_cast<uintptr_t>(pthread_getspecific(worker_id)));
}

static void check(Migration &m, bool ok) {
    if (!ok) m.errors.fetch_add(1);
}

static void run_task(void *argument) {
    auto &m = *static_cast<Migration *>(argument);
    if (m.entries.fetch_add(1) != 0) std::abort();
    check(m, worker_number() == 1 && GetCurrentFiber() == m.task);
    check(m, std::fesetround(FE_TOWARDZERO) == 0);
    auto *timer = &sar_current_worker().active->flight;
    br_flight_begin(timer, br_flight_now());
    volatile unsigned stack_value = 73;
    m.phase.store(1, std::memory_order_release);
    while (m.phase.load(std::memory_order_acquire) != 2) std::this_thread::yield();
    SwitchToFiber(m.root[0]);
    check(m, worker_number() == 2 && GetCurrentFiber() == m.task && stack_value == 73);
    check(m, std::fegetround() == FE_TOWARDZERO);
    check(m, &sar_current_worker().active->flight == timer && timer->depth == 1);
    check(m, timer->stack[0].paused > 0 && !timer->parked_at);
    ++stack_value;
    m.phase.store(3, std::memory_order_release);
    SwitchToFiber(m.root[1]);
    check(m, worker_number() == 1 && GetCurrentFiber() == m.task && stack_value == 74);
    check(m, std::fegetround() == FE_TOWARDZERO);
    uint64_t active=0, parked=0;
    check(m, &sar_current_worker().active->flight == timer);
    check(m, br_flight_end(timer, br_flight_now(), &active, &parked) && parked && !timer->depth);
    m.phase.store(5, std::memory_order_release);
    SwitchToFiber(m.root[0]);
    std::abort();
}

struct BriefingTask {
    void *fiber = nullptr;
    void *root = nullptr;
    unsigned id = 0;
    bool resumed = false;
};

static void briefing_job(void *argument) {
    auto &task = *static_cast<BriefingTask *>(argument);
    volatile unsigned char stack_bytes[128u << 10];
    for (size_t i = 0; i < sizeof(stack_bytes); i += 4096)
        stack_bytes[i] = static_cast<unsigned char>(task.id + i / 4096);
    SwitchToFiber(task.root);
    for (size_t i = 0; i < sizeof(stack_bytes); i += 4096)
        if (stack_bytes[i] != static_cast<unsigned char>(task.id + i / 4096)) std::abort();
    task.resumed = true;
    SwitchToFiber(task.root);
    std::abort();
}

static int test_briefing_burst() {
    void *root = ConvertThreadToFiberEx(nullptr, 0);
    if (!root) return 4;
    std::array<BriefingTask, 192> tasks{};
    // These jobs yield from a common return PC. The scheduler copies the saved
    // references before reusing its eight publication slots for the next jobs.
    std::array<sar_tasks::Frame, 192> frames{};
    sar_tasks::Parked<BriefingTask> parked;
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned i = 0; i < tasks.size(); ++i) {
            auto &task = tasks[i];
            task = {nullptr, root, i + pass, false};
            task.fiber = CreateFiberEx(64u << 10, sar_game_task_stack_bytes, 0, briefing_job, &task);
            if (!task.fiber) {
                std::fprintf(stderr, "Only %u of %zu briefing tasks fit\n", i, tasks.size());
                return 5;
            }
            SwitchToFiber(task.fiber);
            auto &frame = frames[i];
            frame[1] = 0x1000;
            frame[18] = reinterpret_cast<uintptr_t>(&task);
            parked.save(0x2000 + 8 * (i % 8), 0x8000 + 0x100 * i, frame, &task);
        }
        for (unsigned i = 0; i < tasks.size(); ++i) {
            const uint64_t copy = 0x10000 + 8 * i;
            auto resume = parked.take(copy, 0x8000 + 0x100 * i, frames[i]);
            if (resume.task != &tasks[i]) return 6;
            if (i + 8 < tasks.size() && resume.match != sar_tasks::Match::recovered) return 7;
            SwitchToFiber(resume.task->fiber);
            if (!resume.task->resumed) return 8;
            DeleteFiber(resume.task->fiber);
        }
        if (parked.size()) return 9;
    }
    std::puts("Two waves of 192 tasks resumed from copied slots with their stack contents intact");
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && std::strcmp(argv[1], "--briefing") == 0) return test_briefing_burst();
    if (pthread_key_create(&worker_id, nullptr)) return 1;
    for (int pass = 0; pass < 48; ++pass) {
        Migration m;
        m.task = CreateFiberEx(0, 256u << 10, 0, run_task, &m);
        if (!m.task) return 2;
        std::thread a([&] {
            pthread_setspecific(worker_id, reinterpret_cast<void *>(1));
            check(m, std::fesetround(FE_DOWNWARD) == 0);
            m.root[0] = ConvertThreadToFiberEx(nullptr, 0);
            SwitchToFiber(m.task);
            check(m, GetCurrentFiber() == m.root[0]);
            check(m, std::fegetround() == FE_DOWNWARD);
            while (m.phase.load(std::memory_order_acquire) != 4) std::this_thread::yield();
            SwitchToFiber(m.task);
            check(m, GetCurrentFiber() == m.root[0]);
            check(m, std::fegetround() == FE_DOWNWARD);
        });
        std::thread b([&] {
            pthread_setspecific(worker_id, reinterpret_cast<void *>(2));
            check(m, std::fesetround(FE_UPWARD) == 0);
            m.root[1] = ConvertThreadToFiberEx(nullptr, 0);
            while (m.phase.load(std::memory_order_acquire) != 1) std::this_thread::yield();
            m.phase.store(2, std::memory_order_release);
            SwitchToFiber(m.task);
            check(m, GetCurrentFiber() == m.root[1] && m.phase.load() == 3);
            check(m, std::fegetround() == FE_UPWARD);
            m.phase.store(4, std::memory_order_release);
        });
        a.join();
        b.join();
        DeleteFiber(m.task);
        if (m.entries.load() != 1 || m.errors.load() || m.phase.load() != 5) return 3;
    }
    pthread_key_delete(worker_id);
    std::puts("48 cross-thread task migrations preserved stack values and worker identity");
    return 0;
}
