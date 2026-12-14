#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_set>
#include <unordered_map>

// A cached shader stage can be reused without revisiting its texture pool.
template <class Visit>
void sar_touch_stage(std::uint64_t frame, std::uint64_t& last, const std::uint64_t* textures,
                     const std::uint64_t* separate, std::size_t count, Visit visit) {
    if (last == frame) return;
    last = frame;
    for (std::size_t i = 0; i < count; ++i) {
        if (textures[i]) visit(textures[i]);
        if (separate[i]) visit(separate[i]);
    }
}

// Throttle each missing pipeline independently. A cached effect can still draw
// while another effect waits for compiler workspace.
struct SarPipelineRetries {
    std::unordered_map<std::uint64_t, std::uint64_t> after;
    bool ready(std::uint64_t key, std::uint64_t frame) const {
        auto it = after.find(key);
        return it == after.end() || frame >= it->second;
    }
    void defer(std::uint64_t key, std::uint64_t frame) { after[key] = frame + 8; }
    void complete(std::uint64_t key) { after.erase(key); }
};

// The commonly requested compressed images occupy 5,504 and 2,752 KiB after
// device alignment. Leave room to pack both into one shared allocation.
constexpr std::uint64_t sar_material_block = (8ull << 20) + (256ull << 10);

struct SarDeferredSamples {
    std::unordered_set<std::uint64_t> keys;
    std::uint64_t next = 0;

    void defer(std::uint64_t key, std::uint64_t frame) {
        if (keys.empty()) next = frame + 4;
        keys.insert(key);
    }
    bool expire(std::uint64_t frame) {
        if (keys.empty() || frame < next) return false;
        keys.clear();
        return true;
    }
};

// Available space is a moving budget on this shared-memory GPU. Check the
// request by subtraction so oversized allocations cannot wrap the comparison.
inline bool sar_gpu_room(std::uint64_t used, std::uint64_t budget, std::uint64_t size,
                         std::uint64_t reserve) {
    if (!budget) return true;
    const std::uint64_t free = used < budget ? budget - used : 0;
    return size <= free && reserve <= free - size;
}

// Only completed GPU submissions may supply entries to this pool.
template <class Pool>
std::size_t sar_idle_staging_fit(const Pool& idle, std::uint64_t needed, std::uint64_t largest) {
    std::size_t best = idle.size();
    for (std::size_t i = idle.size(); i-- > 0;) {
        const auto bytes = idle[i].s.taille;
        if (bytes < needed || bytes > largest) continue;
        if (bytes == needed) return i;
        if (best == idle.size() || bytes < idle[best].s.taille) best = i;
    }
    return best;
}

// The image layout and the presence of its packaged pixels are independent.
// A later guest GPU write owns the pixels and cancels any outstanding CPU upload.
struct SarPendingTextureUpload {
    std::uint64_t after = 0;
    bool pixels_ready = false;
    void uploaded() { pixels_ready = true; after = 0; }
    bool can_sample(bool compressed, bool gpu_owned) const {
        return !compressed || gpu_owned || pixels_ready;
    }
    void defer(std::uint64_t frame) { after = frame + 4; }
    void cancel() { after = 0; }
    bool due(std::uint64_t frame) const { return after && frame >= after; }
};

// A burst of failing descriptors may request recovery many times inside one draw.
// Defer it to a command boundary and coalesce further failures in that frame.
struct SarTexturePressure {
    bool pending = false;
    bool attempted = false;
    std::uint64_t last_frame = 0;
    unsigned interval = 1;
    static constexpr unsigned max_interval = 16;

    void request() { pending = true; }
    bool take(std::uint64_t frame) {
        const auto elapsed = frame - last_frame;
        if (!pending || (attempted && elapsed < interval)) return false;
        if (elapsed > max_interval) interval = 1;
        pending = false;
        attempted = true;
        last_frame = frame;
        return true;
    }

    // Leave a failed request pending until the next permitted frame. Productive
    // cleanup can run again next frame. An empty pass backs off up to 16 frames.
    void finished(bool reclaimed) {
        if (reclaimed) interval = 1;
        else if (interval < max_interval) interval *= 2;
    }
};
