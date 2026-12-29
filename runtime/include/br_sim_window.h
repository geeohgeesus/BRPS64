#pragma once
#include <cstdint>

// All times are monotonic nanoseconds. A pass is the simulation scheduler
// invocation. Its update can run on a different worker and suspend on a fiber.
// Event work and rendering can overlap the update. Never add their elapsed
// times to the serial path. Caller serializes these short bookkeeping methods.
namespace br_sim {

enum class Part { pass, update, events, other, output };

struct Span {
    uint64_t begin = 0, end = 0, parked = 0;
    bool valid() const { return end >= begin && parked <= end - begin; }
    uint64_t length() const { return end - begin; }
};

struct Breakdown {
    uint64_t between = 0, before = 0, running = 0, parked = 0, after = 0;
    uint64_t total() const { return between + before + running + parked + after; }
    void add(const Breakdown& t) {
        between += t.between;
        before += t.before;
        running += t.running;
        parked += t.parked;
        after += t.after;
    }
};

struct Work {
    unsigned count = 0;
    uint64_t wall = 0, parked = 0;
    void add(Span s) { ++count; wall += s.length(); parked += s.parked; }
};

struct Window {
    unsigned passes = 0, unmatched = 0, measured = 0, late = 0;
    Breakdown sum{}, slowest{};
    Work jobs{}, events{}, other{}, output{};
};

class Timeline {
    Window current{};
    Span job{};
    uint64_t last_end = 0;
    unsigned jobs_since_pass = 0;
    bool anchored = false;
public:
    void complete(Part part, Span s) {
        if (!s.valid()) {
            ++current.unmatched;
            if (part == Part::pass || part == Part::update) {
                anchored = false;
                jobs_since_pass = 0;
            }
            return;
        }
        switch (part) {
        case Part::events: current.events.add(s); return;
        case Part::other: current.other.add(s); return;
        case Part::output: current.output.add(s); return;
        case Part::update:
            job = s;
            current.jobs.add(s);
            ++jobs_since_pass;
            return;
        case Part::pass: break;
        }
        ++current.passes;
        // The scheduler waits on exactly one update during normal play.
        // Never infer a queue delay by matching unrelated calls after a pause.
        const bool matched = jobs_since_pass == 1 && s.begin <= job.begin &&
                             job.end <= s.end && (!anchored || last_end <= s.begin);
        if (!matched) {
            ++current.unmatched;
        } else if (anchored) {
            const Breakdown t{s.begin - last_end, job.begin - s.begin,
                              job.length() - job.parked, job.parked, s.end - job.end};
            ++current.measured;
            if (t.total() > 25000000) ++current.late;
            current.sum.add(t);
            if (t.total() > current.slowest.total()) current.slowest = t;
        }
        last_end = s.end;
        anchored = matched;
        jobs_since_pass = 0;
    }

    Window take() {
        const Window result = current;
        current = {};
        // A presentation boundary can fall between the job and its parent.
        return result;
    }
};
} // namespace br_sim
