#include "ps5host_internal.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#ifdef PS5_TARGET
#include <ps5platform/kernel.h>
#endif

#define REGIONS 32
#define THREADS 16
#define NAME_LEN 32

struct region {
    uint64_t base;
    uint64_t size;
    char name[NAME_LEN];
    int used;
};

struct thread_slot {
    atomic_uint used;
    atomic_uint_fast64_t pc;
    char name[NAME_LEN];
};

static struct region g_regions[REGIONS];
static atomic_uint g_region_seq;
static struct thread_slot g_threads[THREADS];
// A fault handler needs the location of the thread that faulted. Publishing
// every worker's every call to a single cache line also serializes unrelated
// game jobs. Keep exact positions per thread and sample the global fallback.
typedef struct {
    atomic_uint_fast64_t pc;
    unsigned publications;
    void *worker;
} GuestThread;
static _Thread_local GuestThread guest_thread;
static _Alignas(64) atomic_uint_fast64_t g_guest_pc;
static atomic_uint_fast64_t g_frame;
static atomic_int g_fps_milli;

void host_bind_guest_worker(void *worker) {
    guest_thread.worker = worker;
}

void *host_guest_worker(void) {
    return guest_thread.worker;
}

void *host_record_guest_pc(uint64_t pc) {
    GuestThread *thread = &guest_thread;
    atomic_store_explicit(&thread->pc, pc, memory_order_relaxed);
    if (!(thread->publications++ & 255u) || !pc)
        atomic_store_explicit(&g_guest_pc, pc, memory_order_relaxed);
    return thread->worker;
}

void host_set_guest_pc(uint64_t pc) {
    (void)host_record_guest_pc(pc);
}

uint64_t host_guest_pc(void) {
    uint64_t pc = atomic_load_explicit(&guest_thread.pc, memory_order_relaxed);
    return pc ? pc : atomic_load_explicit(&g_guest_pc, memory_order_relaxed);
}

void host_frame_tick(void) {
    static uint64_t last_ns;
    static uint64_t last_frame;
    struct timespec ts;
    uint64_t now;
    uint64_t frame;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    frame = atomic_fetch_add_explicit(&g_frame, 1, memory_order_relaxed) + 1;
    if (last_ns != 0 && now - last_ns >= 500000000ull) {
        uint64_t df = frame - last_frame;
        uint64_t dt = now - last_ns;
        int milli = dt ? (int)((df * 1000000000ull) / dt) : 0;
        atomic_store_explicit(&g_fps_milli, milli, memory_order_relaxed);
        last_ns = now;
        last_frame = frame;
    } else if (last_ns == 0) {
        last_ns = now;
        last_frame = frame;
    }
}

uint64_t host_frame_count(void) {
    return atomic_load_explicit(&g_frame, memory_order_relaxed);
}

int host_fps_milli(void) {
    return atomic_load_explicit(&g_fps_milli, memory_order_relaxed);
}

void host_thread_set(int slot, uint64_t guest_pc, const char *name) {
    if (slot < 0 || slot >= THREADS) {
        return;
    }
    if (name) {
        snprintf(g_threads[slot].name, NAME_LEN, "%s", name);
    } else {
        g_threads[slot].name[0] = '\0';
    }
    atomic_store_explicit(&g_threads[slot].pc, guest_pc, memory_order_relaxed);
    atomic_store_explicit(&g_threads[slot].used, 1, memory_order_release);
}

int host_thread_count(void) {
    int n = 0;
    int i;
    for (i = 0; i < THREADS; i++) {
        if (atomic_load_explicit(&g_threads[i].used, memory_order_acquire)) {
            n++;
        }
    }
    return n;
}

int host_thread_at(int slot, uint64_t *pc, char *name, size_t name_cap) {
    if (slot < 0 || slot >= THREADS) {
        return 0;
    }
    if (!atomic_load_explicit(&g_threads[slot].used, memory_order_acquire)) {
        return 0;
    }
    if (pc) {
        *pc = atomic_load_explicit(&g_threads[slot].pc, memory_order_relaxed);
    }
    if (name && name_cap) {
        snprintf(name, name_cap, "%s", g_threads[slot].name);
    }
    return 1;
}

void host_register_region(uint64_t base, uint64_t size, const char *name) {
    int i;
    if (size == 0 || base + size < base) {
        return;
    }
    atomic_fetch_add_explicit(&g_region_seq, 1, memory_order_release);
    for (i = 0; i < REGIONS; i++) {
        if (g_regions[i].used && g_regions[i].base == base) {
            g_regions[i].size = size;
            snprintf(g_regions[i].name, NAME_LEN, "%s", name ? name : "");
            atomic_fetch_add_explicit(&g_region_seq, 1, memory_order_release);
            return;
        }
    }
    for (i = 0; i < REGIONS; i++) {
        if (!g_regions[i].used) {
            g_regions[i].base = base;
            g_regions[i].size = size;
            snprintf(g_regions[i].name, NAME_LEN, "%s", name ? name : "");
            g_regions[i].used = 1;
            break;
        }
    }
    atomic_fetch_add_explicit(&g_region_seq, 1, memory_order_release);
}

static int snapshot_regions(struct region *out, int *count) {
    uint32_t s1;
    uint32_t s2;
    int spins = 0;
    do {
        int n = 0;
        int i;
        s1 = atomic_load_explicit(&g_region_seq, memory_order_acquire);
        if (s1 & 1u) {
            if (++spins > 1000) {
                *count = 0;
                return 0;
            }
            continue;
        }
        for (i = 0; i < REGIONS; i++) {
            if (g_regions[i].used) {
                out[n++] = g_regions[i];
            }
        }
        s2 = atomic_load_explicit(&g_region_seq, memory_order_acquire);
        if (s1 == s2) {
            *count = n;
            return 1;
        }
    } while (spins++ < 1000);
    *count = 0;
    return 0;
}

int host_region_contains(uint64_t addr, uint32_t len) {
    struct region regs[REGIONS];
    int n = 0;
    int i;
    if (len == 0 || addr + len < addr) {
        return 0;
    }
    if (!snapshot_regions(regs, &n)) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        uint64_t b = regs[i].base;
        uint64_t e = regs[i].size;
        if (addr >= b && addr + len <= b + e) {
            return 1;
        }
    }
    return 0;
}

int host_region_count(void) {
    struct region regs[REGIONS];
    int n = 0;
    snapshot_regions(regs, &n);
    return n;
}

int host_region_at(int index, uint64_t *base, uint64_t *size, char *name, size_t name_cap) {
    struct region regs[REGIONS];
    int n = 0;
    if (!snapshot_regions(regs, &n) || index < 0 || index >= n) {
        return 0;
    }
    if (base) {
        *base = regs[index].base;
    }
    if (size) {
        *size = regs[index].size;
    }
    if (name && name_cap) {
        snprintf(name, name_cap, "%s", regs[index].name);
    }
    return 1;
}

static int pages_readable(uint64_t addr, uint32_t len) {
#ifdef PS5_TARGET
    void *start = NULL;
    void *end = NULL;
    uint32_t prot = 0;
    uintptr_t a = (uintptr_t)addr;
    if (sceKernelQueryMemoryProtection((void *)a, &start, &end, &prot) != 0) {
        return 0;
    }
    if ((prot & PS5_KERNEL_PROT_CPU_READ) == 0) {
        return 0;
    }
    if (a < (uintptr_t)start) {
        return 0;
    }
    if ((uintptr_t)end < a || (uintptr_t)end - a < len) {
        return 0;
    }
    return 1;
#else
    FILE *fp;
    char line[256];
    int ok = 0;
    fp = fopen("/proc/self/maps", "r");
    if (!fp) {
        return 0;
    }
    while (fgets(line, sizeof line, fp)) {
        unsigned long start = 0;
        unsigned long end = 0;
        char perms[8];
        if (sscanf(line, "%lx-%lx %7s", &start, &end, perms) != 3) {
            continue;
        }
        if (perms[0] != 'r') {
            continue;
        }
        if (addr >= start && addr + len <= end) {
            ok = 1;
            break;
        }
    }
    fclose(fp);
    return ok;
#endif
}

int host_copy_memory(uint64_t addr, void *dst, uint32_t len) {
    if (!dst || len == 0 || len > 4096) {
        return -1;
    }
    if (!host_region_contains(addr, len)) {
        return -1;
    }
    if (!pages_readable(addr, len)) {
        return -1;
    }
    return host_guarded_memcpy(dst, (const void *)(uintptr_t)addr, len);
}
