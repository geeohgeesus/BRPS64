#pragma once
#include <cstdint>
#include <cstring>

namespace sar {

// The host owns the fixed guest mapping. An unmapped range must keep the
// original implementation, including its memory handling. x0 stays intact.
template<class Valid>
inline bool copy_mapped(uint64_t dst, uint64_t src, uint64_t size, Valid valid) {
    if (!size) return true;
    if (!valid(dst, size) || !valid(src, size)) return false;
    std::memmove(reinterpret_cast<void*>(uintptr_t(dst)),
                 reinterpret_cast<const void*>(uintptr_t(src)), size_t(size));
    return true;
}

// Only banks 0 through 30 have consecutive single-buffer bindings with
// identical flags. The debug storage buffer at 31 is a different type.
inline int uniform_run(const int *banks, int count) {
    if (count <= 0) return 0;
    int n = 1;
    if (unsigned(banks[0]) >= 31u) return n;
    while (n < count && banks[0]+n < 31 && banks[n] == banks[0]+n) ++n;
    return n;
}

// Keep a bounded working set for alternating draws. A hash only selects a
// candidate. Every binding, buffer, offset and range must match before reuse.
// Each stage has one layout and a recording owns all the sets in its pool.
template<class Info, class Set> struct UniformSets {
    static constexpr int limit = 12;
    struct Entry {
        uint64_t generation = 0;
        int count = 0;
        int bindings[limit];
        Info descriptors[limit];
        Set set{};

        bool matches(uint64_t gen, int n, const int *banks, const Info *info) const {
            return gen && gen == generation && count == n &&
                !std::memcmp(bindings, banks, sizeof(int)*n) &&
                !std::memcmp(descriptors, info, sizeof(Info)*n);
        }
        void store(uint64_t gen, int n, const int *banks, const Info *info, Set value) {
            std::memcpy(bindings, banks, sizeof(int)*n);
            std::memcpy(descriptors, info, sizeof(Info)*n);
            generation = gen;
            count = n;
            set = value;
        }
    } slots[32]{};
    Entry *candidate(int n, const int *banks, const Info *info) {
        if (n < 1 || n > limit) return nullptr;
        uint32_t hash = unsigned(n);
        for (int i=0; i<n; ++i)
            hash = hash*33u + unsigned(banks[i]) + uint32_t(info[i].offset);
        return &slots[(hash*2654435769u) >> 27];
    }
};

// The padded texture bank must be byte-identical to clearing the whole
// block before copying. Write each byte of the mapped ring just once.
inline void texture_block(uint8_t *dst, const void *tex, const void *img,
                          const void *sep, const void *samplers) {
    std::memset(dst, 0, 0x20);
    std::memcpy(dst+0x20, tex, 0x100);
    std::memcpy(dst+0x120, img, 0x40);
    std::memset(dst+0x160, 0, 8);
    std::memcpy(dst+0x168, sep, 0x200);
    std::memset(dst+0x368, 0, 0x200);
    std::memcpy(dst+0x568, samplers, 0x100);
    std::memset(dst+0x668, 0, 0x18);
}
} // namespace sar
