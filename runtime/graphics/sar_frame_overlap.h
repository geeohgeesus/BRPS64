#pragma once
#include <cstdint>
#include "br_draw_work.h"

namespace sar {

// A full bank page on PS5 holds 512 sets of one layout. Request a small
// group at a time. Only unbound sets from this recording are handed out.
// On a short page retry just the caller's request before advancing the pool.
template<class Set, unsigned N = 32> struct BankBatch {
    static constexpr unsigned capacity = N;
    Set free[N];
    unsigned available = 0;
    void reset() { available = 0; }

    template<class Allocate>
    bool take(unsigned n, Set* out, Allocate allocate) {
        if (!n || n > N || !out) return false;
        if (available < n) {
            const unsigned need = n - available;
            const unsigned refill = N - available;
            if (allocate(refill, free + available)) {
                available = N;
            } else {
                if (need == refill || !allocate(need, free + available)) return false;
                available += need;
            }
        }
        for (unsigned i = 0; i < n; ++i) out[i] = free[--available];
        return true;
    }
};

// Sample the cost once per present, never per draw. A slow eight-frame
// window with at least 1152 draws per frame gets one early submission.
// On heavier frames the renderer can submit a second third if the queue
// already drained. A busy queue cancels subsequent attempts for the frame.
struct FrameOverlap {
    uint64_t start = 0, draws = 0;
    unsigned count = 0, threshold = 0, fps = 0;
    bool tried = false, first_sent = false;

    void present(uint64_t now_us, uint64_t total, unsigned hz) {
        tried = first_sent = false;
        if (!start || fps != hz || !hz || now_us <= start || now_us-start > 500000) {
            start = now_us;
            fps = hz;
            threshold = count = 0;
            draws = 0;
            return;
        }
        draws += total;
        if (++count < 8) return;
        const auto avg = draws / count;
        const bool late = (now_us - start) * hz > count * 1050000ull;
        if (avg < 1152) threshold = 0;
        else if (late || threshold) threshold = avg > 3072 ? 1024 : unsigned(avg / 3);
        start = now_us;
        draws = count = 0;
    }

    bool due(uint64_t in_buffer, uint64_t frame_draws = 0) {
        if (!threshold || tried || in_buffer < threshold) return false;
        tried = true;
        // A natural flush may already have divided the frame.
        if (first_sent && frame_draws > threshold * 5u / 2u) return false;
        return true;
    }

    void accepted() {
        if (!first_sent && threshold >= 512) {
            first_sent = true;
            tried = false;
        }
    }
};

} // namespace sar
