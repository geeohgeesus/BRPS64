#include "ps5host.h"

#include <ps5platform/kernel.h>

#include <stdint.h>
#include <stdio.h>

static void release_range(void *va, size_t len, int32_t rc) {
    if (rc == 0 && va) {
        sceKernelMunmap(va, len);
    }
}

void ps5_probe_memory(void) {
    int64_t dmem = sceKernelGetDirectMemorySize();
    size_t avail = 0;
    size_t configured = 0;
    void *any = NULL;
    void *fixed = (void *)(uintptr_t)0x8000000000ull;
    int32_t rc_any;
    int32_t rc_fixed;
    const size_t page = (size_t)PS5_KERNEL_DIRECT_ALIGNMENT;

    sceKernelAvailableFlexibleMemorySize(&avail);
    sceKernelConfiguredFlexibleMemorySize(&configured);
    host_log_sync("mem", "dmem_bytes=%lld flexible_avail=%zu flexible_configured=%zu",
                  (long long)dmem, avail, configured);

    rc_any = sceKernelReserveVirtualRange(&any, page, 0, page);
    host_log_sync("mem", "reserve_any rc=%d va=%p", (int)rc_any, any);
    release_range(any, page, rc_any);

    rc_fixed = sceKernelReserveVirtualRange(&fixed, page, PS5_KERNEL_MAP_FIXED, page);
    host_log_sync("mem", "reserve_fixed_0x8000000000 rc=%d va=%p", (int)rc_fixed, fixed);
    release_range(fixed, page, rc_fixed);
}
