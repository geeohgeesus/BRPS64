// Platform bindings for the pinned SpaceAnimalsRecomp graphics frontend (GPL-3.0).
#include "gfx.h"
#include "render_extent.h"
#include "sar_memory_budget.h"
#include "debug_menu.h"
#include "nvn.h"
#include "settings.h"

#ifdef PS5_TARGET
#include <ps5platform/kernel.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <pthread.h>
#include <string>
#include <vector>

extern "C" {
void host_log(const char *, const char *, ...);
void host_log_sync(const char *, const char *, ...);
int host_ini_int(const char *, int);
int guest_memory_fixed();
int guest_range_committed(uint64_t, uint64_t);
uint64_t guest_commit_budget();
uint64_t guest_committed();
void guest_format_addr(uint64_t, char *, size_t);
uint64_t sar_guest_export(const char *);
size_t sar_visit_guest_exports(const char *, void (*)(uint64_t));
uint64_t sar_main_text_address(uint64_t);
RecompFn sar_lookup_guest(uint64_t) __asm__("rt_lookup");
uint64_t sar_guest_thread_id();
void sar_register_gpu(const uint64_t *, const RecompFn *, size_t) __asm__("rt_register_functions");
size_t rt_registered_count();
uint64_t sar_c_ticks() __asm__("rt_cntvct");
uint64_t sar_c_frequency() __asm__("rt_cntfrq");
}

uint64_t rt_cntvct() { return sar_c_ticks(); }
uint64_t rt_cntfrq() { return sar_c_frequency(); }

// The console uses the same monotonic counter for GPU and game timing. It does
// not subtract driver compile time. No ticks are removed from that clock.
void rt_stall_begin() {}
void rt_stall_end() {}
uint64_t rt_stall_cache_ms() { return 0; }

namespace hos {
bool sar_fibers_install();
void hle_audio_init();
bool g_trace_nvn = false;
int g_verbose = 0;
std::atomic<bool> g_svc_timing{false};
std::atomic<uint64_t> g_campagne_ns{0};

namespace {
std::vector<uint64_t> registrations;
std::vector<RecompFn> implementations;
std::vector<std::string> native_names;
std::mutex name_lock;
pthread_rwlock_t render_memory_lock = PTHREAD_RWLOCK_INITIALIZER;
std::atomic<int> output_width{1920}, output_height{1080};
std::atomic<bool> output_negotiated{false};

void append_registration(uint64_t address, RecompFn fn) {
    registrations.push_back(address);
    implementations.push_back(fn);
}

// SpaceAnimalsRecomp also uses an offline implementation of the optional
// GameChat interface. A zero UID denotes that nobody is in a chat room.
void offline_game_chat(CPUState *ctx) {
    ctx->x[0] = 0;
    ctx->x[1] = 0;
}
void register_offline_game_chat(uint64_t address) {
    append_registration(address, offline_game_chat);
}
} // namespace

void logf(const char *tag, const char *fmt, ...) {
    char msg[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof msg, fmt, args);
    va_end(args);
    host_log(tag, "%s", msg);
}

const Settings& settings() {
    static const Settings options = [] {
        Settings s;
        const auto display = barrel_debug_preference();
        s.resolution = display.render_height;
        s.refresh_rate = display.target_fps;
        s.memory_saver = true;
        s.texture_release = false;
        s.zero_page_release = false;
        s.cold_page_release = false;
        s.staging_arena_mb = sar::transfer_arena_bytes >> 20;
        s.staging_pool_mb = 64;
        return s;
    }();
    return options;
}

uint64_t register_native(const char *name, RecompFn fn) {
    const uint64_t address = NATIVE_BASE + native_names.size() * 16;
    native_names.emplace_back(name);
    append_registration(address, fn);
    return address;
}
void rename_native(uint64_t address, const std::string& name) {
    std::lock_guard<std::mutex> guard(name_lock);
    if (address < NATIVE_BASE || ((address - NATIVE_BASE) & 15u)) return;
    uint64_t n = (address - NATIVE_BASE) / 16;
    if (n < native_names.size()) native_names[n] = name;
}
std::string symbolize(uint64_t address) {
    if (address >= NATIVE_BASE && (address - NATIVE_BASE) % 16 == 0) {
        std::lock_guard<std::mutex> guard(name_lock);
        uint64_t n = (address - NATIVE_BASE) / 16;
        if (n < native_names.size()) return native_names[n];
    }
    char label[160];
    guest_format_addr(address, label, sizeof label);
    return label;
}
bool override_export(const char *name, RecompFn fn) {
    uint64_t address = sar_guest_export(name);
    if (!address || !fn) return false;
    append_registration(address, fn);
    return true;
}
bool sar_bind_engine_coroutine(RecompFn fn) {
    const uint64_t address = sar_main_text_address(SAR_ENGINE_COROUTINE_OFFSET);
    if (!address || !fn) return false;
    append_registration(address, fn);
    return true;
}
bool sar_registered_task(uint64_t address) { return sar_lookup_guest(address) != nullptr; }
void call_guest(CPUState *ctx, uint64_t address) {
    RecompFn entry = sar_lookup_guest(address);
    if (!entry) panic("Unregistered guest task entry 0x%llx", (unsigned long long)address);
    const uint64_t caller = ctx->x[30];
    ctx->x[30] = 0;
    entry(ctx);
    ctx->x[30] = caller;
}
[[noreturn]] void panic(const char *format, ...) {
    char message[512];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(message, sizeof message, format, arguments);
    va_end(arguments);
    host_log_sync("fiber", "%s", message);
    std::abort();
}
uint64_t current_thread_id() { return sar_guest_thread_id(); }

void gfx_screen_size(int *w, int *h) {
    const int height = barrel_render_height();
    *w = sar_render_width(height);
    *h = height;
}
void gfx_window_pixels(int *w, int *h) {
    *w = output_width.load(); *h = output_height.load();
}
void gfx_open_window(int, int) {
    if (output_negotiated.load()) return;
    int w, h;
    gfx_screen_size(&w, &h);
    output_width.store(w); output_height.store(h);
}
extern "C" void sar_gpu_surface_size(uint32_t width, uint32_t height) {
    output_width.store((int)width);
    output_height.store((int)height);
    output_negotiated.store(true);
    host_log("gpu", "Selected display extent %ux%u", width, height);
}

// The Vulkan submit thread calls this only after presenting a guest texture.
extern "C" void sar_gpu_texture_presented(uint64_t frame) {
    using Clock = std::chrono::steady_clock;
    static uint64_t count = 0;
    static Clock::time_point start, previous;
    static std::array<double, 120> intervals;
    const auto now = Clock::now();
    if (count) intervals[(count - 1) % intervals.size()] =
        std::chrono::duration<double, std::milli>(now - previous).count();
    previous = now;
    if (!count) {
        start = now;
        host_log_sync("gpu", "First submitted game texture presented on frame %llu",
                      (unsigned long long)frame);
    }
    ++count;
    if (count > 1 && (count - 1) % 120 == 0) {
        double seconds = std::chrono::duration<double>(now - start).count();
        if (seconds > 0) {
            barrel_debug_measured_fps(int(120000.0 / seconds + 0.5));
            auto sorted = intervals;
            std::sort(sorted.begin(), sorted.end());
            const auto late = std::count_if(sorted.begin(), sorted.end(), [](double t) { return t > 33.34; });
            host_log("gpu", "120 guest images presented in %.2f s (%.1f fps), p95 %.1f ms, p99 %.1f ms, "
                     "max %.1f ms, %u over 33.3 ms", seconds, 120.0 / seconds, sorted[113], sorted[118],
                     sorted.back(), (unsigned)late);
        }
        start = now;
    }
}

void gfx_status(const char *text) { host_log("gpu", "%s", text); }
void gfx_count_frame(uint64_t) {}
void gfx_present(const float[4], uint64_t frame) {
    if (frame < 3 || frame % 300 == 0)
        host_log("gpu", "No game texture presented for submission %llu", (unsigned long long)frame);
}

bool mem_valid(uint64_t address, uint64_t size) { return !size || guest_range_committed(address, size); }
bool mem_ensure(uint64_t address, uint64_t size) { return mem_valid(address, size); }
uint64_t ps5_direct_headroom() {
    const uint64_t used = guest_committed(), limit = guest_commit_budget();
    const uint64_t remaining = limit > used ? limit - used : 0;
#ifdef PS5_TARGET
    // Guest pages, task stacks and Vulkan images share the same direct-memory pool.
    // A large new image also needs a contiguous span, even if smaller gaps remain.
    using Clock = std::chrono::steady_clock;
    static thread_local Clock::time_point next_sample{};
    static thread_local size_t largest_span = SIZE_MAX;
    const auto now = Clock::now();
    if (now >= next_sample) {
        int64_t offset = 0;
        size_t available = 0;
        if (sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(),
                                               PS5_KERNEL_DIRECT_ALIGNMENT, &offset, &available) == 0)
            largest_span = available;
        next_sample = now + std::chrono::milliseconds(250);
    }
    if (!limit) return largest_span != SIZE_MAX ? largest_span : 0;
    return std::min<uint64_t>(remaining, largest_span);
#else
    return remaining;
#endif
}
double memoire_validable_libre_go() { return (double)ps5_direct_headroom() / 1073741824.; }
int mem_pression() {
    return sar::direct_pressure(ps5_direct_headroom());
}
void mem_noyau_debut() { pthread_rwlock_rdlock(&render_memory_lock); }
void mem_noyau_fin() { pthread_rwlock_unlock(&render_memory_lock); }
bool mem_noyau_essayer() { return pthread_rwlock_trywrlock(&render_memory_lock) == 0; }
void mem_noyau_liberer() { pthread_rwlock_unlock(&render_memory_lock); }

// Guest pages in this runtime remain committed. There is no paging file or
// discardable texture backing to release, restore or pin.
bool mem_release_actif() { return false; }
uint64_t mem_release(uint64_t, uint64_t, uint64_t *id) { if (id) *id = 0; return 0; }
uint64_t mem_release_part(uint64_t, uint64_t, uint64_t *) { return 0; }
bool mem_released_intact(uint64_t, uint64_t, uint64_t) { return false; }
void mem_release_vivant(uint64_t, uint64_t, uint64_t, bool) {}
void mem_restore(uint64_t, uint64_t) {}
void mem_epingler(uint64_t, uint64_t) {}
void mem_desepingler(uint64_t, uint64_t) {}
void mem_release_stats(RelStats *s) { if (s) *s = {}; }
void mem_lazy_stats(uint64_t *regions, uint64_t *bytes, uint64_t *reserved) {
    *regions = 0; *bytes = 0; *reserved = 0;
}

extern "C" int sar_graphics_install() {
    if (!guest_memory_fixed()) {
        host_log_sync("gpu", "Native graphics requires a fixed guest mapping");
        return 0;
    }
    const uint64_t bootstrap = sar_guest_export("nvnBootstrapLoader");
    if (nvn_impls().empty() || !bootstrap) {
        host_log_sync("gpu", "Cannot bind graphics: %zu native implementations, bootstrap export %s",
                      nvn_impls().size(), bootstrap ? "present" : "missing");
        return 0;
    }
    const size_t before = rt_registered_count();
    const size_t chat_entries = sar_visit_guest_exports("_ZN2nn4chat", register_offline_game_chat);
    host_log("game", "Using offline GameChat for %zu callable entries", chat_entries);
    gfx_init();
    hle_audio_init();
    if (!sar_fibers_install()) {
        host_log_sync("fiber", "Game task scheduler entries unavailable");
        return 0;
    }
    sar_register_gpu(registrations.data(), implementations.data(), registrations.size());
    const bool ok = rt_registered_count() == before + registrations.size();
    host_log_sync("gpu", "Registered %zu graphics implementations, %zu dispatch entries, success %d",
                  nvn_impls().size(), registrations.size(), (int)ok);
    return ok;
}
} // namespace hos
