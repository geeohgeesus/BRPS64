#include "sar_command_history.h"

#include <cassert>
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
int main() {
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
