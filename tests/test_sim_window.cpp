#include "../runtime/include/br_sim_window.h"
#include "../runtime/include/br_flight_timing.h"
#include <cassert>
#include <cstdint>
#include <cstdio>

using namespace br_sim;
constexpr uint64_t ms = 1000000;
static void prime(Timeline &time) {
    time.complete(Part::update, {ms, 2*ms, 0});
    time.complete(Part::pass, {0, 3*ms, 0});
    assert(time.take().measured == 0);
}

int main() {
    // The same callback count and wall time can mean different bottlenecks.
    // Test 13 recorded 36 callbacks in 2.02 s, 36 late, peak gap 64.07 ms.
    // Vary the missing per-stage timestamps independently. These are fixtures.
    for (int slow = 0; slow < 5; ++slow) {
        Timeline t;
        prime(t);
        uint64_t last = 3*ms;
        for (int i=0; i<36; ++i) {
            const uint64_t period = i == 0 ? 64070000 : 55880000 + (i == 1 ? 130000 : 0);
            uint64_t lengths[]{ms,ms,ms,ms,ms};
            lengths[slow] += period - 5*ms;
            const uint64_t begin = last + lengths[0];
            const uint64_t job = begin + lengths[1], end = job + lengths[2] + lengths[3];
            t.complete(Part::events, {job, end, 0});
            t.complete(Part::other, {job, end, 0});
            t.complete(Part::update, {job, end, lengths[3]});
            t.complete(Part::pass, {begin, end + lengths[4], 0});
            last += period;
        }
        const Window w = t.take();
        assert(w.measured == 36 && w.late == 36 && !w.unmatched);
        assert(w.sum.total() == 2020*ms && w.slowest.total() == 64070000);
        const auto &p = w.slowest;
        const uint64_t peaks[] = {p.between,p.before,p.running,p.parked,p.after};
        for (int i=0; i<5; ++i) assert(peaks[i] == (i==slow ? 60070000 : ms));
    }

    Timeline t;
    prime(t);
    t.complete(Part::update, {7*ms, 25*ms, 14*ms});
    t.complete(Part::output, {0, 25*ms, 0});
    const auto first = t.take();
    assert(first.jobs.count == 1 && first.output.count == 1 && !first.measured);
    t.complete(Part::pass, {6*ms, 28*ms, 0});
    auto next = t.take();
    assert(next.measured == 1 && !next.late && !next.jobs.count);
    assert(next.sum.total() == 25*ms && next.sum.running == 4*ms && next.sum.parked == 14*ms);

    // Partial pass, two updates, invalid span, stale update from a different pass.
    t.complete(Part::pass, {30*ms, 35*ms, 0});
    t.complete(Part::update, {36*ms, 37*ms, 0});
    t.complete(Part::update, {38*ms, 39*ms, 0});
    t.complete(Part::pass, {35*ms, 40*ms, 0});
    t.complete(Part::update, {40*ms, 41*ms, 3*ms});
    t.complete(Part::update, {42*ms, 43*ms, 0});
    t.complete(Part::pass, {44*ms, 45*ms, 0});
    next = t.take();
    assert(next.unmatched == 4 && !next.measured && !next.late);

    // The simulation can await a nested controller without charging its
    // suspension to active execution. Both timers must survive the switch.
    BrFlightTimer task{};
    uint64_t run=0, parked=0;
    br_flight_begin(&task, 2);
    br_flight_begin(&task, 6);
    br_flight_park(&task, 9);
    br_flight_resume(&task, 100);
    assert(br_flight_end(&task, 102, &run, &parked) && run==5 && parked==91);
    assert(br_flight_end(&task, 119, &run, &parked) && run==26 && parked==91);
    return 0;
}
