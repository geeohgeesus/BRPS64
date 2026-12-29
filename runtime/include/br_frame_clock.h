#pragma once
#include <stdint.h>

// Frame notifications and the virtual display use the same monotonic tick grid.
// Skip elapsed refreshes after a stall instead of issuing a burst of old ticks.
static inline uint64_t br_next_refresh(uint64_t now, uint64_t period) {
    return now - now % period + period;
}

#ifdef __cplusplus
namespace sar {
// The presenter, render stats and command timings all run on the submission
// thread. Start their 120-image windows at the first visible game texture.
struct PaceWindow { bool start, report; };
inline thread_local PaceWindow pace_window{};

struct FrameRec { uint64_t num = 0, queued = 0, shown = 0; };

// The ring is chronological, but the GPU can queue displays ahead of 'now'.
// Remove those from the available range BEFORE limiting it to the caller's count.
struct DisplayHistory {
    FrameRec frames[16]{};
    uint64_t count = 0;
    void push(uint64_t frame, uint64_t queued, uint64_t shown) {
        frames[count++ % 16] = {frame, queued, shown};
    }
    uint32_t read(uint64_t now, uint64_t period, uint64_t *output, int requested) const {
        const auto first = count > 16 ? count - 16 : 0;
        auto end = count;
        while (end > first && frames[(end - 1) % 16].shown > now) --end;
        const uint32_t available = static_cast<uint32_t>(end - first);
        if (!output || requested <= 0) return available;
        const auto n = available < uint32_t(requested) ? available : uint32_t(requested);
        for (uint32_t i = 0; i < n; ++i) {
            const auto& r = frames[(end - n + i) % 16];
            auto *e = output + 5 * i;
            e[0] = 2; e[1] = r.num; e[2] = 0; e[3] = r.shown; e[4] = r.shown + period;
        }
        return n;
    }
};
} // namespace sar
#endif
