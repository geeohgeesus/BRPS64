// Called with the existing Vulkan device and its application-owned cache.
std::mutex g_pc_file_lk;
constexpr size_t ps5_cache_cap = 48u << 20;
size_t saved_cache_bytes;
std::atomic<bool> pcache_retry{false};
std::atomic<bool> g_pc_saving{false};

size_t cache_snapshot_budget() {
    // Keep the game's working set and compiler reserve ahead of a disk snapshot.
    const double free_gib = memoire_validable_libre_go();
    constexpr uint64_t reserve = 96ull << 20;
    const uint64_t free = free_gib > 0.0 ? uint64_t(free_gib * 1073741824.0) : 0;
    if (free <= reserve) return 0;
    const size_t bytes = size_t(std::min<uint64_t>(ps5_cache_cap, (free - reserve) / 4));
    return bytes >= (512u << 10) ? bytes : 0;
}

bool compatible_pipeline_cache(const void *data, size_t size) {
    if (!data || size < sizeof(VkPipelineCacheHeaderVersionOne)) return false;
    VkPipelineCacheHeaderVersionOne header{};
    std::memcpy(&header, data, sizeof header);
    return header.headerSize >= sizeof header && header.headerSize <= size &&
           header.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
           header.vendorID == g.props.vendorID && header.deviceID == g.props.deviceID &&
           std::memcmp(header.pipelineCacheUUID, g.props.pipelineCacheUUID, VK_UUID_SIZE) == 0;
}

void pcache_open() {
    saved_cache_bytes = 0;
    std::unique_ptr<unsigned char, decltype(&std::free)> bytes(nullptr, std::free);
    size_t size = 0;
    if (FILE *f = std::fopen(pcache_path().c_str(), "rb")) {
        if (std::fseek(f, 0, SEEK_END) == 0) {
            const long end = std::ftell(f);
            if (end > 0 && size_t(end) <= ps5_cache_cap && std::fseek(f, 0, SEEK_SET) == 0) {
                bytes.reset(static_cast<unsigned char *>(std::malloc(size_t(end))));
                if (bytes && std::fread(bytes.get(), 1, size_t(end), f) == size_t(end) &&
                    compatible_pipeline_cache(bytes.get(), size_t(end))) size = size_t(end);
            }
        }
        std::fclose(f);
    }
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = size;
    ci.pInitialData = size ? bytes.get() : nullptr;
    if (vkCreatePipelineCache(g.dev, &ci, nullptr, &g.pcache) == VK_SUCCESS) {
        saved_cache_bytes = size;
        if (size) HLOG("vk", "Restored %zu bytes of PS5 pipeline cache", size);
        return;
    }
    g.pcache = VK_NULL_HANDLE;
    if (size) {
        ci.initialDataSize = 0;
        ci.pInitialData = nullptr;
        if (vkCreatePipelineCache(g.dev, &ci, nullptr, &g.pcache) != VK_SUCCESS) g.pcache = VK_NULL_HANDLE;
    }
}

bool pcache_write() {
    if (!g.pcache) return false;
    std::lock_guard<std::mutex> lk(g_pc_file_lk);
    const size_t room = cache_snapshot_budget();
    size_t available = 0;
    if (!room || vkGetPipelineCacheData(g.dev, g.pcache, &available, nullptr) != VK_SUCCESS) return false;
    static bool reported_size;
    if (!reported_size) {
        HLOG("vk", "PS5 pipeline cache query: %zu bytes available, %zu byte snapshot budget", available, room);
        reported_size = true;
    }
    if (available <= sizeof(VkPipelineCacheHeaderVersionOne)) return false;
    size_t n = std::min(available, room);
    if (n < saved_cache_bytes) return false;
    std::unique_ptr<unsigned char, decltype(&std::free)> bytes(
        static_cast<unsigned char *>(std::malloc(n)), std::free);
    if (!bytes) return false;
    const VkResult rc = vkGetPipelineCacheData(g.dev, g.pcache, &n, bytes.get());
    // Vulkan permits any returned VK_INCOMPLETE prefix to initialize another cache.
    if ((rc != VK_SUCCESS && rc != VK_INCOMPLETE) || n <= sizeof(VkPipelineCacheHeaderVersionOne) ||
        !compatible_pipeline_cache(bytes.get(), n) || n < saved_cache_bytes) return false;
    const std::string final = pcache_path(), part = final + ".part";
    FILE *f = std::fopen(part.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(bytes.get(), 1, n, f) == n;
    if (std::fclose(f) != 0) ok = false;
    if (!ok || std::rename(part.c_str(), final.c_str()) != 0) {
        std::remove(part.c_str());
        return false;
    }
    saved_cache_bytes = n;
    HLOG("vk", "Saved %zu of %zu bytes of PS5 pipeline cache", n, available);
    return true;
}

void pcache_save_later() {
    using namespace std::chrono;
    if ((!g.pc_dirty && !pcache_retry.load()) || steady_clock::now() - g.pc_saved < seconds(60)) return;
    if (!cache_snapshot_budget()) return;
    bool idle = false;
    if (!g_pc_saving.compare_exchange_strong(idle, true)) return;
    g.pc_dirty = 0;
    g.pc_saved = steady_clock::now();
    std::thread([] {
        pcache_retry.store(!pcache_write());
        g_pc_saving.store(false);
    }).detach();
}
