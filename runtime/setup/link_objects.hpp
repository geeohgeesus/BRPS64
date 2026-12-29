#pragma once
#include "../graphics/sar_cpu_pages.h"
#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <new>
#include <string>
#include <unistd.h>
#include <vector>

namespace barrel_setup {
// lld retains input pointers until lld_mem_clear. Each object used to keep
// its own file mapping alive throughout the link. Store validated objects
// in stable, aligned, CPU-only spans and close each input before opening
// the next. No per-file mappings persist while the linker runs.
class LinkObjects {
    struct Block {
#ifdef PS5_TARGET
        sar::CpuPages pages;
#else
        ~Block() { std::free(data); }
#endif
        unsigned char *data = nullptr;
        size_t capacity = 0, used = 0;
        bool allocate(size_t n) {
#ifdef PS5_TARGET
            if (pages.allocate(n)) return false;
            data = pages.data;
#else
            data = static_cast<unsigned char*>(std::malloc(n));
#endif
            capacity = n;
            return data != nullptr;
        }
    };
    std::vector<std::unique_ptr<Block>> blocks;
    size_t bytes_ = 0, current = 0;
    bool planned = false;
    static constexpr size_t padded_size(size_t n) { return (n + 16) & ~size_t(15); }
    bool add_block(size_t n) {
        std::unique_ptr<Block> block(new (std::nothrow) Block);
        if (!block || !block->allocate(n)) return false;
        blocks.emplace_back(std::move(block));
        return true;
    }
    unsigned char *reserve(size_t n) {
        while (current < blocks.size()) {
            auto& b = *blocks[current];
            if (n <= b.capacity - b.used) return b.data + b.used;
            ++current;
        }
        if (planned) return nullptr;
        // Legacy directories have no inventory. Only these grow on demand.
        if (!add_block(std::max(n, size_t{16}<<20)) &&
            (n >= (size_t{16}<<20) || !add_block(std::max(n, size_t{4}<<20)))) return nullptr;
        return blocks[current]->data;
    }
public:
    size_t count() const { return blocks.size(); }
    size_t bytes() const { return bytes_; }
    void clear() { blocks.clear(); bytes_ = current = 0; planned = false; }

    // Allocate before registering any inputs with lld. A fragmented heap can
    // use smaller spans, but an incomplete reservation never enters the loop.
    template<class Inputs> bool prepare(const Inputs& paths) {
        if (!blocks.empty() || paths.empty()) { errno=EINVAL; return false; }
        size_t total=0;
        for (const auto& ref : paths) {
            const size_t n=ref.bytes;
            if (!n) return true; // legacy module
            if (n < 64 || n > (size_t{256}<<20) ||
                    SIZE_MAX-total < padded_size(n)) { errno=EINVAL; return false; }
            total+=padded_size(n);
        }
#ifdef PS5_TARGET
        const auto limit=sceKernelGetDirectMemorySize();
        if (limit <= 0 || total > size_t(limit)) { errno=ENOMEM; return false; }
#endif
        if (!add_block(total)) {
            size_t left=0, remaining=total;
            for (const auto& ref : paths) {
                const size_t n=padded_size(ref.bytes);
                if (left<n) {
                    left=std::min(remaining,std::max(n,size_t{16}<<20));
                    if (!add_block(left)) {
                        const size_t small=std::min(remaining,std::max(n,size_t{4}<<20));
                        if (small==left || !add_block(small)) { clear(); errno=ENOMEM; return false; }
                        left=small;
                    }
                }
                left-=n;
                remaining-=n;
            }
        }
        planned=true;
        return true;
    }
    // A zero expected size is used by pre-inventory builds.
    const unsigned char *read_object(const std::string& path, size_t expected, size_t& length) {
        length = 0;
        const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW);
        if (fd < 0) return nullptr;
        struct Close { int fd; ~Close() { int saved=errno; close(fd); errno=saved; } } close_file{fd};
        const off_t end = lseek(fd, 0, SEEK_END);
        if (end < 0) return nullptr;
        if (end < 64 || end > (256 << 20) || (expected && expected != size_t(end))) {
            errno = EINVAL;
            return nullptr;
        }
        // One private descriptor per input, like the setup file verifier.
        // Read sequentially after rewinding the size check.
        if (lseek(fd, 0, SEEK_SET) != 0) return nullptr;
        const size_t size = size_t(end);
        const size_t padded = padded_size(size);
        unsigned char *dst = reserve(padded);
        if (!dst) { errno = ENOMEM; return nullptr; }
        size_t done = 0;
        while (done < size) {
            const ssize_t got = read(fd, dst+done, std::min(size-done, size_t{256}<<10));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) { if (!got) errno = EIO; return nullptr; }
            done += size_t(got);
        }
        if (std::memcmp(dst,"\177ELF",4) || dst[4]!=2 || dst[5]!=1 ||
            dst[16]!=1 || dst[17] || dst[18]!=62 || dst[19]) {
            errno=ENOEXEC;
            return nullptr;
        }
        std::memset(dst+size,0,padded-size);
        blocks[current]->used += padded;
        bytes_ += size;
        length = size;
        return dst;
    }
};
} // namespace barrel_setup
