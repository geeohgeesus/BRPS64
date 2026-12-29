#include "runtime.h"
#include "boot_progress.h"
#include "ps5host.h"
#include "ipc_svc.h"
#include "hid_coop.h"

#include <stdio.h>
#include <stdatomic.h>
#include <string.h>

#ifdef PS5_TARGET
int present_init(void);
void present_frame(void);
void ps5_audio_start(void);
#else
static int present_init(void) { return 0; }
static void present_frame(void) {}
static void ps5_audio_start(void) {}
#endif

extern void sample_guest(CPUState *ctx);
extern void svc_dispatch(CPUState *ctx, uint32_t imm, uint64_t pc);

/* The shell links before any lifted objects exist. Touch every ABI entry so
 * --gc-sections cannot drop the calls the game will make. */
static void keep_abi(void) {
    volatile uintptr_t keep = (uintptr_t)rt_call + (uintptr_t)rt_tailcall + (uintptr_t)rt_tailjump +
                              (uintptr_t)rt_svc + (uintptr_t)rt_trap + (uintptr_t)rt_undefined +
                              (uintptr_t)rt_unimpl + (uintptr_t)rt_mrs + (uintptr_t)rt_msr +
                              (uintptr_t)rt_set_fpcr + (uintptr_t)rt_cntvct + (uintptr_t)rt_cntfrq +
                              (uintptr_t)svc_dispatch + (uintptr_t)fs_romfs_read;
    (void)keep;
}

static int g_ok = 1;
/* The shell and the game renderer each own a swapchain only when selected. */
static int g_shell_display = 1;
#if defined(PS5_TARGET) && defined(SAR_GAME_GPU)
extern int barrel_setup_begin(void);
extern void barrel_setup_input(uint32_t buttons);
extern int barrel_setup_launch_requested(void);
static int g_first_run;
#endif

static void check(const char *name, int cond) {
    if (!cond) {
        g_ok = 0;
        host_log_sync("selftest", "FAIL %s", name);
    } else {
        host_log("selftest", "ok %s", name);
    }
}

static void selftest(void) {
    CPUState ctx;
    RecompFn fn;
    uint64_t addr = 0x7104000000ull;
    uint8_t buf[8];
    char why[128];
    uint32_t mesh[8];
    uint32_t vert[8];
    memset(&ctx, 0, sizeof ctx);
    cpu_state_require(&ctx);
    // A real game can own the sample address. Exercise its lookup without
    // replacing the function the game will call there.
    fn = rt_lookup(addr);
    if (fn) {
        check("dispatch", rt_lookup(addr) == fn);
    } else {
        fn = sample_guest;
        rt_register_functions(&addr, &fn, 1);
        rt_call(&ctx, addr);
        check("dispatch", ctx.x[0] == 0x53415250ull && rt_lookup(addr) == sample_guest);
    }
    rt_dispatch_finalize();
    {
        int committed = guest_commit(0x7200000000ull, 4096) == 0;
        uint8_t *page = committed ? (uint8_t *)guest_ptr(0x7200000000ull) : NULL;
        check("commit", committed);
        /* A failed commit leaves the address reserved and unmapped. Do not touch it. */
        if (committed && page) {
            memset(page, 0x5a, 64);
            check("memory", page[0] == 0x5a);
        } else {
            check("memory", 0);
        }
    }
    mesh[0] = 0x07230203u;
    mesh[1] = 0x00010000u;
    mesh[2] = 0;
    mesh[3] = 1;
    mesh[4] = 0;
    mesh[5] = (2u << 16) | 15u;
    mesh[6] = 5365u;
    mesh[7] = 1u;
    vert[0] = 0x07230203u;
    vert[1] = 0x00010000u;
    vert[2] = 0;
    vert[3] = 1;
    vert[4] = 0;
    vert[5] = (2u << 16) | 15u;
    vert[6] = 0u;
    vert[7] = 1u;
    {
        int saved = shader_mesh_native();
        shader_set_mesh_native(0);
        check("skip mesh", shader_classify(mesh, sizeof mesh, why, sizeof why) == 1 &&
                               strstr(why, "mesh") != NULL);
        shader_set_mesh_native(1);
        check("keep mesh", shader_classify(mesh, sizeof mesh, why, sizeof why) == 0 &&
                               strstr(why, "native") != NULL);
        shader_set_mesh_native(saved);
        host_log_sync("shader", saved ? "mesh and task SPIR-V submitted (device extension)"
                                      : "mesh and task SPIR-V skipped (no mesh extension)");
    }
    check("keep vertex", shader_classify(vert, sizeof vert, why, sizeof why) == 0);
    if (fs_file_count() > 0) {
        int n = fs_romfs_read(0, buf, 8);
        check("romfs header", n == 8 && buf[0] == 0x50);
    } else {
        host_log("selftest", "romfs empty (no dump extracted)");
    }
    check("hid A", hid_from_ps5(0x004000u, 0, 0) == 1u);
    memset(&ctx, 0, sizeof ctx);
    ctx.x[1] = 5; /* GetInfo heap size */
    rt_svc(&ctx, 0x29, addr);
    check("getinfo heap", ctx.x[0] == 0 && ctx.x[1] == guest_heap_size());
    {
        /* MapAliasStack needs 64 KiB of Free after the worker stack. A 12 KiB
         * map must not leave a 52 KiB free tail that stops on a 64 KiB commit. */
        uint64_t dst = GUEST_STACK_REGION_BASE + GUEST_THREAD_STACK_SIZE + 0x20000ull;
        uint64_t src = 0x7200000000ull + 0x30000ull;
        uint64_t base = 0, span = 0;
        uint32_t state = 0, perm = 0, attr = 0;
        uint32_t mark = 0x51a11u;
        memset(&ctx, 0, sizeof ctx);
        ctx.x[1] = 14;
        rt_svc(&ctx, 0x29, addr);
        check("stack base", ctx.x[0] == 0 && ctx.x[1] == GUEST_STACK_REGION_BASE);
        ctx.x[1] = 15;
        rt_svc(&ctx, 0x29, addr);
        check("stack size", ctx.x[0] == 0 && ctx.x[1] == GUEST_STACK_REGION_SIZE);
        check("alias src", guest_commit(src, 0x3000) == 0);
        guest_set_region(src, 0x3000, 1, 5, 1, 3, 0, 0);
        if (guest_ptr(src)) {
            memcpy(guest_ptr(src), &mark, 4);
        }
        ctx.x[0] = dst;
        ctx.x[1] = src;
        ctx.x[2] = 0x3000;
        rt_svc(&ctx, 0x4, addr);
        check("map alias stack", ctx.x[0] == 0);
        guest_query(dst, &base, &span, &state, &perm, &attr);
        check("mapped stack", base == dst && span == 0x3000 && state == 11 && perm == 3);
        {
            IpcCall call;
            uint8_t in[40];
            uint64_t nro_addr = 0x1111222233330000ull;
            uint64_t nro_size = 0x2000;
            memset(&call, 0, sizeof call);
            check("ro known", ipc_svc_known("ldr:ro") && ipc_svc_known("ro:1") && !ipc_svc_known("ro:dmnt"));
            call.svc = "ldr:ro";
            call.cmd = 4;
            ipc_svc_call(&call);
            check("ro register process", call.ok && call.result == 0);
            memset(&call, 0, sizeof call);
            memset(in, 0, sizeof in);
            memcpy(in + 8, &nro_addr, 8);
            memcpy(in + 16, &nro_size, 8);
            call.svc = "ro:1";
            call.cmd = 2;
            call.in = in;
            call.in_n = sizeof in;
            ipc_svc_call(&call);
            check("ro register module", call.ok && call.result == 0);
            memset(&call, 0, sizeof call);
            call.svc = "ldr:ro";
            call.cmd = 3;
            call.in = in;
            call.in_n = sizeof in;
            ipc_svc_call(&call);
            check("ro unregister module", call.ok && call.result == 0);
            memset(&call, 0, sizeof call);
            call.svc = "ldr:ro";
            call.cmd = 0;
            call.in = in;
            call.in_n = sizeof in;
            ipc_svc_call(&call);
            check("ro load refuses", call.ok && call.result == (22u | (4u << 9)) && call.raw_n >= 8);
            memset(&call, 0, sizeof call);
            call.svc = "ldr:ro";
            call.cmd = 99;
            ipc_svc_call(&call);
            check("ro unknown unsupported", !call.ok);
        }
        guest_query(dst + 0x3000, &base, &span, &state, &perm, &attr);
        check("free guard", state == 0 && base == dst + 0x3000 && span >= 0x10000);
        guest_query(src, &base, &span, &state, &perm, &attr);
        check("src aliased away", perm == 0);
    }
    keep_abi();
    host_log_sync("selftest", g_ok ? "passed" : "failed");
}

int runtime_boot(void) {
    char game[576];
    g_ok = 1;
    g_shell_display = 1;
#if defined(PS5_TARGET) && defined(SAR_GAME_GPU)
    g_first_run = barrel_setup_begin();
    if (g_first_run) return 0;
#endif
    if (guest_memory_init() != 0) {
        g_ok = 0;
        host_log_sync("guest", "memory init failed; not mapping guest.elf");
    } else if (guest_blob_load() != 0) {
        if (sar_boot_in_use()) {
            g_shell_display=0;
            sar_boot_progress(SAR_BOOT_ERROR,0,0);
        }
        host_log_sync("guest", "guest.elf not mapped; shell keeps running");
#ifdef SAR_GAME_GPU
    } else {
        g_shell_display = !guest_memory_fixed();
#endif
    }
    snprintf(game, sizeof game, "%s/game", host_build_root());
    fs_set_root(game);
    if (g_ok && !g_shell_display) sar_boot_progress(SAR_BOOT_FILES,0,0);
    fs_index();
    ps5_audio_start();
    if (g_shell_display) {
        if (present_init() != 0) host_log_sync("present", "no swapchain; the shell keeps running");
#if defined(PS5_TARGET) && defined(SAR_GAME_GPU)
        extern int32_t sceSystemServiceHideSplashScreen(void);
        sceSystemServiceHideSplashScreen();
#endif
    }
    selftest();
    guest_start();
    return g_ok ? 0 : -1;
}

void runtime_frame(void) {
#if defined(PS5_TARGET) && defined(SAR_GAME_GPU)
    if (g_first_run) {
        barrel_setup_input(ps5_pad_buttons());
        if (barrel_setup_launch_requested()) {
            host_refresh_build_root();
            g_first_run = 0;
            sar_boot_progress(SAR_BOOT_START,0,0);
            runtime_boot();
        } else sar_boot_tick();
        return;
    }
#endif
    gsv_syncpoint_tick();
#ifdef PS5_TARGET
    struct hid_pad p[2] = {0};
    p[0].buttons = ps5_pad_buttons();
    ps5_pad_sticks(&p[0].lx, &p[0].ly, &p[0].rx, &p[0].ry, &p[0].l2, &p[0].r2);
    int second = ps5_pad_second(&p[1].buttons, &p[1].lx, &p[1].ly, &p[1].rx, &p[1].ry,
                                &p[1].l2, &p[1].r2);
    if (second) {
        ps5_pad_gravity(0, p[0].gravity);
        ps5_pad_gravity(1, p[1].gravity);
    }
    hid_set_controllers(p, second);
#endif
    if (g_shell_display) present_frame();
    else sar_boot_tick();
}

int runtime_selftest_ok(void) { return g_ok; }
