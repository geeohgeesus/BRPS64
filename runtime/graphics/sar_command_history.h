#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <list>
#include <memory>
#include <unordered_map>
#include <vector>

#include "sar_command_list.h"

namespace sar {

// A page belongs to this application. Several packed lists can share it; the last
// surviving list releases it, even if the GPU has submitted other lists since.
struct CommandPage {
    unsigned char* data = nullptr;
    size_t size = 0;
    size_t used = 0;
#ifdef PS5_TARGET
    CpuPages pages;
#endif

    static std::shared_ptr<CommandPage> allocate(size_t bytes) {
        auto page = std::make_shared<CommandPage>();
#ifdef PS5_TARGET
        if (page->pages.allocate(bytes) != 0) return {};
        page->size = page->pages.size;
        page->data = page->pages.data;
#else
        page->size = bytes;
        page->data = static_cast<unsigned char*>(std::malloc(bytes));
        if (!page->data) return {};
#endif
        return page;
    }

    ~CommandPage() {
#ifndef PS5_TARGET
        std::free(data);
#endif
    }
};

// Keep the original 4096 handles, including handles the game submits more than once.
// Only a small window needs the expanded vectors used by the CPU and GPU workers.
// All access to the history is serialized by the caller's existing mutex.
template<class Op>
class CommandHistory {
public:
    using List = std::shared_ptr<CommandList<Op>>;
    explicit CommandHistory(size_t budget = 6u << 20) : budget(budget) {}
    CommandHistory(const CommandHistory&) = delete;
    CommandHistory& operator=(const CommandHistory&) = delete;

    void record(uint64_t handle, List list) {
        // Account for the partial block at the end of each hot deque as well.
        size_t heap = list->size() * sizeof(Op) + CommandBlockPool::block_bytes;
        for (const auto& op : *list) heap += op.blob.capacity();
        entries.emplace_back();
        auto added = std::prev(entries.end());
        added->handle = handle;
        added->count = list->size();
        added->heap = heap;
        added->hot = std::move(list);
        index.emplace(handle, added);
        if (first_hot == entries.end()) first_hot = added;
        hot_bytes += heap;
        if (entries.size() > 4096) {
            auto oldest = entries.begin();
            if (first_hot == oldest) ++first_hot;
            if (oldest->hot) hot_bytes -= oldest->heap;
            else packed_bytes -= oldest->packed;
            index.erase(oldest->handle);
            entries.erase(oldest);
        }
        while (hot_bytes > budget && first_hot != entries.end()) {
            if (!pack(*first_hot)) {
                ++allocation_failures;
                break; // The original list is still valid and can be submitted.
            }
            ++first_hot;
        }
    }

    List submit(uint64_t handle) {
        auto found = index.find(handle);
        if (found == index.end()) {
            ++misses;
            return {};
        }
        Entry& e = *found->second;
        if (e.hot) return e.hot;
        if (auto list = e.live.lock()) return list;
        auto list = std::make_shared<CommandList<Op>>(e.count);
        const unsigned char* src = e.start;
        Prior prior{};
        for (auto& op : *list) {
            take(src, &op.t, sizeof(op.t));
            const Op*& previous = prior[static_cast<size_t>(op.t) % prior.size()];
            const Op& base = previous ? *previous : initial();
            uint16_t mask;
            take(src, &mask, sizeof(mask));
            std::memcpy(op.a, base.a, sizeof(op.a));
            std::memcpy(op.f, base.f, sizeof(op.f));
            uint16_t widths = 0;
            if (mask & compact_words) take(src, &widths, sizeof(widths));
            for (unsigned i = 0; i < 7; ++i) {
                if (!(mask & (1u << i))) continue;
                if (mask & compact_words) {
                    uint64_t delta = 0;
                    take(src, &delta, size_t{1} << ((widths >> (2 * i)) & 3));
                    op.a[i] = base.a[i] ^ delta;
                } else {
                    take(src, &op.a[i], sizeof(op.a[i]));
                }
            }
            for (unsigned i = 0; i < 4; ++i)
                if (mask & (1u << (7 + i))) take(src, &op.f[i], sizeof(op.f[i]));
            if (mask & same_blob) {
                op.blob = base.blob;
            } else if (mask & blob_bit) {
                size_t bytes;
                take(src, &bytes, sizeof(bytes));
                op.blob.assign(src, src + bytes);
                src += bytes;
            }
            previous = &op;
        }
        e.live = list;
        ++restores;
        return list;
    }

    size_t heap_size() const { return hot_bytes; }
    size_t archive_size() const { return packed_bytes; }
    uint64_t restore_count() const { return restores; }
    uint64_t missed_count() const { return misses; }
    uint64_t failed_count() const { return allocation_failures; }
    size_t count() const { return entries.size(); }

private:
    struct Entry {
        uint64_t handle = 0;
        size_t count = 0, heap = 0, packed = 0;
        List hot;
        std::weak_ptr<CommandList<Op>> live;
        std::shared_ptr<CommandPage> page;
        unsigned char* start = nullptr;
    };

    static void put(unsigned char*& dst, const void* src, size_t n) {
        std::memcpy(dst, src, n);
        dst += n;
    }
    static void take(const unsigned char*& src, void* dst, size_t n) {
        std::memcpy(dst, src, n);
        src += n;
    }

    // Record only register words that changed since this opcode last appeared.
    // Each list starts with zero registers, so it can be submitted independently.
    // Opcode collisions share the same predictor on encode and decode.
    using Prior = std::array<const Op*, 128>;
    static constexpr uint16_t blob_bit = 1u << 11;
    static constexpr uint16_t compact_words = 1u << 12;
    static constexpr uint16_t same_blob = 1u << 13;
    static const Op& initial() {
        static const Op zero{};
        return zero;
    }

    static size_t encode(const CommandList<Op>& ops, unsigned char* dst) {
        Prior prior{};
        size_t total = 0;
        auto emit = [&](const void* data, size_t bytes) {
            if (dst) put(dst, data, bytes);
            total += bytes;
        };
        for (const auto& op : ops) {
            const Op*& previous = prior[static_cast<size_t>(op.t) % prior.size()];
            const Op& base = previous ? *previous : initial();
            uint16_t mask = 0, widths = 0;
            if (!op.blob.empty()) mask |= op.blob == base.blob ? same_blob : blob_bit;
            unsigned saving = 0;
            for (unsigned i = 0; i < 7; ++i) {
                const uint64_t delta = op.a[i] ^ base.a[i];
                if (!delta) continue;
                mask |= 1u << i;
                const unsigned code = delta <= UINT8_MAX ? 0 : delta <= UINT16_MAX ? 1 :
                                      delta <= UINT32_MAX ? 2 : 3;
                widths |= code << (2 * i);
                saving += sizeof(delta) - (1u << code);
            }
            if (saving > sizeof(widths)) mask |= compact_words;
            for (unsigned i = 0; i < 4; ++i)
                if (std::memcmp(&op.f[i], &base.f[i], sizeof(op.f[i]))) mask |= 1u << (7 + i);
            emit(&op.t, sizeof(op.t));
            emit(&mask, sizeof(mask));
            if (mask & compact_words) emit(&widths, sizeof(widths));
            for (unsigned i = 0; i < 7; ++i) {
                if (!(mask & (1u << i))) continue;
                if (mask & compact_words) {
                    const uint64_t delta = op.a[i] ^ base.a[i];
                    emit(&delta, size_t{1} << ((widths >> (2 * i)) & 3));
                } else {
                    emit(&op.a[i], sizeof(op.a[i]));
                }
            }
            for (unsigned i = 0; i < 4; ++i)
                if (mask & (1u << (7 + i))) emit(&op.f[i], sizeof(op.f[i]));
            if (mask & blob_bit) {
                const size_t bytes = op.blob.size();
                emit(&bytes, sizeof(bytes));
                emit(op.blob.data(), bytes);
            }
            previous = &op;
        }
        return total;
    }

    bool pack(Entry& e) {
        if (!e.hot->empty()) {
            if (!e.packed) e.packed = encode(*e.hot, nullptr);
            constexpr size_t page_size = 4u << 20;
            if (!current || e.packed > current->size - current->used) {
                auto next = CommandPage::allocate(std::max(page_size, e.packed));
                if (!next && e.packed < page_size) next = CommandPage::allocate(e.packed);
                if (!next) return false;
                current = std::move(next);
            }
            e.page = current;
            e.start = current->data + current->used;
            current->used += e.packed;
            encode(*e.hot, e.start);
        }
        e.live = e.hot;
        e.hot.reset();
        hot_bytes -= e.heap;
        packed_bytes += e.packed;
        return true;
    }

    const size_t budget;
    std::list<Entry> entries;
    typename std::list<Entry>::iterator first_hot = entries.end();
    std::unordered_map<uint64_t, typename std::list<Entry>::iterator> index;
    std::shared_ptr<CommandPage> current;
    size_t hot_bytes = 0, packed_bytes = 0;
    uint64_t restores = 0, misses = 0, allocation_failures = 0;
};

} // namespace sar
