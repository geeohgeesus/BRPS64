#define _POSIX_C_SOURCE 200809L
#include "runtime.h"
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

void svc_dispatch(CPUState *ctx, uint32_t imm, uint64_t pc);

static const uint32_t waiters_bit = 0x40000000u;
static const uint32_t timed_out = 1u | (117u << 9);

typedef struct Waiter {
    uint64_t mutex;
    uint64_t key;
    int64_t timeout_ns;
    uint32_t started;
    uint32_t finished;
    uint32_t tag;
    uint32_t owner_after_wait;
    uint32_t result;
    int64_t elapsed_ns;
} Waiter;

static uint32_t word(uint64_t addr) {
    return __atomic_load_n((uint32_t *)guest_ptr(addr), __ATOMIC_SEQ_CST);
}

static void set_word(uint64_t addr, uint32_t value) {
    __atomic_store_n((uint32_t *)guest_ptr(addr), value, __ATOMIC_SEQ_CST);
}

static uint32_t call(uint32_t svc, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    CPUState ctx = {0};
    ctx.x[0] = a;
    ctx.x[1] = b;
    ctx.x[2] = c;
    ctx.x[3] = d;
    svc_dispatch(&ctx, svc, 0);
    return (uint32_t)ctx.x[0];
}

static int64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}

static void *wait_on_key(void *arg) {
    Waiter *w = arg;
    w->tag = svc_create_main_thread();
    set_word(w->mutex, w->tag);
    __atomic_store_n(&w->started, 1, __ATOMIC_RELEASE);
    int64_t start = now_ns();
    w->result = call(0x1C, w->mutex, w->key, w->tag, (uint64_t)w->timeout_ns);
    w->elapsed_ns = now_ns() - start;
    w->owner_after_wait = word(w->mutex);
    if (w->result == 0 && (w->owner_after_wait & ~waiters_bit) == w->tag) {
        call(0x1B, w->mutex, 0, 0, 0);
    }
    __atomic_store_n(&w->finished, 1, __ATOMIC_RELEASE);
    return NULL;
}

static int start_waiter(Waiter *w, pthread_t *thread) {
    const struct timespec pause = {0, 1000000};
    const int64_t deadline = now_ns() + 2000000000LL;
    if (pthread_create(thread, NULL, wait_on_key, w)) return 0;
    do {
        if (__atomic_load_n(&w->started, __ATOMIC_ACQUIRE) && word(w->key) == 1 && word(w->mutex) == 0) return 1;
        nanosleep(&pause, NULL);
    } while (now_ns() < deadline);
    return 0;
}

static int test_address_waits(uint64_t addr);
static int await_value(uint32_t *word, uint32_t expected, int64_t timeout);

static int test_key_priority(uint64_t m, uint64_t key, uint32_t owner, int transfer_both) {
    Waiter first = {.mutex = m, .key = key, .timeout_ns = 1500000000};
    Waiter urgent = first;
    pthread_t ta, tb;
    if (!start_waiter(&first, &ta)) return 35;
    if (!start_waiter(&urgent, &tb)) { pthread_join(ta, NULL); return 35; }
    call(0x0D, first.tag, 44, 0, 0);
    call(0x0D, urgent.tag, 12, 0, 0);
    set_word(m, owner);
    call(0x1D, key, transfer_both ? 2 : 1, 0, 0);
    call(0x1B, m, 0, 0, 0);
    int picked = await_value(&urgent.finished, 1, 250000000);
    if (!transfer_both) call(0x1D, key, 1, 0, 0);
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);
    if (transfer_both) picked = (urgent.owner_after_wait & waiters_bit) != 0;
    if (!picked || first.result || urgent.result) {
        fprintf(stderr, "worker priority handoff failed: transfer_both=%d first=%x urgent=%x\n",
                transfer_both, first.owner_after_wait, urgent.owner_after_wait);
        return 35;
    }
    return 0;
}

int test_thread_waits(uint64_t base) {
    static Waiter a, b, timed;
    pthread_t ta, tb, tt;
    uint32_t owner = svc_create_main_thread();
    uint64_t m = base, key = base + 4, other = base + 8;
    a = (Waiter){.mutex = m, .key = key, .timeout_ns = -1};
    b = a;
    timed = (Waiter){.mutex = m, .key = key, .timeout_ns = 200000000};
    set_word(m, 0);
    set_word(key, 0);
    set_word(other, 0);
    if (!start_waiter(&a, &ta) || !start_waiter(&b, &tb)) return 1;
    set_word(m, owner);
    call(0x1D, key, 1, 0, 0);
    if (word(key) != 1 || word(m) != (owner | waiters_bit)) return 2;
    call(0x1D, key, 1, 0, 0);
    if (word(key) != 0 || word(m) != (owner | waiters_bit)) return 3;
    if (__atomic_load_n(&a.finished, __ATOMIC_ACQUIRE) || __atomic_load_n(&b.finished, __ATOMIC_ACQUIRE)) return 4;
    call(0x1B, m, 0, 0, 0);
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);
    if (a.result || b.result || (a.owner_after_wait & ~waiters_bit) != a.tag ||
        (b.owner_after_wait & ~waiters_bit) != b.tag || !((a.owner_after_wait ^ b.owner_after_wait) & waiters_bit) ||
        word(m) != 0) return 5;

    if (!start_waiter(&timed, &tt)) return 6;
    /* An unrelated broadcast must preserve this waiter's original deadline. */
    call(0x1D, other, 1, 0, 0);
    pthread_join(tt, NULL);
    if (timed.result != timed_out || timed.elapsed_ns < 160000000LL || word(key) != 0) return 7;
    if (test_key_priority(m, key, owner, 0) || test_key_priority(m, key, owner, 1)) return 35;
    return test_address_waits(base + 16);
}

typedef struct AddressWaiter {
    uint64_t addr;
    uint32_t handle;
    int64_t timeout;
    uint32_t result;
    uint32_t finished;
    int64_t elapsed;
} AddressWaiter;

static void *wait_on_address(void *arg) {
    AddressWaiter *w = arg;
    __atomic_store_n(&w->handle, svc_create_main_thread(), __ATOMIC_RELEASE);
    int64_t start = now_ns();
    w->result = call(0x34, w->addr, 1, 1, (uint64_t)w->timeout);
    w->elapsed = now_ns() - start;
    __atomic_store_n(&w->finished, 1, __ATOMIC_RELEASE);
    return NULL;
}

static int await_value(uint32_t *word, uint32_t expected, int64_t timeout) {
    const int64_t until = now_ns() + timeout;
    const struct timespec tick = {0, 1000000};
    do {
        if (__atomic_load_n(word, __ATOMIC_ACQUIRE) == expected) return 1;
        nanosleep(&tick, NULL);
    } while (now_ns() < until);
    return 0;
}

typedef struct QueuedWorker {
    uint64_t address;
    uint32_t priority, ready, enter, finished, result;
} QueuedWorker;

static void *queued_worker(void *argument) {
    QueuedWorker *worker = argument;
    const uint32_t handle = svc_create_main_thread();
    call(0x0d, handle, worker->priority, 0, 0);
    __atomic_store_n(&worker->ready, 1, __ATOMIC_RELEASE);
    if (await_value(&worker->enter, 1, 2000000000LL))
        worker->result = call(0x34, worker->address, 1, 1, 2000000000LL);
    __atomic_store_n(&worker->finished, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* Allocate in a known order, then separately control when each thread parks.
 * A one-thread signal selects priority first and arrival order for a tie. */
static int test_address_wake_order(uint64_t addr, int different_priorities) {
    QueuedWorker worker[2] = {{.address = addr, .priority = 44},
                              {.address = addr, .priority = different_priorities ? 32u : 44u}};
    pthread_t threads[2];
    int created = 0, ready = 1;
    set_word(addr, 0);
    for (int i = 0; i < 2; ++i) {
        if (pthread_create(&threads[i], NULL, queued_worker, &worker[i])) { ready = 0; break; }
        ++created;
        if (!await_value(&worker[i].ready, 1, 1000000000LL)) { ready = 0; break; }
    }
    for (int i = 0; ready && i < 2; ++i) {
        const int next = different_priorities ? i : 1 - i;
        __atomic_store_n(&worker[next].enter, 1, __ATOMIC_RELEASE);
        ready = await_value((uint32_t *)guest_ptr(addr), UINT32_MAX - (unsigned)i, 1000000000LL);
    }
    int ordered = 0, counter_ok = 0;
    if (ready && !call(0x35, addr, 0, 0, 1)) {
        ordered = await_value(&worker[1].finished, 1, 250000000LL) &&
                  !__atomic_load_n(&worker[0].finished, __ATOMIC_ACQUIRE);
        const uint32_t value = word(addr);
        const int count = different_priorities ? -1 : 0;
        counter_ok = !call(0x35, addr, 2, value, (uint64_t)(int64_t)count) &&
                     word(addr) == value - 1u;
    }
    for (int i = 0; i < created; ++i)
        __atomic_store_n(&worker[i].enter, 1, __ATOMIC_RELEASE);
    call(0x35, addr, 0, 0, 0);
    for (int i = 0; i < created; ++i) pthread_join(threads[i], NULL);
    if (!ready || worker[0].result || worker[1].result || !ordered || !counter_ok) {
        fprintf(stderr, "address wake priorities=%d ready=%d chosen=%d broadcast_value=%d\n",
                different_priorities, ready, ordered, counter_ok);
        return 34;
    }
    return 0;
}

typedef struct EventNoise {
    uint32_t unrelated, wanted;
    uint32_t started;
} EventNoise;

static void *signal_events(void *arg) {
    EventNoise *noise = arg;
    const struct timespec tick = {0, 5000000};
    __atomic_store_n(&noise->started, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 24; ++i) {
        nanosleep(&tick, NULL);
        call(0x11, noise->unrelated, 0, 0, 0);
    }
    call(0x11, noise->wanted, 0, 0, 0);
    return NULL;
}

static uint32_t make_event(uint32_t *write_handle) {
    CPUState c = {0};
    svc_dispatch(&c, 0x45, 0);
    *write_handle = (uint32_t)c.x[1];
    return c.x[0] == 0 ? (uint32_t)c.x[2] : 0;
}

/* Let both real waiters wake, then let the producer finish resetting the
 * events before either waiter reacquires the runtime lock. */
int __real_pthread_cond_timedwait(pthread_cond_t *, pthread_mutex_t *, const struct timespec *);
typedef struct Pulse {
    uint32_t waiting, reset;
} Pulse;
static _Thread_local Pulse *pulse_wait;

int __wrap_pthread_cond_timedwait(pthread_cond_t *cv, pthread_mutex_t *lock,
                                  const struct timespec *deadline) {
    Pulse *pulse = pulse_wait;
    if (!pulse) return __real_pthread_cond_timedwait(cv, lock, deadline);
    pulse_wait = NULL;
    __atomic_add_fetch(&pulse->waiting, 1, __ATOMIC_RELEASE);
    int rc = __real_pthread_cond_timedwait(cv, lock, deadline);
    pthread_mutex_unlock(lock);
    await_value(&pulse->reset, 1, 2000000000LL);
    pthread_mutex_lock(lock);
    return rc;
}

typedef struct PulseReader {
    Pulse *pulse;
    CPUState cpu;
} PulseReader;

static void *wait_for_pulse(void *arg) {
    PulseReader *reader = arg;
    pulse_wait = reader->pulse;
    svc_dispatch(&reader->cpu, 0x18, 0);
    return NULL;
}

static int test_event_pulse(uint64_t addr, uint32_t first_write, uint32_t second_write) {
    Pulse pulse = {0};
    PulseReader readers[2] = {{.pulse = &pulse}, {.pulse = &pulse}};
    pthread_t threads[2];
    int count = 0;
    for (; count < 2; ++count) {
        CPUState *c = &readers[count].cpu;
        c->x[1] = addr; c->x[2] = 2; c->x[3] = 500000000;
        if (pthread_create(&threads[count], NULL, wait_for_pulse, &readers[count])) break;
    }
    int ready = count == 2 && await_value(&pulse.waiting, 2, 2000000000LL);
    /* The first delivered event is at index 1. A second event at index 0
     * must not replace either waiter's completed result. */
    call(0x11, first_write, 0, 0, 0);
    call(0x12, first_write, 0, 0, 0);
    call(0x11, second_write, 0, 0, 0);
    call(0x12, second_write, 0, 0, 0);
    __atomic_store_n(&pulse.reset, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < count; ++i) pthread_join(threads[i], NULL);
    if (!ready) return 31;
    for (int i = 0; i < count; ++i)
        if (readers[i].cpu.x[0] || readers[i].cpu.x[1] != 1) return 32;
    return call(0x18, 0, addr, 2, 0) == timed_out ? 0 : 33;
}

static int test_event_waits(uint64_t addr) {
    uint32_t other_write, wanted_write, quiet_write;
    uint32_t other = make_event(&other_write);
    uint32_t wanted = make_event(&wanted_write);
    uint32_t quiet = make_event(&quiet_write);
    if (!other || !wanted || !quiet) return 22;
    set_word(addr, quiet);
    set_word(addr + 4, wanted);
    EventNoise noise = {.unrelated = other_write, .wanted = wanted_write};
    pthread_t worker;
    if (pthread_create(&worker, NULL, signal_events, &noise)) return 23;
    if (!await_value(&noise.started, 1, 2000000000LL)) return 24;
    CPUState c = {0};
    c.x[1] = addr; c.x[2] = 2; c.x[3] = 1000000000;
    svc_dispatch(&c, 0x18, 0);
    pthread_join(worker, NULL);
    if (c.x[0] || c.x[1] != 1) return 25;

    call(0x19, svc_create_main_thread(), 0, 0, 0);
    c = (CPUState){0};
    c.x[1] = addr; c.x[2] = 2;
    svc_dispatch(&c, 0x18, 0);
    if (c.x[0] != (1u | (118u << 9)) || c.x[1] != UINT64_MAX) return 26;
    c.x[1] = addr;
    svc_dispatch(&c, 0x18, 0);
    if (c.x[0] || c.x[1] != 1) return 27;
    if (call(0x18, 0, UINT64_MAX, 0, 0) != timed_out) return 28;

    call(0x12, wanted_write, 0, 0, 0);
    int pulse_result = test_event_pulse(addr, wanted_write, quiet_write);

    const uint32_t close_handles[] = {other, other_write, wanted, wanted_write, quiet, quiet_write};
    for (size_t i = 0; i < sizeof(close_handles) / sizeof(close_handles[0]); ++i) {
        call(0x16, close_handles[i], 0, 0, 0);
    }
    return pulse_result;
}

enum { RAPID_PASSES = 2000 };
typedef struct {
    uint64_t addr;
    unsigned completed;
} RapidHandoff;

static void *rapid_waiter(void *arg) {
    RapidHandoff *pass = arg;
    svc_create_main_thread();
    for (unsigned i = 0; i < RAPID_PASSES; ++i) {
        if (call(0x34, pass->addr, 1, 1, 1000000000LL)) break;
        ++pass->completed;
    }
    return NULL;
}

static int test_rapid_handoffs(uint64_t addr) {
    RapidHandoff pass = {.addr = addr};
    pthread_t thread;
    set_word(addr, 0);
    const int64_t start = now_ns();
    const int64_t deadline = start + 5000000000LL;
    if (pthread_create(&thread, NULL, rapid_waiter, &pass)) return 40;
    // The decrement identifies a queued wait. Wake it immediately, including
    // during the transition from polling to sleeping. Each wake restores 0.
    unsigned sent = 0;
    while (sent < RAPID_PASSES && now_ns() < deadline) {
        if (word(addr) != UINT32_MAX) continue;
        if (call(0x35, addr, 1, UINT32_MAX, 1)) break;
        ++sent;
    }
    pthread_join(thread, NULL);
    if (sent != RAPID_PASSES || pass.completed != sent || word(addr)) return 41;
    fprintf(stderr, "Rapid handoff mean %.3f us\n", (now_ns() - start) / (1000.0 * sent));
    return 0;
}

static int test_address_waits(uint64_t addr) {
    static AddressWaiter finite, signalled, cancelled;
    static const uint32_t bad_state = 1u | (125u << 9);
    static const uint32_t bad_addr = 1u | (102u << 9);
    pthread_t thread;
    set_word(addr, 0);
    finite = (AddressWaiter){.addr = addr, .timeout = 250000000};
    if (pthread_create(&thread, NULL, wait_on_address, &finite)) return 8;
    /* The decrement marks queue entry. Signalling an unrelated address must preserve the deadline. */
    if (!await_value((uint32_t *)guest_ptr(addr), UINT32_MAX, 2000000000LL)) return 9;
    call(0x1D, addr + 8, 1, 0, 0);
    if (!await_value(&finite.finished, 1, 1500000000LL)) return 10;
    pthread_join(thread, NULL);
    if (finite.result != timed_out || finite.elapsed < 200000000LL) return 11;

    set_word(addr, 0);
    signalled = (AddressWaiter){.addr = addr, .timeout = -1};
    if (pthread_create(&thread, NULL, wait_on_address, &signalled)) return 12;
    if (!await_value((uint32_t *)guest_ptr(addr), UINT32_MAX, 2000000000LL)) return 13;
    if (call(0x35, addr, 2, UINT32_MAX, 1) || word(addr) != UINT32_MAX - 1u) return 14;
    if (!await_value(&signalled.finished, 1, 1500000000LL)) return 15;
    pthread_join(thread, NULL);
    if (signalled.result) return 16;
    if (call(0x35, addr, 2, UINT32_MAX - 1u, 1) || word(addr) != UINT32_MAX) return 17;
    if (call(0x35, addr, 1, 0, 1) != bad_state || word(addr) != UINT32_MAX) return 18;

    set_word(addr, 1);
    set_word(addr + 4, 2);
    if (call(0x34, addr, 3, 0x200000001ULL, 0) != timed_out) return 19;
    if (call(0x34, addr, 3, 0x100000001ULL, 0) != bad_state) return 20;
    if (call(0x34, addr + 4, 3, 0, 0) != bad_addr) return 21;
    set_word(addr, 0);
    cancelled = (AddressWaiter){.addr = addr, .timeout = -1};
    if (pthread_create(&thread, NULL, wait_on_address, &cancelled)) return 35;
    if (!await_value((uint32_t *)guest_ptr(addr), UINT32_MAX, 2000000000LL)) return 36;
    if (call(0x19, __atomic_load_n(&cancelled.handle, __ATOMIC_ACQUIRE), 0, 0, 0)) return 37;
    if (!await_value(&cancelled.finished, 1, 1500000000LL)) return 38;
    pthread_join(thread, NULL);
    if (cancelled.result != (1u | (118u << 9))) return 39;

    const int fifo = test_address_wake_order(addr, 0);
    const int priority = test_address_wake_order(addr, 1);
    if (fifo || priority) return 34;
    const int rapid = test_rapid_handoffs(addr);
    if (rapid) return rapid;
    return test_event_waits(addr + 32);
}
