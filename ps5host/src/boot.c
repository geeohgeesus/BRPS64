#include "ps5host_internal.h"

#include <signal.h>
#include <stdio.h>
#include <string.h>

static char g_canary[] = "SARPS5OK-debug-canary";

void host_boot(int argc, char **argv) {
    int debug;
    int want;
    int got;
    (void)argc;
    (void)argv;
    signal(SIGPIPE, SIG_IGN);
    host_paths_init();
    host_log_prime();
    host_crash_install();
    host_log_thread_start();
    host_thread_set(0, 0, "main");
    host_register_region((uint64_t)(uintptr_t)g_canary, sizeof g_canary, "canary");
    host_log_sync("boot", "data=%s", host_data_root());
    host_log_sync("boot", "canary=%p", (void *)g_canary);
    debug = host_ini_int("debug", 1);
    want = host_ini_int("debug_port", 9074);
    if (debug) {
        got = host_debug_start(want);
        if (got < 0) {
            host_log_sync("boot", "debug port failed");
        } else {
            host_log_sync("boot", "debug listening %d", got);
        }
    } else {
        host_log_sync("boot", "debug off");
    }
#ifdef HOST_BUILD
    printf("READY port=%d root=%s\n", host_debug_port(), host_data_root());
    fflush(stdout);
#else
    host_log_sync("boot", "title %s", SAR_TITLE_NAME);
#endif
}
