#pragma once

#include "sar_cpu_pages.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <vector>

namespace sar {

// libc++ stores a deque of draw operations in 4 KiB blocks. Reserve a working
// set while the title has headroom, then recycle only blocks whose owner has
// released them. The GPU worker can retain a list after it leaves the history.
class CommandBlockPool {
public:
    static constexpr std::size_t block_bytes = 4096;
    static constexpr std::size_t target_bytes = 20u << 20;

    void* acquire() {
        std::call_once(initialized, [this] {
            for (std::size_t bytes = target_bytes; bytes >= (2u << 20); bytes /= 2) {
#ifdef PS5_TARGET
                if (pages.allocate(bytes) == 0) base = pages.data;
#else
                backing.reset(new (std::nothrow) unsigned char[bytes]);
                base = backing.get();
#endif
                if (base) {
                    count = bytes / block_bytes;
                    break;
                }
            }
        });
        std::lock_guard<std::mutex> guard(lock);
        if (free_blocks) {
            Node* block = free_blocks;
            free_blocks = block->next;
            return block;
        }
        if (issued == count) return nullptr;
        return base + issued++ * block_bytes;
    }

    bool release(void* ptr) {
        auto start = reinterpret_cast<std::uintptr_t>(base);
        auto addr = reinterpret_cast<std::uintptr_t>(ptr);
        if (addr < start || addr - start >= count * block_bytes) return false;
        std::lock_guard<std::mutex> guard(lock);
        free_blocks = new (ptr) Node{free_blocks};
        return true;
    }

private:
    struct Node { Node* next; };
#ifdef PS5_TARGET
    CpuPages pages;
#else
    std::unique_ptr<unsigned char[]> backing;
#endif
    std::once_flag initialized;
    std::mutex lock;
    unsigned char* base = nullptr;
    std::size_t issued = 0, count = 0;
    Node* free_blocks = nullptr;
};

inline CommandBlockPool command_blocks;

template<class Op, class T = Op>
struct CommandAllocator {
    using value_type = T;
    using is_always_equal = std::true_type;
    template<class U> struct rebind { using other = CommandAllocator<Op, U>; };
    CommandAllocator() = default;
    template<class U> CommandAllocator(const CommandAllocator<Op, U>&) noexcept {}

    T* allocate(std::size_t n) {
        if constexpr (std::is_same_v<T, Op> && alignof(T) <= alignof(std::max_align_t)) {
            if (n != 0 && n <= CommandBlockPool::block_bytes / sizeof(T))
                if (void* block = command_blocks.acquire()) return static_cast<T*>(block);
        }
        return std::allocator<T>{}.allocate(n);
    }
    void deallocate(T* p, std::size_t n) noexcept {
        if constexpr (std::is_same_v<T, Op> && alignof(T) <= alignof(std::max_align_t)) {
            if (n != 0 && n <= CommandBlockPool::block_bytes / sizeof(T) && command_blocks.release(p)) return;
        }
        std::allocator<T>{}.deallocate(p, n);
    }
    template<class U> bool operator==(const CommandAllocator<Op, U>&) const noexcept { return true; }
    template<class U> bool operator!=(const CommandAllocator<Op, U>&) const noexcept { return false; }
};

template<class Op>
struct CommandList final : std::deque<Op, CommandAllocator<Op>> {
    using std::deque<Op, CommandAllocator<Op>>::deque;
    // Immutable after publication. Repeated fences matter, even for one sync.
    std::vector<uint64_t> fences;
};

} // namespace sar
