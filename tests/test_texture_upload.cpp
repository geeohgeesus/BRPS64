#include "../runtime/graphics/sar_memory_budget.h"
#include "sar_texture_upload.h"

#include <array>
#include <cassert>
#include <vector>

struct Entry {
    struct { std::uint64_t taille; } s;
};

int main() {
    using sar::MiB;
    // Measured on the base PS5 during the 2160p campaign.
    assert(sar::renderer_pressure(0, 2662 * MiB, 1682 * MiB, 3474 * MiB) == 0);
    assert(sar::renderer_pressure(0, 2662 * MiB, 3690 * MiB, 3721 * MiB) == 2);
    assert(sar::renderer_pressure(0, 2 * 1024 * MiB, 900 * MiB, 1024 * MiB) == 1);
    assert(sar::renderer_pressure(2, 2 * 1024 * MiB, 920 * MiB, 1024 * MiB) == 2);
    assert(sar::renderer_pressure(1, 1024 * MiB, 0, 0) == 1);
    assert(sar::renderer_pressure(1, 1088 * MiB, 0, 0) == 0);
    assert(sar::renderer_pressure(0, 768 * MiB, 0, 0) == 1);
    assert(sar::renderer_pressure(0, 511 * MiB, 0, 0) == 2);
    assert(sar::renderer_pressure(0, 2 * 1024 * MiB, 1025 * MiB, 1024 * MiB) == 2);
    assert(sar::reusable_image_bytes(0, 256 * MiB) == 256 * MiB);
    assert(sar::reusable_image_bytes(1, 256 * MiB) == 64 * MiB);
    assert(sar::reusable_image_bytes(1, 10 * MiB) == 10 * MiB);
    assert(sar::reusable_image_bytes(2, 256 * MiB) == 0);
    assert(sar_gpu_room(10, 100, 30, 60));
    assert(!sar_gpu_room(10, 100, 31, 60));
    assert(!sar_gpu_room(3913, 3915, 5, 64)); // Venom load at 2160p.
    // Corneria on a base PS5 reports the same physical pool across two heaps.
    assert(sar::shared_compiler_room(61 * MiB, 91 * MiB, 91 * MiB));
    assert(!sar::shared_compiler_room(43 * MiB, 64 * MiB, 64 * MiB));
    assert(!sar::shared_compiler_room(61 * MiB, 91 * MiB, 60 * MiB));
    assert(!sar::shared_compiler_room(8 * MiB, 91 * MiB, 91 * MiB));
    assert(!sar_gpu_room(UINT64_MAX - 2, UINT64_MAX, 8, 1));
    assert(sar_gpu_room(10, 0, 30, 60));
    // Replaying the same draw from the stage cache must keep its textures live.
    std::uint64_t color[] = {7, 0}, separate[] = {0, 11}, last = UINT64_MAX, uses[12] = {};
    auto touch = [&](std::uint64_t handle) { ++uses[handle]; };
    sar_touch_stage(18, last, color, separate, 2, touch);
    sar_touch_stage(18, last, color, separate, 2, touch);
    sar_touch_stage(19, last, color, separate, 2, touch);
    assert(uses[7] == 2 && uses[11] == 2 && uses[0] == 0);
    static_assert(((5504u + 255u) / 256u * 256u + 2752u) * 1024ull <= sar_material_block);
    SarPipelineRetries shaders;
    shaders.defer(19, 211);
    assert(!shaders.ready(19, 218) && shaders.ready(23, 212) && shaders.ready(19, 219));
    shaders.complete(19);
    assert(shaders.after.empty() && shaders.ready(19, 211));
    SarDeferredSamples denied;
    denied.defer(7, 100);
    denied.defer(7, 102);
    denied.defer(11, 103);
    assert(denied.keys.size() == 2 && !denied.expire(103));
    assert(denied.expire(104) && denied.keys.empty() && !denied.expire(105));
    std::vector<Entry> empty;
    assert(sar_idle_staging_fit(empty, 4, 8) == empty.size());
    std::array<Entry, 5> idle{{{{16}}, {{2}}, {{8}}, {{1}}, {{8}}}};
    assert(sar_idle_staging_fit(idle, 4, 4) == idle.size());
    assert(sar_idle_staging_fit(idle, 4, UINT64_MAX) == 4);
    assert(sar_idle_staging_fit(idle, 2, 8) == 1);
    assert(sar_idle_staging_fit(idle, 9, UINT64_MAX) == 0);
    assert(sar_idle_staging_fit(idle, 17, UINT64_MAX) == idle.size());

    SarTexturePressure pressure;
    assert(!pressure.take(0));
    pressure.request();
    pressure.request();
    assert(pressure.take(0));
    pressure.request();
    assert(!pressure.take(0));
    assert(pressure.take(1));
    assert(!pressure.take(2));
    pressure.request();
    assert(pressure.take(UINT64_C(0x100000002)));

    SarTexturePressure repeated;
    repeated.request();
    assert(repeated.take(20));
    repeated.finished(false);
    repeated.request();
    assert(!repeated.take(20) && !repeated.take(21) && repeated.take(22));
    repeated.finished(false);
    repeated.request();
    assert(!repeated.take(25) && repeated.take(26));
    repeated.finished(false);
    repeated.request();
    assert(!repeated.take(33) && repeated.take(34));
    repeated.finished(false);
    repeated.request();
    assert(!repeated.take(49) && repeated.take(50));
    repeated.finished(false);
    repeated.request();
    assert(!repeated.take(65) && repeated.take(66));
    repeated.finished(true);
    repeated.request();
    assert(repeated.take(67));
    repeated.finished(false);
    repeated.request();
    assert(repeated.take(1000)); // A later independent burst starts promptly.
    repeated.finished(false);
    repeated.request();
    assert(!repeated.take(1001) && repeated.take(1002));

    SarPendingTextureUpload retry;
    assert(!retry.due(0));
    assert(!retry.can_sample(true, false));
    assert(retry.can_sample(false, false) && retry.can_sample(true, true));
    retry.defer(0);
    assert(!retry.due(0) && !retry.due(3) && retry.due(4));
    retry.defer(UINT64_C(0x100000000));
    assert(!retry.due(UINT64_C(0x100000003)) && retry.due(UINT64_C(0x100000004)));
    retry.cancel();
    assert(!retry.due(UINT64_MAX));
    assert(!retry.can_sample(true, false));
    retry.uploaded();
    assert(retry.can_sample(true, false) && !retry.due(UINT64_MAX));
}
