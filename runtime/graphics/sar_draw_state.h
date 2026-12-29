#pragma once
#include <cstdint>

namespace sar {
// Owned by Vk::Dyn, reset by every begin-command-buffer and external renderer.
// Graphics and compute bindings belong to separate Vulkan bind points.
template<class Pipeline, class Layout, class Set, class Buffer> struct DrawBindings {
    Pipeline pipeline{};
    Layout layout{};
    Set sets[3]{};
    struct Range { unsigned first, count; };
    struct Stream { Buffer buffer{}; uint64_t offset = 0; };
    Stream vertices[32]{}, index{};
    unsigned type = 0;
    bool bind_pipeline(Pipeline next) {
        if (next == pipeline) return false;
        pipeline = next;
        return true;
    }
    // These three sets have no dynamic offsets. Rebind the entire range on
    // layout change. Otherwise bind only the span of changed descriptors.
    Range bind_sets(Layout next, const Set (&values)[3]) {
        unsigned first = 3, end = 0;
        for (unsigned i = 0; i < 3; ++i) {
            if (layout == next && sets[i] == values[i]) continue;
            if (i < first) first = i;
            end = i + 1;
            sets[i] = values[i];
        }
        layout = next;
        return end ? Range{first, end-first} : Range{0,0};
    }
    bool bind_vertex(unsigned slot, Buffer b, uint64_t o) {
        if (slot >= 32) return true;
        auto& v = vertices[slot];
        if (v.buffer == b && v.offset == o) return false;
        v = {b,o};
        return true;
    }
    bool bind_index(Buffer b, uint64_t o, unsigned format) {
        if (index.buffer == b && index.offset == o && type == format) return false;
        index = {b,o};
        type = format;
        return true;
    }
};
} // namespace sar
