#pragma once

#include <algorithm>
#include <cstdint>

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
} // namespace sar
