/* Mock harness for ps5_pad.c: stubs the PS5 pad/user services, the log and the clock. */
#include "../ps5host/src/ps5_pad.c"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void host_log(const char *tag, const char *fmt, ...);
void host_log_sync(const char *tag, const char *fmt, ...);
uint64_t host_frame_count(void);
int32_t sceUserServiceInitialize(const void *params);
int32_t sceUserServiceGetInitialUser(int32_t *user_id);
int32_t sceUserServiceGetLoginUserIdList(void *list);
int32_t scePadInit(void);
int32_t scePadOpen(int32_t user_id, int32_t type, int32_t index, const void *param);
int32_t scePadGetHandle(int32_t user_id, int32_t type, int32_t index);
int32_t scePadClose(int32_t handle);
int32_t scePadReadState(int32_t handle, void *data);
int32_t scePadSetMotionSensorState(int32_t handle, int enable);
int __wrap_clock_gettime(clockid_t id, struct timespec *ts);

void ps5_pad_open(void);
void ps5_pad_poll(void);
int ps5_pad_sample_valid(void);
uint32_t ps5_pad_buttons(void);
void ps5_pad_sticks(uint8_t *lx, uint8_t *ly, uint8_t *rx, uint8_t *ry, uint8_t *l2, uint8_t *r2);
int ps5_pad_second(uint32_t *buttons, uint8_t *lx, uint8_t *ly, uint8_t *rx, uint8_t *ry, uint8_t *l2, uint8_t *r2);
void ps5_pad_gravity(int player, float xyz[3]);

static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

/* ---- mock world ---- */
static uint64_t fake_us = 5000000;
int __wrap_clock_gettime(clockid_t id, struct timespec *ts) { (void)id; ts->tv_sec = (time_t)(fake_us / 1000000); ts->tv_nsec = (long)(fake_us % 1000000) * 1000; return 0; }

static char logs[256][160];
static int log_count;
static void record(const char *fmt, va_list ap) { if (log_count < 256) vsnprintf(logs[log_count], sizeof logs[0], fmt, ap); ++log_count; }
void host_log(const char *tag, const char *fmt, ...) { (void)tag; va_list ap; va_start(ap, fmt); record(fmt, ap); va_end(ap); }
void host_log_sync(const char *tag, const char *fmt, ...) { (void)tag; va_list ap; va_start(ap, fmt); record(fmt, ap); va_end(ap); }
uint64_t host_frame_count(void) { return 100; }
static int count_logs(const char *needle) { int n = 0; for (int i = 0; i < log_count && i < 256; i++) if (strstr(logs[i], needle)) ++n; return n; }

static int32_t initial_user = 1000;
static int32_t login[4] = {1000, -1, -1, -1};
static int list_calls, open_calls, close_calls, motion_calls;
static int32_t motion_handles[64];
static int live[8];                 /* handles 10..17 live */
static int32_t handle_user[8];
static int pad_connected[8], read_error[8];
static uint32_t pad_buttons[8];
static uint8_t pad_axes[8][6];
static float pad_acc[8][3];
static int open_fail_user = -2;

int32_t sceUserServiceInitialize(const void *p) { (void)p; return 0; }
int32_t sceUserServiceGetInitialUser(int32_t *u) { *u = initial_user; return 0; }
int32_t sceUserServiceGetLoginUserIdList(void *list) { ++list_calls; memcpy(list, login, sizeof login); return 0; }
int32_t scePadInit(void) { return 0; }
static int32_t find_user_handle(int32_t u) { for (int i = 0; i < 8; i++) if (live[i] && handle_user[i] == u) return 10 + i; return -1; }
int32_t scePadOpen(int32_t u, int32_t type, int32_t index, const void *p) {
    (void)type; (void)index; (void)p; ++open_calls;
    if (u == open_fail_user) return (int32_t)0x80920003;
    int32_t h = find_user_handle(u);
    if (h >= 0) return (int32_t)0x80920004; /* already open */
    for (int i = 0; i < 8; i++) if (!live[i]) { live[i] = 1; handle_user[i] = u; pad_connected[i] = 1; return 10 + i; }
    return -1;
}
int32_t scePadGetHandle(int32_t u, int32_t type, int32_t index) { (void)type; (void)index; return find_user_handle(u); }
int32_t scePadClose(int32_t h) { ++close_calls; if (h >= 10 && h < 18) live[h - 10] = 0; return 0; }
int32_t scePadReadState(int32_t h, void *data) {
    if (h < 10 || h >= 18 || !live[h - 10]) return (int32_t)0x80920005;
    int i = h - 10;
    if (read_error[i]) return (int32_t)0x80920006;
    uint8_t *d = data;
    memset(d, 0, 120);
    memcpy(d, &pad_buttons[i], 4);
    memcpy(d + 4, pad_axes[i], 6);
    memcpy(d + 0x1c, pad_acc[i], 12);
    int32_t c = pad_connected[i];
    memcpy(d + 0x4c, &c, 4);
    return 0;
}
int32_t scePadSetMotionSensorState(int32_t h, int enable) { if (enable && motion_calls < 64) motion_handles[motion_calls] = h; ++motion_calls; return 0; }
static int motion_count_for(int32_t h) { int n = 0; for (int i = 0; i < motion_calls && i < 64; i++) if (motion_handles[i] == h) ++n; return n; }
static int live_count(void) { int n = 0; for (int i = 0; i < 8; i++) n += live[i]; return n; }

static void frame(void) { fake_us += 16667; ps5_pad_poll(); }
static void set_pad(int32_t h, uint32_t b, uint8_t base) { int i = h - 10; pad_buttons[i] = b; for (int k = 0; k < 6; k++) pad_axes[i][k] = (uint8_t)(base + k); }
static int second(uint32_t *b, uint8_t a[6]) { return ps5_pad_second(b, &a[0], &a[1], &a[2], &a[3], &a[4], &a[5]); }
static int neutral(uint32_t b, const uint8_t a[6]) { return b == 0 && a[0] == 128 && a[1] == 128 && a[2] == 128 && a[3] == 128 && a[4] == 0 && a[5] == 0; }

int main(void) {
    uint32_t b; uint8_t a[6], lx, ly, rx, ry, l2, r2; float g[3];

    /* P1 only */
    ps5_pad_open();
    int32_t p1 = 10;
    CHECK(live_count() == 1);
    CHECK(motion_count_for(p1) == 1);
    set_pad(p1, 0x4000, 10);
    pad_acc[0][0] = 0.1f; pad_acc[0][1] = -0.98f; pad_acc[0][2] = 0.05f;
    for (int f = 0; f < 120; f++) {
        frame();
        CHECK(second(&b, a) == 0);
        CHECK(neutral(b, a));
    }
    CHECK(ps5_pad_buttons() == 0x4000);
    ps5_pad_sticks(&lx, &ly, &rx, &ry, &l2, &r2);
    CHECK(lx == 10 && ly == 11 && rx == 12 && ry == 13 && l2 == 14 && r2 == 15);
    CHECK(live_count() == 1);              /* no P2 opened for P1's own user */
    CHECK(list_calls <= 120 * 16667 / 1000000 + 2); /* rate limited, not per frame */
    CHECK(count_logs("P2") == 0);
    ps5_pad_gravity(0, g);
    CHECK(g[0] == 0.1f && g[1] == -0.98f && g[2] == 0.05f);
    ps5_pad_gravity(1, g);
    CHECK(g[0] == 0 && g[1] == 0 && g[2] == 0);
    CHECK(count_logs("pad 0 first stable gravity") == 1);
    ps5_pad_gravity(2, g); CHECK(g[0] == 0 && g[1] == 0 && g[2] == 0);
    ps5_pad_gravity(0, NULL);

    /* P2 joins later */
    login[1] = 2000;
    int joined = 0;
    for (int f = 0; f < 120 && !joined; f++) { frame(); joined = second(&b, a); }
    CHECK(joined == 1);
    CHECK(live_count() == 2);
    int32_t p2 = find_user_handle(2000);
    CHECK(p2 >= 0 && p2 != p1);
    CHECK(motion_count_for(p2) == 1);
    set_pad(p2, 0x20, 50);
    pad_acc[p2 - 10][2] = 1.0f;
    frame(); CHECK(second(&b, a) == 1);
    CHECK(b == 0x20 && a[0] == 50 && a[5] == 55);
    CHECK(ps5_pad_buttons() == 0x4000);    /* P1 unchanged */
    ps5_pad_gravity(1, g); CHECK(g[2] == 1.0f);
    CHECK(count_logs("P2 connected") == 1);
    int before = list_calls;
    for (int f = 0; f < 60; f++) { frame(); CHECK(second(&b, a) == 1); }
    CHECK(list_calls - before <= 2);
    CHECK(count_logs("P2") == 1);
    CHECK(count_logs("pad 1 first stable gravity") == 1);
    CHECK(open_calls == 2 && close_calls == 0);

    /* P2 controller disconnects (user stays signed in) */
    pad_connected[p2 - 10] = 0;
    frame(); CHECK(second(&b, a) == 0); CHECK(neutral(b, a));
    ps5_pad_gravity(1, g); CHECK(g[2] == 0);
    for (int f = 0; f < 120; f++) { frame(); CHECK(second(&b, a) == 0); }
    CHECK(count_logs("P2 disconnected") == 1);
    CHECK(live[p2 - 10] == 1 && close_calls == 0); /* handle kept for reuse */

    /* reconnect */
    pad_connected[p2 - 10] = 1;
    frame(); CHECK(second(&b, a) == 1);
    for (int f = 0; f < 60; f++) { frame(); CHECK(second(&b, a) == 1); }
    CHECK(count_logs("P2 reconnected") == 1);
    CHECK(open_calls == 2 && motion_count_for(p2) == 1);
    CHECK(count_logs("pad 1 first stable gravity") == 1);

    /* read error: released, reopened at next scan, no leak */
    read_error[p2 - 10] = 1;
    frame(); CHECK(second(&b, a) == 0);
    CHECK(close_calls == 1 && live_count() == 1);
    read_error[p2 - 10] = 0;
    joined = 0;
    for (int f = 0; f < 120 && !joined; f++) { frame(); joined = second(&b, a); }
    CHECK(joined == 1);
    p2 = find_user_handle(2000);
    CHECK(motion_count_for(p2) == 2); /* reopened after the read error: motion enabled again */
    CHECK(live_count() == 2);

    /* P2 user signs out, signs back in: cycles without leaking handles */
    for (int c = 0; c < 5; c++) {
        login[1] = -1;
        for (int f = 0; f < 70; f++) { frame(); second(&b, a); }
        CHECK(second(&b, a) == 0);
        CHECK(live_count() == 1);
        login[1] = 2000;
        joined = 0;
        for (int f = 0; f < 70 && !joined; f++) { frame(); joined = second(&b, a); }
        CHECK(joined == 1);
        CHECK(live_count() == 2);
    }
    CHECK(live_count() == 2);

    /* P1 user signs out and P2's user becomes the foreground user: no duplicate */
    login[0] = 2000; login[1] = -1; initial_user = 2000;
    for (int f = 0; f < 130; f++) { frame(); second(&b, a); }
    CHECK(second(&b, a) == 0);
    CHECK(live_count() == 1);
    CHECK(ps5_pad_buttons() == 0x4000);

    set_pad(p1, 0x2000, 20);
    frame();
    CHECK(ps5_pad_sample_valid() && ps5_pad_buttons() == 0x2000);
    read_error[0] = 1;
    frame();
    CHECK(!ps5_pad_sample_valid() && !ps5_pad_buttons());
    read_error[0] = 0;
    pad_connected[0] = 0;
    frame();
    CHECK(!ps5_pad_sample_valid() && !ps5_pad_buttons());
    ps5_pad_sticks(&lx, &ly, &rx, &ry, &l2, &r2);
    CHECK(lx == 128 && ly == 128 && rx == 128 && ry == 128 && !l2 && !r2);
    for (int i = 0; i < log_count && i < 256; i++) printf("log: %s\n", logs[i]);
    printf("%s: %d checks, %d failures\n", failures ? "FAILED" : "PASS", checks, failures);
    return failures ? 1 : 0;
}
