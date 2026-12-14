#include "ps5host.h"
#include "debug_menu.h"
#include "runtime.h"

#include <stdint.h>
#include <unistd.h>

extern int32_t sceKernelUsleep(uint32_t microseconds);
extern int32_t sceSystemServiceHideSplashScreen(void);

void ps5_probe_memory(void);
void ps5_vulkan_probe(void);
void ps5_pad_open(void);
void ps5_pad_poll(void);
void ps5_audio_open(void);
void sar_runtime_enter(void);
void barrel_poll_cheat_requests(void);
void runtime_frame(void);

int main(int argc, char **argv) {
    uint64_t ticks = 0;
    host_boot(argc, argv);
    barrel_debug_init();
    host_log_sync("boot", "shell start");
#ifndef SAR_GAME_GPU
    sceSystemServiceHideSplashScreen();
#endif
    ps5_probe_memory();
    ps5_vulkan_probe();
    ps5_pad_open();
    ps5_audio_open();
    sar_runtime_enter();
    host_log_sync("boot", "runtime ready fixed=%d delta=0x%llx", guest_memory_fixed(),
                  (unsigned long long)guest_memory_delta());
    for (;;) {
        ps5_pad_poll();
        runtime_frame();
        host_frame_tick();
        host_thread_set(0, host_guest_pc(), "main");
        ticks++;
        if ((ticks % 8u) == 0u) svc_retry_physical_releases();
        if ((ticks % 4u) == 0u) barrel_poll_cheat_requests();
        if (host_ini_int("log_heartbeat", 1) && (ticks % 60u) == 0u) {
            host_log("beat", "frame=%llu", (unsigned long long)host_frame_count());
        }
        sceKernelUsleep(16000);
    }
    return 0;
}
