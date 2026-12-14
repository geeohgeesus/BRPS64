#pragma once

#ifdef PS5_TARGET
#include <ps5platform/kernel.h>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <sys/mman.h>

namespace sar {

// CPU-readable direct memory owned by the game process. For a stack, reserve a
// larger, inaccessible virtual range and back only its middle with physical pages.
class CpuPages {
public:
    unsigned char* data = nullptr;
    size_t size = 0;

    CpuPages() = default;
    CpuPages(const CpuPages&) = delete;
    CpuPages& operator=(const CpuPages&) = delete;
    ~CpuPages() {
        if (!data) return;
        if (flexible) {
            munmap(mapping, mapping_size);
        } else {
            sceKernelMunmap(mapping, mapping_size);
            sceKernelReleaseDirectMemory(physical, size);
        }
    }

    bool uses_flexible_memory() const { return flexible; }

    // These CPU-only stacks can use either application heap. Prefer flexible
    // memory while at least half of it remains available for the native runtime.
    int32_t allocate_stack(size_t bytes) {
        constexpr size_t align = PS5_KERNEL_DIRECT_ALIGNMENT;
        if (data || !bytes || bytes > SIZE_MAX - 3 * align) return EINVAL;
        const size_t length = ((bytes + align - 1) / align) * align;
        size_t configured = 0;
        if (sceKernelConfiguredFlexibleMemorySize(&configured) == 0 && configured &&
            try_flexible_stack(length, configured / 2)) return 0;
        const int32_t direct_error = allocate(bytes, true);
        if (direct_error == 0) return 0;
        // The streaming renderer and direct stacks compete for physical pages.
        // A small emergency allocation must still leave a native heap reserve.
        if (try_flexible_stack(length, 64u << 20)) return 0;
        return direct_error;
    }

    int32_t allocate(size_t bytes, bool guards = false) {
        constexpr size_t align = PS5_KERNEL_DIRECT_ALIGNMENT;
        if (data || !bytes || bytes > SIZE_MAX - 3 * align) return EINVAL;
        const size_t length = ((bytes + align - 1) / align) * align;
        int64_t backing = 0;
        int32_t rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), length,
                                                   align, PS5_KERNEL_DIRECT_TYPE_CPU, &backing);
        if (rc != 0) return rc;

        void* reservation = nullptr;
        const size_t span = guards ? length + 2 * align : length;
        if (guards) {
            rc = sceKernelReserveVirtualRange(&reservation, span, 0, align);
            if (rc != 0) {
                sceKernelReleaseDirectMemory(backing, length);
                return rc;
            }
        }
        void* target = guards ? static_cast<unsigned char*>(reservation) + align : nullptr;
        void* mapped = target;
        rc = sceKernelMapDirectMemory(&mapped, length, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE,
                                      guards ? PS5_KERNEL_MAP_FIXED : 0, backing, align);
        if (rc != 0 || !mapped || (guards && mapped != target)) {
            if (rc == 0 && mapped) sceKernelMunmap(mapped, length);
            if (reservation) sceKernelMunmap(reservation, span);
            sceKernelReleaseDirectMemory(backing, length);
            return rc != 0 ? rc : ENOMEM;
        }
        data = static_cast<unsigned char*>(mapped);
        size = length;
        physical = backing;
        mapping = guards ? reservation : mapped;
        mapping_size = span;
        return 0;
    }

private:
    bool try_flexible_stack(size_t length, size_t reserve) {
        constexpr size_t guard = PS5_KERNEL_DIRECT_ALIGNMENT;
        const size_t span = length + 2 * guard;
        static std::mutex admission;
        std::lock_guard<std::mutex> lock(admission);
        size_t available = 0;
        if (sceKernelAvailableFlexibleMemorySize(&available) != 0 ||
            available < span || available - span < reserve) return false;
        void* base = mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED) return false;
        auto* middle = static_cast<unsigned char*>(base) + guard;
        if (mprotect(base, guard, PROT_NONE) != 0 || mprotect(middle + length, guard, PROT_NONE) != 0) {
            munmap(base, span);
            return false;
        }
        data = middle;
        size = length;
        mapping = base;
        mapping_size = span;
        flexible = true;
        return true;
    }

    bool flexible = false;
    int64_t physical = 0;
    void* mapping = nullptr;
    size_t mapping_size = 0;
};

} // namespace sar
#endif
