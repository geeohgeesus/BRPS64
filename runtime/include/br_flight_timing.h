#pragma once
#include <stdint.h>
#include <time.h>

// Vehicle jobs can be nested and migrate to another worker while parked.
// These stamps live with the cooperative execution context, outside the
// persistent game image. Times use the host monotonic clock, in nanoseconds.
typedef struct BrFlightStamp {
    uint64_t start, paused;
} BrFlightStamp;
typedef struct BrFlightTimer {
    BrFlightStamp stack[8];
    uint64_t parked_at;
    unsigned depth;
} BrFlightTimer;

static inline uint64_t br_flight_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static inline void br_flight_begin(BrFlightTimer *t, uint64_t now) {
    if (t->depth < 8) {
        t->stack[t->depth].start = now;
        t->stack[t->depth].paused = 0;
    }
    ++t->depth;
}
static inline void br_flight_park(BrFlightTimer *t, uint64_t now) {
    if (t->depth) t->parked_at = now;
}
static inline void br_flight_resume(BrFlightTimer *t, uint64_t now) {
    if (t->parked_at && now >= t->parked_at) {
        for (unsigned i=0; i<t->depth && i<8; ++i)
            t->stack[i].paused += now - t->parked_at;
    }
    t->parked_at = 0;
}
static inline int br_flight_end(BrFlightTimer *t, uint64_t now, uint64_t *run, uint64_t *parked) {
    if (!t->depth || --t->depth >= 8) return 0;
    BrFlightStamp s = t->stack[t->depth];
    if (s.start > now || s.paused > now - s.start) return 0;
    *parked = s.paused;
    *run = now - s.start - s.paused;
    return 1;
}
