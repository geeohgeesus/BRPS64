#include "ps5host.h"

#include <ps5platform/videoout.h>

static int g_handle = -1;

void ps5_video_open(void) {
    int handle = sceVideoOutOpen(PS5_VIDEO_OUT_USER_SYSTEM, 0, 0, NULL);
    g_handle = handle;
    if (handle < 0) {
        host_log_sync("video", "sceVideoOutOpen failed %d", handle);
        return;
    }
    sceVideoOutSetFlipRate(handle, 0);
    host_log_sync("video", "sceVideoOutOpen handle=%d (no scanout buffers in the shell)", handle);
}

void ps5_video_close(void) {
    if (g_handle >= 0) {
        sceVideoOutClose(g_handle);
        g_handle = -1;
    }
}
