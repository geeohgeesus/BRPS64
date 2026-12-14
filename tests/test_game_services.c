#define _POSIX_C_SOURCE 200809L
#include "runtime.h"
#include "ipc_svc.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <unistd.h>

uint32_t ipc_sess_open(const char *);
uint32_t ipc_sess_clone(uint32_t);

static int send_request(IpcCall *c) {
    c->ok = 0; c->result = 0; c->raw_n = 0; c->nchild = 0;
    ipc_svc_call(c);
    return c->ok && !c->result;
}

static void close_handle(uint32_t h) {
    CPUState c = {0};
    c.x[0] = h;
    rt_svc(&c, 0x16, 0);
}

void ipc_display_resolution_changed(void);

static uint32_t poll_event(uint64_t scratch, uint32_t handle) {
    memcpy(guest_ptr(scratch), &handle, sizeof handle);
    CPUState ctx = {0};
    ctx.x[1] = scratch;
    ctx.x[2] = 1;
    rt_svc(&ctx, 0x18, 0);
    return (uint32_t)ctx.x[0];
}

static int test_resolution_event(uint64_t scratch) {
    IpcCall state = {.svc = "am:ICommonStateGetter", .cmd = 61};
    state.session = ipc_sess_open(state.svc);
    if (!send_request(&state) || state.ncopy != 1) return 33;
    uint32_t a = state.copy_h[0];
    state.ncopy = 0;
    if (!send_request(&state) || state.ncopy != 1) return 34;
    uint32_t b = state.copy_h[0], timeout = 1u | (117u << 9);
    if (a == b || poll_event(scratch, a) != timeout) return 35;
    ipc_display_resolution_changed();
    if (poll_event(scratch, a) || poll_event(scratch, b)) return 36;
    CPUState clear = {0};
    clear.x[0] = b;
    rt_svc(&clear, 0x17, 0);
    if (clear.x[0] || poll_event(scratch, a) != timeout) return 37;
    close_handle(a);
    ipc_display_resolution_changed();
    close_handle(state.session);
    if (poll_event(scratch, b)) return 38;
    close_handle(b);
    return 0;
}

int test_game_services(uint64_t scratch) {
    uint64_t args[3] = {1, 0, 0};
    IpcCall r = {.svc = "am:IApplicationFunctions", .cmd = 1, .in = (uint8_t *)args, .in_n = sizeof args};
    if (send_request(&r)) return 1;
    args[0] = 2;
    if (!send_request(&r) || r.nchild != 1) return 2;
    char name[48];
    snprintf(name, sizeof name, "%s", r.child[0]);
    if (send_request(&r)) return 3;
    r.svc = name; r.cmd = 0;
    if (!send_request(&r) || r.nchild != 1) return 4;
    snprintf(name, sizeof name, "%s", r.child[0]);
    if (!send_request(&r) || r.raw_n != 8) return 5;
    uint64_t n; memcpy(&n, r.raw, 8);
    if (n != 0x88) return 6;
    args[0] = 0;
    r.cmd = 11; r.b_addr = scratch; r.b_sz = n;
    if (!send_request(&r)) return 7;
    uint32_t hdr[2]; uint8_t *mem = guest_ptr(scratch);
    memcpy(hdr, mem, sizeof hdr);
    r.svc = "acc:u0"; r.cmd = 4;
    if (!send_request(&r) || hdr[0] != 0xc79497ca || hdr[1] != 1 ||
        r.raw_n != 16 || memcmp(mem + sizeof hdr, r.raw, 16)) return 8;
    r.svc = "prepo:u"; r.cmd = 10106;
    if (!ipc_svc_known(r.svc) || !send_request(&r)) return 9;

    const char path[] = "/local-test.sav";
    const uint8_t bytes[] = {8, 3, 9, 4, 6};
    memcpy(mem, path, sizeof path);
    IpcCall f = {.svc = "fs:save", .x_addr = scratch, .x_sz = sizeof path,
                 .in = (uint8_t *)args, .in_n = sizeof args};
    /* A first launch removes its old temporary save even if none exists. */
    f.cmd = 1;
    if (!send_request(&f)) return 25;
    f.cmd = 0;
    args[1] = 8; /* initial file size */
    if (!send_request(&f) || send_request(&f)) return 10;
    f.cmd = 8; args[0] = 2;
    if (!send_request(&f) || f.nchild != 1) return 11;
    snprintf(name, sizeof name, "%s", f.child[0]);
    memcpy(mem + 0x40, bytes, sizeof bytes);
    IpcCall file = {.svc = name, .cmd = 1, .in = (uint8_t *)args, .in_n = sizeof args,
                    .a_addr = scratch + 0x40, .a_sz = sizeof bytes};
    args[0] = 0; args[1] = 0; args[2] = sizeof bytes;
    if (!send_request(&file)) return 12;
    file.cmd = 3; args[0] = sizeof bytes;
    if (!send_request(&file)) return 13;
    file.cmd = 2;
    if (!send_request(&file)) return 14;
    ipc_svc_resource_change(name, -1);
    for (int i = 0; i < 64; ++i) {
        args[0] = 1; f.cmd = 8;
        if (!send_request(&f) || f.nchild != 1) return 15;
        snprintf(name, sizeof name, "%s", f.child[0]);
        uint32_t h = ipc_sess_open(name);
        uint32_t copy = ipc_sess_clone(h);
        if (!h || !copy) return 16;
        ipc_svc_resource_change(name, -1);
        close_handle(h);
        file.cmd = 4;
        if (i == 0) {
            /* An open save remains usable when the process cannot allocate
             * another descriptor for this request. */
            struct rlimit saved;
            if (getrlimit(RLIMIT_NOFILE, &saved) != 0) return 30;
            struct rlimit limited = saved;
            limited.rlim_cur = 0;
            if (setrlimit(RLIMIT_NOFILE, &limited) != 0) return 31;
            int usable = send_request(&file) && file.raw_n == 8;
            if (setrlimit(RLIMIT_NOFILE, &saved) != 0 || !usable) return 32;
        }
        if (!send_request(&file) || file.raw_n != 8) return 17;
        memcpy(&n, file.raw, 8);
        if (n != sizeof bytes) return 18;
        file.cmd = 0; file.b_addr = scratch + 0x60; file.b_sz = sizeof bytes;
        args[1] = 0; args[2] = sizeof bytes;
        if (!send_request(&file) || memcmp(mem + 0x60, bytes, sizeof bytes)) return 19;
        /* File reads that cross EOF return their available byte count. */
        args[1] = sizeof bytes - 1;
        memset(mem + 0x60, 0, sizeof bytes);
        if (!send_request(&file) || file.raw_n != 8) return 26;
        memcpy(&n, file.raw, sizeof n);
        if (n != 1 || mem[0x60] != bytes[sizeof bytes - 1] || mem[0x61]) return 27;
        args[1] = sizeof bytes;
        if (!send_request(&file) || file.raw_n != 8) return 28;
        memcpy(&n, file.raw, sizeof n);
        if (n) return 29;
        close_handle(copy);
        if (send_request(&file)) return 20;
    }
    f.cmd = 1;
    if (!send_request(&f)) return 21;
    f.cmd = 7;
    if (send_request(&f)) return 22;

    const char *root = getenv("SAR_PS5_DATA");
    char alias[512];
    if (!root || snprintf(alias, sizeof alias, "%s/save/redirect", root) >= (int)sizeof alias ||
        symlink("..", alias) != 0) return 23;
    const char redirected[] = "/redirect/slot-alternate.sav";
    memcpy(mem, redirected, sizeof redirected);
    f.x_sz = sizeof redirected;
    f.cmd = 0;
    int denied = !send_request(&f);
    unlink(alias);
    return denied ? test_resolution_event(scratch) : 24;
}
