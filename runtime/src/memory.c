#include "runtime.h"
#include "ps5host.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef PS5_TARGET
#include <ps5platform/kernel.h>
#else
#include <sys/mman.h>
#include <errno.h>
#include <unistd.h>
#endif

#define AS_BASE 0x7000000000ull
#define HEAP_BASE 0x7200000000ull
#define DMEM_NOMINAL (12ull << 30)
#define HOST_RESERVE (2ull << 30)
#define PAGE 0x1000ull
#define GRANULE 0x10000ull
#define MAX_VIRTUAL_SPAN (36ull << 30)

uint64_t guest_host_delta = 0;

static uint64_t g_span;
static uint64_t g_alias, g_alias_size;
static uint64_t g_budget;
static uint64_t g_heap;
static _Atomic uint64_t g_committed;
static int g_fixed;
static int g_ready;
static void *g_host;

#define RANGES 8192
static struct {
    uint64_t a, b;
    uint32_t state;
    uint32_t perm;
    uint32_t attr;
    char tag[24];
} g_ranges[RANGES];
static int g_range_n;

static uint64_t align_up(uint64_t v, uint64_t a) {
    return (v + a - 1ull) & ~(a - 1ull);
}

static uint64_t env_u64(const char *name, uint64_t fallback) {
    const char *e = getenv(name);
    if (!e || !*e) {
        return fallback;
    }
    return strtoull(e, NULL, 0);
}

/* The graphics thread can query these 64 KiB host pages while the game maps
 * a pool. Guest-visible regions are tracked separately at 4 KiB precision. */
static _Atomic uint64_t g_host_pages[MAX_VIRTUAL_SPAN / GRANULE / 64];
static pthread_mutex_t g_commit_lock = PTHREAD_MUTEX_INITIALIZER;
/* Only full host pages allocated by MapPhysicalMemory can be returned. A
 * different kind of mapping sharing a granule keeps its original backing. */
static uint64_t g_physical_pages[MAX_VIRTUAL_SPAN / GRANULE];
/* A game unmap may arrive while graphics commands still refer to its pages. */
static uint64_t pending_release[MAX_VIRTUAL_SPAN / GRANULE / 64];
static _Atomic unsigned pending_count;

static void cancel_pending_page(uint64_t page) {
    uint64_t *word = &pending_release[page / 64];
    const uint64_t bit = UINT64_C(1) << (page % 64);
    if (*word & bit) {
        *word &= ~bit;
        atomic_fetch_sub_explicit(&pending_count, 1, memory_order_relaxed);
    }
}

int guest_has_pending_releases(void) {
    return atomic_load_explicit(&pending_count, memory_order_relaxed) != 0;
}

static int page_committed(uint64_t page) {
    uint64_t word = atomic_load_explicit(&g_host_pages[page / 64], memory_order_acquire);
    return (word >> (page % 64)) & 1u;
}

int guest_range_committed(uint64_t guest, uint64_t size) {
    if (!size || guest < AS_BASE || guest - AS_BASE >= g_span ||
        size > g_span - (guest - AS_BASE)) return 0;
    uint64_t first = (guest - AS_BASE) / GRANULE;
    uint64_t last = (guest - AS_BASE + size - 1) / GRANULE;
    for (uint64_t i = first / 64; i <= last / 64; ++i) {
        uint64_t mask = UINT64_MAX;
        if (i == first / 64) mask <<= first % 64;
        if (i == last / 64) mask &= UINT64_MAX >> (63 - last % 64);
        if ((atomic_load_explicit(&g_host_pages[i], memory_order_acquire) & mask) != mask) return 0;
    }
    return 1;
}

static int vma_add(uint64_t a, uint64_t b, uint32_t state, uint32_t perm, uint32_t attr, const char *tag) {
    if (a >= b || g_range_n >= RANGES) {
        return -1;
    }
    g_ranges[g_range_n].a = a;
    g_ranges[g_range_n].b = b;
    g_ranges[g_range_n].state = state;
    g_ranges[g_range_n].perm = perm;
    g_ranges[g_range_n].attr = attr;
    g_ranges[g_range_n].tag[0] = '\0';
    if (tag && tag[0]) {
        snprintf(g_ranges[g_range_n].tag, sizeof g_ranges[g_range_n].tag, "%s", tag);
    }
    g_range_n++;
    return 0;
}

static int reserve_fixed(uint64_t span) {
#ifdef PS5_TARGET
    void *want = (void *)(uintptr_t)AS_BASE;
    int32_t rc = sceKernelReserveVirtualRange(&want, (size_t)span, PS5_KERNEL_MAP_FIXED,
                                              (size_t)GRANULE);
    if (rc == 0 && want == (void *)(uintptr_t)AS_BASE) {
        g_host = want;
        return 1;
    }
    host_log("mem", "fixed reserve 0x%llx span 0x%llx rc=%d va=%p",
             (unsigned long long)AS_BASE, (unsigned long long)span, (int)rc, want);
    return 0;
#else
    void *p = mmap((void *)(uintptr_t)AS_BASE, (size_t)span, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == (void *)(uintptr_t)AS_BASE) {
        g_host = p;
        return 1;
    }
    if (p != MAP_FAILED) {
        munmap(p, (size_t)span);
    }
    return 0;
#endif
}

static int reserve_any(uint64_t span) {
#ifdef PS5_TARGET
    void *any = NULL;
    int32_t rc = sceKernelReserveVirtualRange(&any, (size_t)span, 0, (size_t)GRANULE);
    if (rc == 0 && any) {
        g_host = any;
        return 1;
    }
    host_log("mem", "any reserve span 0x%llx rc=%d", (unsigned long long)span, (int)rc);
    return 0;
#else
    void *p = mmap(NULL, (size_t)span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        return 0;
    }
    g_host = p;
    return 1;
#endif
}

void guest_format_addr(uint64_t addr, char *out, size_t cap);

int guest_memory_init(void) {
    uint64_t dmem = DMEM_NOMINAL;
    if (g_ready) {
        return 0;
    }
    host_fault_describe = guest_format_addr;
#ifdef PS5_TARGET
    {
        int64_t got = sceKernelGetDirectMemorySize();
        if (got > 0) {
            dmem = (uint64_t)got;
        }
    }
#endif
    g_budget = env_u64("SAR_COMMIT_BUDGET", dmem > HOST_RESERVE ? dmem - HOST_RESERVE : dmem / 2);
    g_heap = 8ull << 30;
    if (g_heap + (1ull << 30) > g_budget) {
        g_heap = g_budget > (1ull << 30) ? g_budget - (1ull << 30) : g_budget / 2;
    }
    /* The game reserves graphics addresses independently of physical pages.
     * The graphics window follows the heap and additional SDK region. Its
     * size is virtual; physical pages still come from the direct memory budget. */
    const struct {
        uint64_t span, alias, alias_size;
    } layouts[] = {
        {MAX_VIRTUAL_SPAN, 0x7500000000ull, 16ull << 30},
        {28ull << 30, 0x7500000000ull, 8ull << 30},
        {24ull << 30, 0x7500000000ull, 4ull << 30},
        {align_up((8ull << 30) + g_heap + (2ull << 30), GRANULE), HEAP_BASE + g_heap, 1536ull << 20},
        {10ull << 30, HEAP_BASE + (1ull << 30), 1ull << 30},
        {256ull << 20, 0, 0}
    };
    const int force_relocate = getenv("SAR_FORCE_RELOCATE") != NULL;
    for (int relocated = force_relocate; relocated <= 1 && !g_host; ++relocated) {
        for (size_t i = 0; i < sizeof layouts / sizeof layouts[0]; ++i) {
            uint64_t span = layouts[i].span;
            if (!(relocated ? reserve_any(span) : reserve_fixed(span))) continue;
            g_span = span;
            g_alias = layouts[i].alias;
            g_alias_size = layouts[i].alias_size;
            uint64_t heap_room = g_alias > HEAP_BASE ? g_alias - HEAP_BASE : 0;
            if (g_heap > heap_room) g_heap = heap_room;
            g_fixed = !relocated;
            guest_host_delta = (uint64_t)(uintptr_t)g_host - AS_BASE;
            break;
        }
    }
    if (!g_span || !g_host) {
        host_log_sync("mem", "guest window reservation failed");
        return -1;
    }
    g_ready = 1;
    host_register_region((uint64_t)(uintptr_t)g_host, g_span, "guest");
    host_log_sync("mem",
                  "dmem=%llu commit_budget=%llu heap=%llu span=%llu fixed=%d delta=0x%llx host=%p",
                  (unsigned long long)dmem, (unsigned long long)g_budget, (unsigned long long)g_heap,
                  (unsigned long long)g_span, g_fixed, (unsigned long long)guest_host_delta, g_host);
    return 0;
}

uint64_t guest_memory_delta(void) { return guest_host_delta; }
int guest_memory_fixed(void) { return g_fixed; }
uint64_t guest_memory_span(void) { return g_span; }
uint64_t guest_alias_base(void) { return g_alias; }
uint64_t guest_alias_size(void) { return g_alias_size; }
uint64_t guest_commit_budget(void) { return g_budget; }
uint64_t guest_committed(void) { return atomic_load_explicit(&g_committed, memory_order_relaxed); }
uint64_t guest_heap_size(void) { return g_heap; }

void *guest_ptr(uint64_t guest) {
    if (!g_ready) {
        return NULL;
    }
    if (guest < AS_BASE || guest >= AS_BASE + g_span) {
        return NULL;
    }
    return (void *)(uintptr_t)(guest + guest_host_delta);
}

static int map_host_span(uint64_t a, uint64_t bytes, uint64_t *backing) {
    void *host = guest_ptr(a);
    if (!host) {
        return -1;
    }
#ifdef PS5_TARGET
    {
        int64_t phys = 0;
        int64_t limit = sceKernelGetDirectMemorySize();
        void *tmp = NULL;
        void *mapped = host;
        int32_t rc = sceKernelAllocateDirectMemory(0, limit, (size_t)bytes, (size_t)GRANULE,
                                                   PS5_KERNEL_DIRECT_TYPE_CPU, &phys);
        if (rc != 0) {
            int64_t avail_phys = 0;
            size_t avail = 0;
            sceKernelAvailableDirectMemorySize(0, limit, (size_t)GRANULE, &avail_phys, &avail);
            host_log("mem", "AllocateDirectMemory rc=0x%08x bytes=%llu avail=%llu", (unsigned)rc,
                     (unsigned long long)bytes, (unsigned long long)avail);
            return -1;
        }
        rc = sceKernelMapDirectMemory(&tmp, (size_t)bytes,
                                      PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE,
                                      0, phys, (size_t)GRANULE);
        if (rc != 0 || !tmp) {
            host_log("mem", "MapDirectMemory temp rc=0x%08x", (unsigned)rc);
            sceKernelReleaseDirectMemory(phys, (size_t)bytes);
            return -1;
        }
        memset(tmp, 0, (size_t)bytes);
        sceKernelMunmap(tmp, (size_t)bytes);
        rc = sceKernelMapDirectMemory(&mapped, (size_t)bytes,
                                      PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE |
                                          PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE,
                                      PS5_KERNEL_MAP_FIXED, phys, (size_t)GRANULE);
        if (rc == 0 && mapped && mapped != host) {
            sceKernelMunmap(mapped, (size_t)bytes);
            rc = -1;
        }
        if (rc != 0 || mapped != host) {
            mapped = host;
            rc = sceKernelMapDirectMemory(&mapped, (size_t)bytes,
                                          PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE,
                                          PS5_KERNEL_MAP_FIXED, phys, (size_t)GRANULE);
            host_log("mem", "MapDirectMemory fixed cpu-only rc=0x%08x va=%p", (unsigned)rc, mapped);
        }
        if (rc != 0 || mapped != host) {
            host_log("mem", "MapDirectMemory fixed rc=0x%08x va=%p", (unsigned)rc, mapped);
            sceKernelReleaseDirectMemory(phys, (size_t)bytes);
            return -1;
        }
        *backing = (uint64_t)phys + 1;
    }
#else
    *backing = 1;
    if (mprotect(host, (size_t)bytes, PROT_READ | PROT_WRITE) != 0) {
        host_log("mem", "mprotect failed errno=%d", errno);
        return -1;
    }
    /* Newly accessible anonymous host pages already read as zero. */
#endif
    return 0;
}

/* Serialize physical allocations so overlapping requests count and map each
 * page once. Publish a page only after the host has made it accessible. */
static int commit_pages(uint64_t first, uint64_t end, uint64_t start, uint64_t limit, int physical) {
    uint64_t fresh = 0;
    for (uint64_t page = first; page < end; ++page) {
        if (page_committed(page)) continue;
#ifdef PS5_TARGET
        /* Retry a backing release if the host temporarily refused it after
         * detaching the virtual page. It remains charged until then. */
        if (g_physical_pages[page]) {
            if (sceKernelReleaseDirectMemory((int64_t)(g_physical_pages[page] - 1), GRANULE) != 0)
                return -1;
            g_physical_pages[page] = 0;
            atomic_fetch_sub_explicit(&g_committed, GRANULE, memory_order_relaxed);
        }
#endif
        fresh += GRANULE;
    }
    uint64_t used = guest_committed();
    if (used > g_budget || fresh > g_budget - used) {
        host_log("mem", "commit over budget used=%llu need=%llu budget=%llu",
                 (unsigned long long)used, (unsigned long long)fresh, (unsigned long long)g_budget);
        return -1;
    }
    for (uint64_t page = first; page < end; ++page) {
        const uint64_t va = AS_BASE + page * GRANULE;
        cancel_pending_page(page);
        if (!physical) g_physical_pages[page] = 0;
        if (page_committed(page)) continue;
        uint64_t backing = 0;
        if (map_host_span(va, GRANULE, &backing) != 0) return -1;
        if (physical && start <= va && limit - va >= GRANULE && va >= g_alias &&
            va - g_alias < g_alias_size) g_physical_pages[page] = backing;
        atomic_fetch_add_explicit(&g_committed, GRANULE, memory_order_relaxed);
        atomic_fetch_or_explicit(&g_host_pages[page / 64], UINT64_C(1) << (page % 64),
                                 memory_order_release);
    }
    return 0;
}

static int commit_range(uint64_t guest, uint64_t size, int physical) {
    if (!size) return 0;
    if (!g_ready || guest < AS_BASE || guest - AS_BASE >= g_span ||
        size > g_span - (guest - AS_BASE)) return -1;
    if ((guest + size <= g_alias || guest >= g_alias + g_alias_size) &&
        guest_range_committed(guest, size)) return 0;
    uint64_t offset = guest - AS_BASE;
    uint64_t first = offset / GRANULE;
    uint64_t end = (offset + size - 1) / GRANULE + 1;
    pthread_mutex_lock(&g_commit_lock);
    int rc = commit_pages(first, end, guest, guest + size, physical);
    pthread_mutex_unlock(&g_commit_lock);
    return rc;
}

int guest_commit(uint64_t guest, uint64_t size) { return commit_range(guest, size, 0); }
int guest_commit_physical(uint64_t guest, uint64_t size) { return commit_range(guest, size, 1); }

/* Remember only whole, owned pages. A later map cancels its pages before
 * reusing them, even when it reuses the same physical backing. */
void guest_mark_physical_release(uint64_t address, uint64_t size) {
    if (!g_alias_size || address < g_alias || address - g_alias >= g_alias_size ||
        size > g_alias_size - (address - g_alias)) return;
    uint64_t first = align_up(address - AS_BASE, GRANULE) / GRANULE;
    uint64_t end = (address - AS_BASE + size) / GRANULE;
    pthread_mutex_lock(&g_commit_lock);
    for (uint64_t p = first; p < end; ++p) {
        uint64_t bit = UINT64_C(1) << (p % 64);
        if (g_physical_pages[p] && page_committed(p) && !(pending_release[p / 64] & bit)) {
            pending_release[p / 64] |= bit;
            atomic_fetch_add_explicit(&pending_count, 1, memory_order_relaxed);
        }
    }
    pthread_mutex_unlock(&g_commit_lock);
}

/* Rotate through bounded runs so a still-registered pool cannot prevent
 * unrelated pages from being returned. The caller serializes guest maps. */
int guest_next_physical_release(uint64_t *cursor, uint64_t *address, uint64_t *length) {
    if (!guest_has_pending_releases()) return 0;
    const uint64_t words = sizeof pending_release / sizeof pending_release[0];
    pthread_mutex_lock(&g_commit_lock);
    uint64_t start = *cursor % (words * 64);
    uint64_t p = start, left = words * 64;
    while (left) {
        unsigned skip = (unsigned)(p % 64);
        uint64_t count = 64 - skip;
        if (count > left) count = left;
        uint64_t bits = pending_release[p / 64] >> skip;
        if (count < 64) bits &= (UINT64_C(1) << count) - 1;
        if (bits) {
            p += (unsigned)__builtin_ctzll(bits);
            uint64_t end = p + 1;
            while (end < words * 64 && end - p < (4u << 20) / GRANULE &&
                   (pending_release[end / 64] & (UINT64_C(1) << (end % 64)))) ++end;
            *cursor = end;
            *address = AS_BASE + p * GRANULE;
            *length = (end - p) * GRANULE;
            pthread_mutex_unlock(&g_commit_lock);
            return 1;
        }
        p = (p + count) % (words * 64);
        left -= count;
    }
    pthread_mutex_unlock(&g_commit_lock);
    return 0;
}

/* Keep the original virtual reservation so the next map can reuse its address.
 * The caller holds the renderer lock and has drained any remaining GPU uses. */
uint64_t guest_discard_physical(uint64_t guest, uint64_t size) {
    if (!g_alias_size || guest < g_alias || guest - g_alias >= g_alias_size ||
        size > g_alias_size - (guest - g_alias)) return 0;
    const uint64_t first = align_up(guest - AS_BASE, GRANULE) / GRANULE;
    const uint64_t end = (guest - AS_BASE + size) / GRANULE;
    uint64_t released = 0;
    pthread_mutex_lock(&g_commit_lock);
    for (uint64_t page = first; page < end; ++page) {
        if (!g_physical_pages[page] || !page_committed(page)) continue;
        void *va = guest_ptr(AS_BASE + page * GRANULE);
#ifdef PS5_TARGET
        const int64_t phys = (int64_t)(g_physical_pages[page] - 1);
        if (sceKernelMunmap(va, GRANULE) != 0) continue;
        void *slot = va;
        int32_t rc = sceKernelReserveVirtualRange(&slot, GRANULE, PS5_KERNEL_MAP_FIXED, GRANULE);
        if (rc != 0 || slot != va) {
            if (rc == 0 && slot) sceKernelMunmap(slot, GRANULE);
            slot = va;
            rc = sceKernelMapDirectMemory(&slot, GRANULE,
                PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE |
                PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE, PS5_KERNEL_MAP_FIXED, phys, GRANULE);
            if (rc == 0 && slot == va) continue;
            slot = va;
            rc = sceKernelMapDirectMemory(&slot, GRANULE, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE,
                                          PS5_KERNEL_MAP_FIXED, phys, GRANULE);
            if (rc == 0 && slot == va) continue;
            host_log_sync("mem", "Could not restore unused guest page %p (rc=%d)", va, rc);
        }
        if (sceKernelReleaseDirectMemory(phys, GRANULE) != 0) {
            cancel_pending_page(page);
            atomic_fetch_and_explicit(&g_host_pages[page / 64], ~(UINT64_C(1) << (page % 64)), memory_order_release);
            continue;
        }
        released += GRANULE;
#else
        if (mmap(va, GRANULE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != va)
            continue;
        released += GRANULE;
#endif
        cancel_pending_page(page);
        g_physical_pages[page] = 0;
        atomic_fetch_and_explicit(&g_host_pages[page / 64], ~(UINT64_C(1) << (page % 64)), memory_order_release);
        atomic_fetch_sub_explicit(&g_committed, GRANULE, memory_order_relaxed);
    }
    pthread_mutex_unlock(&g_commit_lock);
    return released;
}

int guest_query(uint64_t guest, uint64_t *addr, uint64_t *size, uint32_t *state, uint32_t *perm,
                uint32_t *attr) {
    int i;
    int best = -1;
    uint64_t best_span = UINT64_MAX;
    uint64_t lo;
    uint64_t hi;
    if (guest < AS_BASE) {
        uint64_t next = AS_BASE;
        for (i = 0; i < g_range_n; i++) {
            if (g_ranges[i].a > guest && g_ranges[i].a < next) {
                next = g_ranges[i].a;
            }
        }
        if (addr) *addr = 0;
        if (size) *size = next;
        if (state) *state = 0;
        if (perm) *perm = 0;
        if (attr) *attr = 0;
        return 0;
    }
    if (guest >= AS_BASE + g_span) {
        if (addr) *addr = AS_BASE + g_span;
        if (size) *size = 0x100000000ull;
        if (state) *state = 0;
        if (perm) *perm = 0;
        if (attr) *attr = 0;
        return 0;
    }
    for (i = 0; i < g_range_n; i++) {
        uint64_t span;
        if (guest < g_ranges[i].a || guest >= g_ranges[i].b || g_ranges[i].b <= g_ranges[i].a) {
            continue;
        }
        span = g_ranges[i].b - g_ranges[i].a;
        if (span < best_span) {
            best = i;
            best_span = span;
        }
    }
    if (best >= 0) {
        if (addr) *addr = g_ranges[best].a;
        if (size) *size = g_ranges[best].b - g_ranges[best].a;
        if (state) *state = g_ranges[best].state;
        if (perm) *perm = g_ranges[best].perm;
        if (attr) *attr = g_ranges[best].attr;
        return 0;
    }
    lo = AS_BASE;
    hi = AS_BASE + g_span;
    for (i = 0; i < g_range_n; i++) {
        if (g_ranges[i].b <= guest && g_ranges[i].b > lo) {
            lo = g_ranges[i].b;
        }
        if (g_ranges[i].a > guest && g_ranges[i].a < hi) {
            hi = g_ranges[i].a;
        }
    }
    if (hi <= lo) {
        lo = guest & ~(PAGE - 1ull);
        hi = lo + PAGE;
    }
    if (addr) *addr = lo;
    if (size) *size = hi - lo;
    if (state) *state = 0;
    if (perm) *perm = 0;
    if (attr) *attr = 0;
    return 0;
}

int guest_set_region(uint64_t addr, uint64_t size, int set_state, uint32_t state, int set_perm,
                     uint32_t perm, int set_attr, uint32_t attr) {
    uint64_t end;
    uint32_t st = 5, pm = 3, at = 0;
    int i;
    int saw = 0;
    if (!size) {
        return 0;
    }
    if (addr > UINT64_MAX - size) {
        return -1;
    }
    /* Guest pages are 4 KiB. Host commit rounding stays out of this map. */
    addr &= ~(PAGE - 1ull);
    end = align_up(addr + size, PAGE);
    for (i = 0; i < g_range_n;) {
        uint64_t ra, rb;
        uint32_t rst, rpm, rat;
        char tag[24];
        if (g_ranges[i].b <= addr || g_ranges[i].a >= end) {
            i++;
            continue;
        }
        ra = g_ranges[i].a;
        rb = g_ranges[i].b;
        rst = g_ranges[i].state;
        rpm = g_ranges[i].perm;
        rat = g_ranges[i].attr;
        memcpy(tag, g_ranges[i].tag, sizeof tag);
        if (addr >= ra && addr < rb) {
            st = rst;
            pm = rpm;
            at = rat;
            saw = 1;
        }
        g_range_n--;
        if (i < g_range_n) {
            g_ranges[i] = g_ranges[g_range_n];
        }
        if (ra < addr && vma_add(ra, addr, rst, rpm, rat, tag) != 0) {
            return -1;
        }
        if (rb > end && vma_add(end, rb, rst, rpm, rat, tag) != 0) {
            return -1;
        }
    }
    if (set_state || !saw) {
        if (set_state) {
            st = state;
        }
    }
    if (set_perm || !saw) {
        if (set_perm) {
            pm = perm;
        }
    }
    if (set_attr || !saw) {
        if (set_attr) {
            at = attr;
        }
    }
    return vma_add(addr, end, st, pm, at, NULL);
}

void guest_label_region(uint64_t addr, uint64_t size, const char *tag) {
    uint64_t end = addr + size;
    int i;
    if (!size || !tag) {
        return;
    }
    for (i = 0; i < g_range_n; i++) {
        if (g_ranges[i].a == addr && g_ranges[i].b == end) {
            snprintf(g_ranges[i].tag, sizeof g_ranges[i].tag, "%s", tag);
            return;
        }
    }
}

void guest_format_addr(uint64_t addr, char *out, size_t cap) {
    uint64_t base = 0, size = 0;
    uint32_t state = 0, perm = 0, attr = 0;
    const char *tag = "untracked";
    int i;
    if (!out || !cap) {
        return;
    }
    out[0] = '\0';
    for (i = 0; i < g_range_n; i++) {
        if (addr >= g_ranges[i].a && addr < g_ranges[i].b) {
            base = g_ranges[i].a;
            size = g_ranges[i].b - g_ranges[i].a;
            state = g_ranges[i].state;
            perm = g_ranges[i].perm;
            attr = g_ranges[i].attr;
            tag = g_ranges[i].tag[0] ? g_ranges[i].tag : "anon";
            snprintf(out, cap, "%s base=0x%llx size=0x%llx state=%u attr=%u perm=%u", tag,
                     (unsigned long long)base, (unsigned long long)size, state, attr, perm);
            return;
        }
    }
    if (guest_query(addr, &base, &size, &state, &perm, &attr) == 0) {
        snprintf(out, cap, "free base=0x%llx size=0x%llx state=%u perm=%u", (unsigned long long)base,
                 (unsigned long long)size, state, perm);
    }
}
