// Only the submission thread owns the shader and library maps. The worker
// receives one live, immutable shader module. The device cache uses Vulkan's
// internal synchronization, as it does for the cache snapshot writer.
struct ShaderWarmup {
    std::vector<std::string> plan;
    std::string directory, log;
    size_t next = 0;
    unsigned made = 0, failed = 0, needed = 0;
    bool scanned = false, active = false, done = false;
    pthread_t thread{};
    std::atomic<bool> finished{false};
    VkShaderModule module = VK_NULL_HANDLE;
    VkPipeline result = VK_NULL_HANDLE;
    static void* work(void* ptr) {
        auto& self = *static_cast<ShaderWarmup*>(ptr);
        if (!self.module) self.plan = sar::shader_plan(self.directory, self.log);
        else self.result = create_fs_library(self.module, true);
        self.finished.store(true, std::memory_order_release);
        return nullptr;
    }
    void launch(VkShaderModule m) {
        module = m;
        result = VK_NULL_HANDLE;
        finished.store(false,std::memory_order_relaxed);
        active = pthread_create(&thread,nullptr,work,this) == 0;
        if (!active) {
            HLOG("vk","Background shader worker unavailable, using on-demand creation");
            done = true;
        }
    }
    void collect(VkShaderModule wanted = VK_NULL_HANDLE) {
        if (!active) return;
        const bool ready = finished.load(std::memory_order_acquire);
        if (!ready && (!wanted || wanted != module)) return;
        if (!ready) ++needed;
        pthread_join(thread,nullptr);
        active = false;
        if (!module) {
            scanned = true;
            HLOG("vk","Shader warmup queued %zu candidates from the local build",plan.size());
        } else if (result) {
            if (!g.lib_fs.emplace((uint64_t)module,result).second) vkDestroyPipeline(g.dev,result,nullptr);
            else { ++made; ++g.pc_dirty; }
        } else ++failed; // No failed entry is cached. The normal draw can retry.
    }
    void advance(uint64_t frame) {
        if (done || !g.gpl || !g.libs_sur_demande) return;
        collect();
        if (active || frame % 3) return;
        if (!scanned) {
            directory = cache_dir();
            log = exe_dir()+"logs/boot.log";
            launch(VK_NULL_HANDLE);
            return;
        }
        if (next >= plan.size()) {
            done = true;
            HLOG("vk","Shader warmup complete: %u ready, %u foreground joins, %u deferred", made,needed,failed);
            return;
        }
        uint64_t used=0, budget=0;
        if (!vram_usage(&used,&budget) || !budget || !sar_gpu_room(used,budget,0,256*sar::MiB) ||
            ps5_direct_headroom() < 384*sar::MiB || texture_pressure.pending) return;
        const auto& hash = plan[next++];
        ShaderMod* sm = get_shader(hash);
        if (sm && sm->model==4 && !g.lib_fs.count((uint64_t)sm->mod)) launch(sm->mod);
    }
};
ShaderWarmup shader_warmup;
