#include "sar_command_history.h"

#include <cassert>
#include <chrono>
#include <thread>
#include <cstdint>
#include <cstring>

struct Op {
    uint8_t t;
    uint64_t a[7];
    float f[4];
    std::vector<uint8_t> blob;
};
using History = sar::CommandHistory<Op>;
static History::List make(unsigned seed, size_t count) {
    auto list = std::make_shared<sar::CommandList<Op>>(count);
    for (size_t i = 0; i < count; ++i) {
        auto& op = (*list)[i];
        op.t = (seed + i) % 255;
        for (auto& v : op.a) v = 0xfeed000000000000ull + seed + 3 * i;
        for (auto& v : op.f) v = (float(seed) - float(i)) / 3.0f;
        op.blob.assign((seed + i) % 22, static_cast<uint8_t>(seed ^ i));
    }
    return list;
}
static void same(const History::List& a, const History::List& b) {
    assert(a && b && a->size() == b->size());
    for (size_t i = 0; i < a->size(); ++i) {
        auto& x = (*a)[i]; auto& y = (*b)[i];
        assert(x.t == y.t && !std::memcmp(x.a, y.a, sizeof(x.a)));
        assert(!std::memcmp(x.f, y.f, sizeof(x.f)) && x.blob == y.blob);
    }
}
static void test_background() {
    std::mutex lock;
    sar::CommandHistory<Op,74> h(0, &lock);
    History::List in_flight;
    for (unsigned id=1; id<=4300; ++id) {
        auto list = make(id, 80);
        (*list)[0].t = (*list)[1].t = 74;
        (*list)[1].a[0] = (*list)[0].a[0];
        auto heap = h.prepare(list);
        std::lock_guard<std::mutex> guard(lock);
        h.publish(id, std::move(list), heap);
        auto pending = h.submit(id);
        assert(pending && pending->fences.size() >= 2 && pending->fences[0] == pending->fences[1]);
        if (id == 1) in_flight = pending;
    }
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    for (;;) {
        {
            std::lock_guard<std::mutex> guard(lock);
            if (h.heap_size() == 0) break;
        }
        assert(std::chrono::steady_clock::now() < end);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::lock_guard<std::mutex> guard(lock);
    assert(h.background_count() && h.count() == 4096 && !h.failed_count());
    assert(in_flight->size()==80 && !h.submit(204));
    for (unsigned id : {205u, 256u, 1555u, 4299u, 4300u}) {
        auto expected = make(id, 80);
        (*expected)[0].t = (*expected)[1].t = 74;
        (*expected)[1].a[0] = (*expected)[0].a[0];
        h.prepare(expected);
        auto replay = h.submit(id);
        same(replay, expected);
        assert(replay->fences == expected->fences && h.submit(id) == replay);
    }
    assert(h.restore_count() >= 4);
}

static void test_backpressure() {
    std::mutex lock;
    for (int pass=0; pass<8; ++pass) {
        History h(0, &lock, 32768);
        {
            std::lock_guard<std::mutex> guard(lock);
            for (unsigned id=1; id<=41; ++id) h.record(id,make(id,180));
            assert(h.foreground_count() && h.heap_size() <= 32768);
            same(h.submit(1),make(1,180));
        }
        // Allow outstanding work to race with the next eviction and shutdown.
        std::this_thread::yield();
        std::lock_guard<std::mutex> guard(lock);
        h.record(42,make(42,3000));
        same(h.submit(42),make(42,3000));
        h.record(43,make(43,30));
    }
}

int main() {
    test_background();
    test_backpressure();
    for (unsigned capacity : {0u,1024u*1024}) {
        sar::CommandHistory<Op, 74> commands(capacity);
        auto list = std::make_shared<sar::CommandList<Op>>(8);
        for (auto& op : *list) { op.t=74; op.a[0]=0; }
        (*list)[0].a[0]=91;
        (*list)[2].a[0]=98;
        (*list)[4].a[0]=91;
        (*list)[6].a[0]=11; (*list)[6].t=73;
        commands.record(1,std::move(list));
        const std::vector<uint64_t> expected{91,98,91};
        for (unsigned repeat=0;repeat<3;++repeat) {
            auto one=commands.submit(1);
            auto two=commands.submit(1);
            assert(one && one==two && one->fences==expected);
        }
        assert(commands.restore_count()==(capacity ? 0 : 3));
    }
    // Rendering repeatedly binds similar state for each draw. Restore all bits,
    // including fields the opcode ignores and the sign of floating-point zero.
    // Growing a live recording must not reallocate or copy its existing commands.
    sar::CommandList<Op> recording;
    recording.emplace_back();
    Op* first = &recording.front();
    first->a[0] = 0x51;
    for (unsigned i = 0; i < 18000; ++i) recording.emplace_back();
    assert(&recording.front() == first && first->a[0] == 0x51);
    History sparse(0);
    auto draws = std::make_shared<sar::CommandList<Op>>(8192);
    for (size_t i = 0; i < draws->size(); ++i) {
        Op& op = (*draws)[i];
        op.t = (i % 3 == 1) ? 129 : static_cast<uint8_t>(i % 3); // a predictor collision
        op.a[0] = 0xbadc0ffee0000000ull + i;
        op.a[3] = 1u << (i % 3);
        uint32_t bits = (i % 11) ? 0x80000000u : 0x7fc00123u;
        std::memcpy(&op.f[2], &bits, sizeof(bits));
        if (i % 500 == 0) op.blob.assign(257, static_cast<uint8_t>(i));
    }
    auto expected = std::make_shared<sar::CommandList<Op>>(*draws);
    sparse.record(1, std::move(draws));
    same(sparse.submit(1), expected);
    assert(sparse.restore_count() == 1 && sparse.archive_size() < expected->size() * 24);

    // Repeated material payloads are common. Check restored bytes after an
    // intervening entry with the same predictor slot and all four word widths.
    History materials(0);
    auto source = make(13, 180);
    for (size_t i = 0; i < source->size(); ++i) {
        auto& op = (*source)[i];
        op.t = (i % 3 == 2) ? 129 : 1;
        for (unsigned j = 0; j < 7; ++j) op.a[j] = (i + j) << ((j % 4) * 16);
        op.blob.assign(400, (i == 95 || i == 96) ? 0xd3 : 0x46);
    }
    auto expected_materials = std::make_shared<sar::CommandList<Op>>(*source);
    materials.record(2, std::move(source));
    same(materials.submit(2), expected_materials);
    assert(materials.archive_size() < expected_materials->size() * 72);

    History history(24576);
    auto queued = make(5, 160);
    history.record(1, queued);
    assert(history.submit(1) == queued);
    history.record(2, make(6, 160));
    assert(history.submit(1) == queued); // The GPU still owns this list.
    queued.reset();
    same(history.submit(1), make(5, 160));
    assert(history.restore_count() == 1);
    // A cold list can receive its first submission after several pages have turned over.
    for (unsigned h = 3; h < 700; ++h) history.record(h, make(h, 300));
    assert(history.heap_size() <= 24576 && history.archive_size() > (1u << 20));
    same(history.submit(2), make(6, 160));
    auto again = history.submit(3);
    assert(history.submit(3) == again);
    // Also exercise a larger-than-page list, empty lists, and original FIFO expiry.
    history.record(700, make(700, 58000));
    same(history.submit(700), make(700, 58000));
    for (unsigned h = 701; h <= 4800; ++h) history.record(h, make(h, 0));
    assert(history.count() == 4096 && !history.submit(704));
    assert(history.submit(705)->empty());
    same(again, make(3, 300));
    assert(history.missed_count() == 1 && history.failed_count() == 0);
}
