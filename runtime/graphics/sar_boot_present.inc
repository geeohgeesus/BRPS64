extern "C" void barrel_setup_draw(void *canvas);

// Recorded on the same queue and swapchain that will present the game.
struct BootHostBuffer {
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    uint8_t *mapped{};
    void clear() {
        if (mapped)
            vkUnmapMemory(g.dev, memory);
        if (buffer)
            vkDestroyBuffer(g.dev, buffer, nullptr);
        if (memory)
            vkFreeMemory(g.dev, memory, nullptr);
        buffer = VK_NULL_HANDLE;
        memory = VK_NULL_HANDLE;
        mapped = nullptr;
    }
    bool create(uint64_t bytes, VkBufferUsageFlags usage) {
        if (!make_buffer(bytes, usage,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &buffer,
                         &memory))
            return false;
        if (vkMapMemory(g.dev, memory, 0, bytes, 0, (void **)&mapped) == VK_SUCCESS)
            return true;
        clear();
        return false;
    }
};
static std::atomic<unsigned> boot_state{255};
static std::atomic<bool> boot_active{false};
static std::atomic<uint64_t> boot_bytes{0};
static bool boot_guest_present, boot_splash_hidden;
static BootHostBuffer boot_canvas, boot_probe;
static uint64_t boot_submit, probe_submit;
static uint32_t boot_width, boot_height;
static unsigned last_paint_state = ~0u, last_paint_time = ~0u;
static bool boot_ended;
static std::atomic<bool> title_loading{false}, title_ready{false};
static std::atomic<uint64_t> last_asset_ms{0};
static uint64_t first_game_ms;
static unsigned visible_probes;
static uint64_t boot_clock_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// These messages originate in the game loader. The early black presentations
// and its calibration pass both precede the frontend package completing.
extern "C" void sar_boot_title_event(const char *message) {
    if (!boot_active.load(std::memory_order_relaxed))
        return;
    if (std::strstr(message, "SetCpuBoostMode(ON)") || std::strstr(message, "/environments/frontend/")) {
        title_loading.store(true);
    }
    if (std::strstr(message, "/ui/tutorial/tutorial_to_c") ||
        (title_loading.load() && std::strstr(message, "SetCpuBoostMode(OFF)"))) {
        if (!title_ready.exchange(true))
            HLOG("boot", "Title assets ready; waiting for a visible game image");
    }
}
extern "C" int sar_boot_in_use() { return boot_active.load(); }
extern "C" void sar_boot_progress(SarBootPhase phase, uint64_t done, uint64_t total) {
    if (phase == SAR_BOOT_START)
        boot_active.store(true);
    if (!boot_active.load())
        return;
    int percent = sar_boot_ui::percent(done, total);
    boot_state.store((unsigned(phase) << 8) | (percent < 0 ? 255u : unsigned(percent)));
    sar_boot_tick();
}
extern "C" void sar_boot_asset_read(uint32_t bytes) {
    if (!boot_active.load())
        return;
    unsigned engine = (unsigned(SAR_BOOT_ENGINE) << 8) | 255u;
    boot_state.compare_exchange_strong(engine, (unsigned(SAR_BOOT_ASSETS) << 8) | 255u);
    boot_bytes.fetch_add(bytes, std::memory_order_relaxed);
    last_asset_ms.store(boot_clock_ms(), std::memory_order_relaxed);
}
extern "C" int32_t sceSystemServiceHideSplashScreen(void);
static void boot_hide_splash() {
    if (!boot_splash_hidden) {
        sceSystemServiceHideSplashScreen();
        boot_splash_hidden = true;
    }
}

static bool boot_rgba8(VkFormat fmt) {
    return fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB ||
           fmt == VK_FORMAT_R8G8B8A8_UNORM || fmt == VK_FORMAT_R8G8B8A8_SRGB;
}
static void boot_finish() {
    boot_ended = true;
    boot_active.store(false);
    wait_serial(std::max(boot_submit, probe_submit), "release boot screen");
    boot_canvas.clear();
    boot_probe.clear();
    HLOG("boot", "Released loading screen at game handoff");
}
// Sample only the game's first few presenting textures. Some are intentionally
// filled black while the engine reads its startup assets. No samples are saved.
static bool boot_game_visible(Image &src, uint64_t frame) {
    const auto now = boot_clock_ms();
    if (!first_game_ms)
        first_game_ms = now;
    // An unrecognised build can still reach its title. An observed package
    // loading phase takes precedence over temporary quiet periods between reads.
    if (!title_ready.load() &&
        (now - last_asset_ms.load() < 1800 || (title_loading.load() && now - first_game_ms < 90000)))
        return false;
    if (!boot_rgba8(src.fmt) || src.w < 12 || src.h < 10)
        return true;
    constexpr int nx = 10, ny = 6, samples = nx * ny;
    if (!boot_probe.buffer && !boot_probe.create(samples * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT))
        return true;
    if (probe_submit) {
        if (gpu_done_serial() < probe_submit)
            return false;
        unsigned lit = 0, low = 255, high = 0;
        for (int n = 0; n < samples; ++n) {
            const auto *px = boot_probe.mapped + n * 4;
            const unsigned light = std::max(px[0], std::max(px[1], px[2]));
            low = std::min(low, light);
            high = std::max(high, light);
            if (light >= 36)
                ++lit;
        }
        visible_probes = lit >= 4 && high - low >= 32 ? visible_probes + 1 : 0;
        if (visible_probes >= 3)
            return true;
        probe_submit = 0;
    }
    if (frame % 5)
        return false;
    VkBufferImageCopy dots[samples]{};
    for (int y = 0; y < ny; ++y)
        for (int x = 0; x < nx; ++x) {
            auto &p = dots[y * nx + x];
            p.bufferOffset = (y * nx + x) * 4;
            p.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            p.imageOffset = {int((2 * x + 1) * src.w / (2 * nx)), int((2 * y + 1) * src.h / (2 * ny)), 0};
            p.imageExtent = {1, 1, 1};
        }
    vkCmdCopyImageToBuffer(g.cb, src.img, VK_IMAGE_LAYOUT_GENERAL, boot_probe.buffer, samples, dots);
    VkMemoryBarrier2 m{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    m.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    m.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    m.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    m.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &m;
    vkCmdPipelineBarrier2(g.cb, &di);
    probe_submit = g.submitted + 1;
    return false;
}
static bool boot_draw(VkImage dst, Image *src, uint64_t frame) {
    if (boot_ended) {
        if ((boot_canvas.buffer || boot_probe.buffer) &&
            gpu_done_serial() >= std::max(boot_submit, probe_submit)) {
            boot_canvas.clear();
            boot_probe.clear();
        }
        return false;
    }
    if (!boot_active.load())
        return false;
    if (!boot_rgba8(g.scfmt) || (src && boot_game_visible(*src, frame))) {
        boot_finish();
        return false;
    }
    const uint32_t w = g.scext.width, h = g.scext.height;
    if (!w || !h || w > 7680 || h > 4320)
        return false;
    if (!boot_canvas.buffer || w != boot_width || h != boot_height) {
        if (boot_submit)
            wait_serial(boot_submit, "resize boot screen");
        boot_canvas.clear();
        if (!boot_canvas.create(uint64_t(w) * h * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
            // A probe recorded this frame still belongs to the next submission.
            boot_ended = true;
            boot_active.store(false);
            return false;
        }
        boot_width = w;
        boot_height = h;
        last_paint_state = ~0u;
    }
    unsigned state = boot_state.load(), tick = unsigned(boot_clock_ms() / 150);
    if (state != last_paint_state || (tick != last_paint_time && (state & 255u) == 255u)) {
        if (boot_submit)
            wait_serial(boot_submit, "update boot screen");
        static sar_boot_ui::Canvas canvas;
        int pct = int(state & 255);
        if (SarBootPhase(state >> 8) == SAR_BOOT_SETUP)
            barrel_setup_draw(&canvas);
        else
            sar_boot_ui::paint(canvas, SarBootPhase(state >> 8), pct == 255 ? -1 : pct, tick,
                               boot_bytes.load() >> 20);
        auto *dest = reinterpret_cast<uint32_t *>(boot_canvas.mapped);
        bool rgba = g.scfmt == VK_FORMAT_R8G8B8A8_UNORM || g.scfmt == VK_FORMAT_R8G8B8A8_SRGB;
        uint32_t last_y = ~0u;
        for (uint32_t y = 0; y < h; ++y) {
            uint32_t sy = y * sar_boot_ui::height / h;
            auto *row = dest + size_t(y) * w;
            if (sy == last_y) {
                std::memcpy(row, row - w, w * 4);
                continue;
            }
            for (uint32_t x = 0; x < w; ++x) {
                uint32_t c = canvas.pixels[sy][x * sar_boot_ui::width / w];
                row[x] = rgba ? ((c & 0xff00ff00) | ((c >> 16) & 255) | ((c & 255) << 16)) : c;
            }
            last_y = sy;
        }
        last_paint_state = state;
        last_paint_time = tick;
    }
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(g.cb, boot_canvas.buffer, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    boot_submit = g.submitted + 1;
    return true;
}
