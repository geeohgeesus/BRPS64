#pragma once

#include <algorithm>
#include <cstdint>
#include <cstddef>

namespace sar {
constexpr std::uint64_t MiB = 1ULL << 20;
constexpr std::uint64_t compiler_workspace_bytes = 64 * MiB;
constexpr std::uint64_t transfer_arena_bytes = 32 * MiB;

// RADV divides a single PS5 memory pool between two Vulkan heaps. Shader
// compilation can use both. Leave space for its GPU code and the next draw.
inline bool shared_compiler_room(std::uint64_t local_free, std::uint64_t shared_free,
                                 std::uint64_t direct_free) {
    constexpr auto margin = 16 * MiB;
    return local_free >= margin && std::min(shared_free, direct_free) >= compiler_workspace_bytes + margin;
}

inline int direct_pressure(std::uint64_t available) {
    return available < 512 * MiB ? 2 : available < 1024 * MiB ? 1 : 0;
}

// Keep space for a pipeline compilation and one transfer arena. Require an
// additional arena before growing a cache again after a low-memory interval.
inline int renderer_pressure(int previous, std::uint64_t direct, std::uint64_t used, std::uint64_t budget) {
    const auto gpu_free = budget - std::min(used, budget);
    const auto critical_margin = previous == 2 ? transfer_arena_bytes : 0;
    const auto low_margin = previous > 0 ? transfer_arena_bytes : 0;
    if (direct < 512 * MiB + critical_margin ||
        (budget && gpu_free < compiler_workspace_bytes + transfer_arena_bytes + critical_margin)) return 2;
    if (direct < 1024 * MiB + low_margin ||
        (budget && gpu_free < budget / 100 * 15 + low_margin)) return 1;
    return 0;
}

inline std::uint64_t reusable_image_bytes(int pressure, std::uint64_t cap) {
    if (pressure == 2) return 0;
    return pressure == 1 ? std::min(cap, compiler_workspace_bytes) : cap;
}

// Keep one upload in reserve even while the compiler block is parked.
inline uint64_t material_reserve(bool parked) {
    return (parked ? 0 : compiler_workspace_bytes) + 16 * MiB;
}

inline bool compiler_in_danger(uint64_t used, uint64_t budget) {
    return budget && budget-std::min(budget,used) < compiler_workspace_bytes;
}

// Leave room for two overlapping transfers and one more large streaming
// burst, drawn only from cold recoverable materials. This is an eviction
// target, not a hard admission limit on visible textures or game memory.
inline uint64_t cold_target(bool parked) {
    return material_reserve(parked) + 3 * transfer_arena_bytes;
}
inline uint64_t cold_age(bool urgent, uint64_t free, bool parked, bool referenced) {
    const bool shortfall = free < material_reserve(parked) + transfer_arena_bytes;
    if (!referenced && (urgent || shortfall)) return 4;
    if (urgent) return 30;
    return shortfall ? 45 : 90;
}

// Preserve larger contiguous holes for later 5,504 KiB and 2,752 KiB images.
// Rank by total hole size after checking alignment. Never mix reserved blocks
// with the regular texture heap or use mip slots for full-size images.
template<class Block> bool can_lend_texture_block(const Block& b) {
    return b.mem && b.visible_reserve && !b.tail_only && !b.utilise;
}

struct TextureSlot {
    size_t block = SIZE_MAX;
    uint64_t start = 0, offset = 0, bytes = 0;
};
template<class Blocks> TextureSlot best_texture_slot(const Blocks& blocks, uint32_t type,
        uint64_t size, uint64_t alignment, bool reserved, bool tail) {
    TextureSlot best;
    if (!size || !alignment) return best;
    for (size_t i = 0; i < blocks.size(); ++i) {
        const auto& b = blocks[i];
        if (!b.mem || b.type != type || b.visible_reserve != reserved || (reserved && b.tail_only != tail)) continue;
        for (auto& span : b.trous) {
            const uint64_t start = span.first, bytes = span.second;
            if (bytes < size || (best.block != SIZE_MAX && bytes >= best.bytes) || bytes > UINT64_MAX - start) continue;
            const auto rem = start % alignment;
            const auto pad = rem ? alignment - rem : 0;
            if (pad > bytes-size) continue;
            best = {i,start,start+pad,bytes};
            if (bytes == size) return best;
        }
    }
    return best;
}

// Do not drain the GPU for every failed texture retry. Outside a true
// emergency, reclamation follows the normal submission timeline.
struct RecoveryFence {
    uint64_t frame = 0;
    bool waited = false;
    bool needed(uint64_t now, bool critical, bool reclaimable) {
        if (!critical || !reclaimable || (waited && now-frame < 8)) return false;
        waited = true;
        frame = now;
        return true;
    }
};

// Revisit only materials requested by a draw. A higher budget shortens
// outstanding low-memory backoffs without granting a burst of uploads.
inline unsigned material_delay(bool room) { return room ? 4u : 24u; }
struct MaterialRecovery {
    bool room = false;
    unsigned attempts = 0;
    void begin(bool available) { room = available; attempts = 0; }
    bool take(uint64_t now, uint64_t& retry) {
        if (attempts >= (room ? 2u : 1u)) return false;
        if (now < retry && (!room || retry-now <= material_delay(true))) return false;
        ++attempts;
        retry = now + material_delay(room);
        return true;
    }
};

// Direct-mapped hints store indices only. A retired range, a larger binding,
// or an insertion that moves an index must always fall back to the full lookup.
struct WindowHints {
    struct Hint { uint64_t generation = 0; std::size_t index = 0; };
    Hint slots[128]{};
    Hint& slot(uint64_t addr) { return slots[((addr >> 22) ^ (addr >> 29)) & 127]; }
    template<class Pools>
    std::size_t lookup(uint64_t addr, uint64_t size, uint64_t generation, const Pools& pools) {
        auto h = slot(addr);
        if (h.generation!=generation || h.index>=pools.size()) return SIZE_MAX;
        const auto& p = pools[h.index];
        return addr>=p.base && size<=p.size && addr-p.base<=p.size-size ? h.index : SIZE_MAX;
    }
    void remember(uint64_t addr, uint64_t generation, std::size_t index) {
        slot(addr) = {generation,index};
    }
};
} // namespace sar
