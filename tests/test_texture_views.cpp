#include "sar_texture_views.h"

#include <array>
#include <cassert>
#include <thread>

struct View {
    std::uint32_t flags = 0, format = 0, layer = 0;
    std::uint8_t swizzle[4]{};
};

int main() {
    SarTextureViews<View> views;
    // Unaligned guest storage with sentinels around the full eight-byte ABI.
    std::array<unsigned char, 10> guest{};
    guest.front() = 19;
    guest.back() = 23;
    auto* address = guest.data() + 1;
    View out;
    assert(!views.read(nullptr, out) && !views.read(address, out));
    assert(views.reset(address) == 1);
    assert(views.read(address, out) && out.flags == 0);
    const auto set_format = [](View& v) { v.flags |= 1; v.format = 0xfedcba98; };
    views.update(address, set_format);
    auto copy = guest;
    views.update(copy.data() + 1, [](View& v) {
        v.flags |= 24;
        v.layer = 0x98765432;
        v.swizzle[3] = 0xff;
    });
    assert(views.read(address, out) && out.flags == 1 && out.layer == 0);
    views.reset(address);
    assert(views.read(copy.data() + 1, out) && out.flags == 25 &&
           out.format == 0xfedcba98 && out.layer == 0x98765432 && out.swizzle[3] == 0xff);

    for (int i = 0; i < 1000000; ++i) {
        views.reset(address);
        views.update(address, set_format);
    }
    assert(views.size() == 3 && guest.front() == 19 && guest.back() == 23);

    std::uint64_t unknown = UINT64_C(0x54565731fffffffe);
    assert(!views.read(&unknown, out));
    views.update(&unknown, set_format);
    assert(views.read(&unknown, out) && out.flags == 1 && out.layer == 0);

    // Existing raw guest copies must remain valid as the state index grows.
    std::thread workers[4];
    for (auto& worker : workers) {
        worker = std::thread([&] {
            std::uint64_t token = 0;
            for (unsigned i = 1; i <= 4096; ++i) {
                views.reset(&token);
                views.update(&token, [i](View& v) { v.layer = i; });
                View readback;
                assert(views.read(&token, readback) && readback.layer == i);
            }
        });
    }
    for (auto& worker : workers) worker.join();
    assert(views.size() == 4099);
    assert(views.read(copy.data() + 1, out) && out.swizzle[3] == 0xff);
}
