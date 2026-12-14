#pragma once
#include <algorithm>
#include <cstdint>
#include <limits>

namespace sar {
// The packaged 2-D BC mip chain is stored largest first. Its tail can be
// uploaded independently when the full GPU image will not fit.
struct MaterialMipTail {
    uint32_t width, height, levels, first;
    uint64_t offset;
};

inline MaterialMipTail material_mip_tail(uint32_t width, uint32_t height, uint32_t levels,
                                         uint32_t bytes_per_block, uint32_t height_log2) {
    MaterialMipTail tail{width, height, std::clamp(levels, 1u, 16u), 0, 0};
    while (std::max(tail.width, tail.height) > 256 && tail.levels > 1) {
        const uint64_t row = ((uint64_t(tail.width) + 3) / 4) * bytes_per_block;
        const uint64_t rows = (uint64_t(tail.height) + 3) / 4;
        uint32_t block = 1u << std::min(height_log2, 4u);
        while (block > 1 && rows <= (block / 2) * 8) block >>= 1;
        const uint64_t tile_rows = 8u * block;
        tail.offset += ((row + 63) & ~uint64_t(63)) * ((rows + tile_rows - 1) & ~(tile_rows - 1));
        tail.width = std::max(1u, tail.width / 2);
        tail.height = std::max(1u, tail.height / 2);
        --tail.levels;
        ++tail.first;
    }
    return tail;
}

struct TextureLayout {
    int32_t width, height, depth;
    uint32_t target, levels, samples, bytes_per_unit, block_width;
    int64_t pitch;
    bool packaged, known_format;
    uint8_t block_height_log2;
};

// Each mip occupies whole 64-byte-wide GOBs. An array stores a complete mip
// chain per layer. BC formats measure dimensions in 4-by-4 blocks.
inline uint64_t texture_storage(const TextureLayout& b) {
    using Wide = unsigned __int128;
    auto align = [](Wide n, uint64_t a) -> Wide { return (n + a - 1) & ~Wide(a - 1); };
    const uint32_t width = std::max(1, b.width), height = std::max(1, b.height);
    const uint32_t depth = std::max(1, b.depth), levels = std::clamp(b.levels, 1u, 16u);
    const uint32_t samples = std::max(1u, b.samples);
    const uint32_t bytes = std::max(1u, b.bytes_per_unit);
    const uint32_t layers = b.target == 8 ? 6u : depth;
    Wide size;
    if (!b.known_format || b.target == 2 || samples > 1 || (b.pitch > 0 && levels > 1)) {
        // The renderer has no exact guest layout for 3-D, multisample, or
        // unknown formats. Retain a conservative bound for those cases.
        const Wide row = std::max(Wide(width) * std::max(8u, bytes),
                                  Wide(b.pitch > 0 ? b.pitch : 0));
        size = row * height * layers * samples * (levels > 1 ? 2 : 1);
    } else {
        const uint32_t unit = std::max(1u, b.block_width);
        Wide chain = 0;
        uint64_t layer_alignment = 512;
        for (uint32_t level = 0; level < levels; ++level) {
            const uint32_t w = std::max(1u, width >> level);
            const uint32_t h = std::max(1u, height >> level);
            const uint64_t row = ((uint64_t(w) + unit - 1) / unit) * bytes;
            const uint64_t rows = (uint64_t(h) + unit - 1) / unit;
            if (b.pitch > 0) {
                chain += Wide(std::max(row, uint64_t(b.pitch))) * rows;
            } else {
                uint32_t bh = b.packaged ? 1u << std::min<unsigned>(b.block_height_log2, 4) : 16u;
                while (bh > 1 && rows <= uint64_t(bh / 2) * 8) bh /= 2;
                if (!level) layer_alignment = uint64_t(bh) * 512;
                chain += align(row, 64) * align(rows, 8u * bh);
            }
        }
        size = align(chain, layer_alignment) * layers;
    }
    size = align(size, 65536);
    return size <= std::numeric_limits<uint64_t>::max() ? uint64_t(size) : 0;
}
} // namespace sar
