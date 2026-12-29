#define _GNU_SOURCE
/* Service commands from SpaceAnimalsRecomp recomp/runtime/os/svc_*.cpp.
 * A service upstream does not register stays unknown. A command a registered
 * service does not implement leaves ok=0 so the caller can log UNSUPPORTED. */
#include "ipc_svc.h"
#include "game_language.h"
#include "hid_coop.h"
#include "ps5host.h"
#include "runtime.h"
#include "boot_progress.h"
#include "render_extent.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MR(mod, desc) ((uint32_t)(mod) | ((uint32_t)(desc) << 9))
#define AM_NO_DATA MR(128, 2)
#define AM_NO_MESSAGE MR(128, 3)
#define NIFM_DOWN MR(110, 300)
#define FS_NOT_FOUND MR(2, 1)
#define FS_EXISTS MR(2, 2)
#define FS_TARGET MR(2, 1002)
#define FS_OUT_OF_RANGE MR(2, 3005)
#define NFP_BAD MR(115, 73)
#define RO_INVALID_NRO MR(22, 4)

static const uint8_t k_uid[16] = {0x01, 0x52, 0x45, 0x43, 0x4f, 0x4d, 0x50, 0x55,
                                  0x53, 0x45, 0x52, 0x00, 0x00, 0x00, 0x00, 0x01};
static const uint8_t k_steady[16] = {0x52, 0x45, 0x43, 0x4f, 0x4d, 0x50, 0x2d, 0x53,
                                     0x54, 0x45, 0x41, 0x44, 0x59, 0x00, 0x00, 0x01};

static const char *k_roots[] = {
    "lm",        "appletOE", "fsp-srv", "hid",     "hid:sys", "hid:dbg", "acc:u0",    "acc:u1",
    "acc:su",    "acc:aa",   "nifm:u",  "nifm:a",  "nifm:s",  "nfp:user", "pctl",     "pctl:s",
    "pctl:a",    "pctl:r",   "aoc:u",   "csrng",   "ssl",     "ssl:s",    "time:u",   "time:a",
    "time:s",    "time:r",   "time:sm", "time:su", "time:al", "bsd:u",    "bsd:s",    "bsd:a",
    "ectx:aw",   "ectx:w",   "ectx:r",  "erpt:c",  "eupld:c", "fatal:u",  "ldr:ro",
    "ro:1",      "prepo:u", NULL};

uint32_t ipc_event_new(int signaled);
uint32_t ipc_display_event(uint32_t session, unsigned slot);
void ipc_display_vblank(void);
int ipc_display_default_ref(uint32_t handle, int open);
int ipc_display_take_notes(uint32_t handle, uint32_t out[32]);
uint32_t ipc_shmem_new(const void *bytes, size_t n);
uint32_t ipc_hid_shmem_new(void);
uint32_t ipc_sess_open(const char *name);
int ipc_tmem_query(uint32_t handle, uint64_t *addr, uint64_t *size);
void ipc_event_signal(uint32_t handle);
void ipc_event_clear(uint32_t handle);

int ipc_svc_known(const char *name) {
    const char **s;
    if (!name) {
        return 0;
    }
    for (s = k_roots; *s; s++) {
        if (strcmp(name, *s) == 0) {
            return 1;
        }
    }
    return 0;
}

static int named(const IpcCall *c, const char *n) { return c->svc && strcmp(c->svc, n) == 0; }

static int prefix(const IpcCall *c, const char *n) {
    size_t nlen;
    if (!c->svc) {
        return 0;
    }
    nlen = strlen(n);
    return strncmp(c->svc, n, nlen) == 0;
}

static void push(IpcCall *c, const void *p, size_t n) {
    if (c->raw_n + n > sizeof c->raw) {
        n = sizeof c->raw - c->raw_n;
    }
    if (n) {
        memcpy(c->raw + c->raw_n, p, n);
        c->raw_n += n;
    }
}

static void push_u32(IpcCall *c, uint32_t v) { push(c, &v, 4); }
static void push_u64(IpcCall *c, uint64_t v) { push(c, &v, 8); }
static void push_u8(IpcCall *c, uint8_t v) { push(c, &v, 1); }

static uint32_t arg32(const IpcCall *c, size_t off) {
    uint32_t v = 0;
    if (c->in && off + 4 <= c->in_n) {
        memcpy(&v, c->in + off, 4);
    }
    return v;
}

static uint64_t arg64(const IpcCall *c, size_t off) {
    uint64_t v = 0;
    if (c->in && off + 8 <= c->in_n) {
        memcpy(&v, c->in + off, 8);
    }
    return v;
}

static int child(IpcCall *c, const char *name) {
    if (c->nchild >= 4) {
        return 0;
    }
    snprintf(c->child[c->nchild], sizeof c->child[0], "%s", name);
    c->nchild++;
    return 1;
}

static int copy_event(IpcCall *c, int signaled) {
    uint32_t h;
    if (c->ncopy >= 4) {
        return 0;
    }
    h = ipc_event_new(signaled);
    if (!h) {
        return 0;
    }
    c->copy_h[c->ncopy++] = h;
    return 1;
}

static int copy_session(IpcCall *c, const char *name) {
    uint32_t h;
    if (c->ncopy >= 4) {
        return 0;
    }
    h = ipc_sess_open(name);
    if (!h) {
        return 0;
    }
    c->copy_h[c->ncopy++] = h;
    return 1;
}

static void hex_bytes(const uint8_t *p, size_t n, char *out, size_t cap) {
    size_t i;
    size_t o = 0;
    if (!out || !cap) {
        return;
    }
    out[0] = 0;
    for (i = 0; i < n && o + 3 < cap; i++) {
        o += (size_t)snprintf(out + o, cap - o, "%02x", p ? p[i] : 0);
    }
}

static void gread(uint64_t addr, void *dst, size_t n) {
    void *p = addr && n ? guest_ptr(addr) : NULL;
    if (p) {
        memcpy(dst, p, n);
    }
}

static void gwrite(uint64_t addr, const void *src, size_t n) {
    void *p = addr && n ? guest_ptr(addr) : NULL;
    if (p && src) {
        memcpy(p, src, n);
    } else if (p && n) {
        memset(p, 0, n);
    }
}

static void guest_path(const IpcCall *c, char *out, size_t cap) {
    uint64_t addr = c->x_addr ? c->x_addr : c->a_addr;
    uint64_t sz = c->x_addr ? c->x_sz : c->a_sz;
    memset(out, 0, cap);
    if (!addr || cap < 2) {
        return;
    }
    if (sz >= cap) {
        sz = cap - 1;
    }
    gread(addr, out, (size_t)sz);
}

/* ---------------------------------------------------------------- lm */
static void lm_log(const uint8_t *p, size_t n) {
    uint32_t payload = 0;
    char text[768], file[96], func[64], module[64];
    int line = -1;
    size_t i, end;
    memset(text, 0, sizeof text);
    memset(file, 0, sizeof file);
    memset(func, 0, sizeof func);
    memset(module, 0, sizeof module);
    if (n < 0x18) {
        return;
    }
    memcpy(&payload, p + 0x14, 4);
    i = 0x18;
    end = n;
    if ((size_t)0x18 + payload < end) {
        end = (size_t)0x18 + payload;
    }
    while (i < end) {
        uint8_t key = p[i++];
        uint64_t len = 0;
        int sh = 0;
        while (i < end) {
            uint8_t b = p[i++];
            if (sh >= 64 || (sh == 63 && (b & 0x7e))) return;
            len |= (uint64_t)(b & 0x7f) << sh;
            sh += 7;
            if (!(b & 0x80)) {
                break;
            }
        }
        if (len > end - i) {
            break;
        }
        if (key == 2) {
            size_t copy = len < sizeof text ? (size_t)len : sizeof text - 1;
            memcpy(text, p + i, copy);
            text[copy] = 0;
        } else if (key == 3 && len >= 4) {
            memcpy(&line, p + i, 4);
        } else if (key == 4 && len < sizeof file) {
            memcpy(file, p + i, (size_t)len);
            file[len] = 0;
        } else if (key == 5 && len < sizeof func) {
            memcpy(func, p + i, (size_t)len);
            func[len] = 0;
        } else if (key == 6 && len < sizeof module) {
            memcpy(module, p + i, (size_t)len);
            module[len] = 0;
        }
        i += (size_t)len;
    }
    while (text[0] && (text[strlen(text) - 1] == '\n' || text[strlen(text) - 1] == '\0')) {
        text[strlen(text) - 1] = 0;
    }
    (void)func;
    sar_boot_title_event(text);
#ifdef SAR_GAME_GPU
    extern void barrel_flight_report(const char *);
    if (strstr(text, "vgame_sim appears dead")) {
        barrel_flight_report("Game simulation watchdog");
        rt_report_flight_workers();
        svc_report_address_waits();
    } else if (strstr(text, "Unloading /data/eclipse/environments/venom/")) {
        barrel_flight_report("Venom map unload");
    }
#endif
    host_log_sync("lm", "%s %s:%d %s", module[0] ? module : "?", file[0] ? file : "?", line, text);
}

static int take_log_packet(const IpcCall *c, uint8_t *pkt, size_t cap, size_t *got) {
    const uint64_t addr[] = {c->a_addr, c->x_addr, c->w_addr, c->b_addr, c->c_addr};
    const uint64_t sz[] = {c->a_sz, c->x_sz, c->w_sz, c->b_sz, c->c_sz};
    int i;
    *got = 0;
    for (i = 0; i < 5; i++) {
        size_t n;
        if (!addr[i] || sz[i] < 0x18) {
            continue;
        }
        n = (size_t)sz[i];
        if (n > cap) {
            n = cap;
        }
        gread(addr[i], pkt, n);
        *got = n;
        return 1;
    }
    if (c->in && c->in_n >= 0x18) {
        size_t n = c->in_n < cap ? c->in_n : cap;
        memcpy(pkt, c->in, n);
        *got = n;
        return 1;
    }
    return 0;
}

static int svc_lm(IpcCall *c) {
    if (named(c, "lm")) {
        host_log_sync("lm", "lm cmd=%u", c->cmd);
        if (c->cmd == 0) {
            child(c, "lm:ILogger");
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "lm:ILogger")) {
        host_log_sync("lm", "ILogger cmd=%u a=%llu x=%llu w=%llu b=%llu c=%llu in=%zu", c->cmd,
                      (unsigned long long)c->a_sz, (unsigned long long)c->x_sz, (unsigned long long)c->w_sz,
                      (unsigned long long)c->b_sz, (unsigned long long)c->c_sz, c->in_n);
        if (c->cmd == 0) {
            uint8_t pkt[0x400];
            size_t n = 0;
            if (take_log_packet(c, pkt, sizeof pkt, &n)) {
                lm_log(pkt, n);
            } else {
                host_log_sync("lm", "ILogger Log had no packet");
            }
            c->ok = 1;
        } else if (c->cmd == 1) {
            c->ok = 1;
        }
        return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------- applet */
static int am_msg_sent;
static int am_launch_user_given;
static int am_overclock;

static int svc_am(IpcCall *c) {
    if (named(c, "appletOE")) {
        if (c->cmd == 0 || c->cmd == 10) {
            child(c, "am:IApplicationProxy");
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "am:IApplicationProxy")) {
        const char *obj = NULL;
        switch (c->cmd) {
        case 0: obj = "am:ICommonStateGetter"; break;
        case 1: obj = "am:ISelfController"; break;
        case 2: obj = "am:IWindowController"; break;
        case 3: obj = "am:IAudioController"; break;
        case 4: obj = "am:IDisplayController"; break;
        case 10: obj = "am:IProcessWindingController"; break;
        case 11: obj = "am:ILibraryAppletCreator"; break;
        case 20: obj = "am:IApplicationFunctions"; break;
        case 40: obj = "am:IPerformanceFunctions"; break;
        case 60: obj = "am:IGraphicsScalingParametersFunctions"; break;
        case 1000: obj = "am:IDebugFunctions"; break;
        default: break;
        }
        if (!obj) {
            return 1;
        }
        host_log_sync("ipc", "am:IApplicationProxy cmd=%u -> %s", c->cmd, obj);
        child(c, obj);
        c->ok = 1;
        return 1;
    }
    if (named(c, "am:IPerformanceFunctions")) {
        /* Switch 2. IsCpuOverclockEnabled is a bool. Docked, not overclocked, until set. */
        if (c->cmd == 0) {
            push_u8(c, (uint8_t)(am_overclock ? 1 : 0));
            c->ok = 1;
        } else if (c->cmd == 1) {
            am_overclock = arg32(c, 0) != 0;
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "am:IGraphicsScalingParametersFunctions")) {
        /* GetGraphicsScalingParameters is what nn::oe::GetCurrentGraphicsScale reads.
         * Upstream returns scale 10 (1.0x) and two zeros. The debug setters only succeed. */
        if (c->cmd == 10) {
            push_u32(c, 10);
            push_u32(c, 0);
            push_u32(c, 0);
            c->ok = 1;
        } else if (c->cmd == 1000 || c->cmd == 1010 || c->cmd == 1020 || c->cmd == 1030 || c->cmd == 1040 ||
                   c->cmd == 1050) {
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "am:ICommonStateGetter")) {
        switch (c->cmd) {
        case 0: c->ok = copy_event(c, 1); break;
        case 1:
            if (!am_msg_sent) {
                am_msg_sent = 1;
                push_u32(c, 15);
            } else {
                c->result = AM_NO_MESSAGE;
            }
            c->ok = 1;
            break;
        case 5: push_u8(c, 1); c->ok = 1; break; /* OperationMode Console, docked */
        case 6: push_u32(c, 1); c->ok = 1; break; /* PerformanceMode Boost */
        case 7: push_u8(c, 1); c->ok = 1; break; /* in the cradle */
        case 8: push_u8(c, 0); c->ok = 1; break;
        case 9: push_u8(c, 1); c->ok = 1; break; /* FocusState InFocus */
        case 60: {
            extern int barrel_render_height(void) __attribute__((weak));
            const int h = barrel_render_height ? barrel_render_height() : sar_render_height(host_ini_int("render_height", 1080));
            push_u32(c,(uint32_t)sar_render_width(h));
            push_u32(c,(uint32_t)h);
            c->ok=1;
            break;
        }
        case 61: {
            const uint32_t event = ipc_display_event(c->session, 3);
            if (event) c->copy_h[c->ncopy++] = event;
            else c->result = MR(1, 103);
            c->ok = 1;
            break;
        }
        case 66: case 67: case 900: c->ok = 1; break;
        case 68: push_u32(c, 0); c->ok = 1; break; /* GetBuiltInDisplayType */
        case 91: push_u32(c, 0x00020003); c->ok = 1; break;
        case 200: push_u32(c, 1); c->ok = 1; break; /* docked system info */
        case 300: push_u32(c, 1); c->ok = 1; break;
        default: break;
        }
        return 1;
    }
    if (named(c, "am:ISelfController")) {
        switch (c->cmd) {
        case 0: case 1: case 2: case 3: case 4: case 10: case 11: case 12: case 13: case 14:
        case 15: case 16: case 17: case 18: case 19: case 20: case 50: case 51: case 60:
        case 61: case 62: case 64: case 65: case 68: case 72: case 80: case 100: case 110:
        case 130:
            c->ok = 1;
            break;
        case 9: case 91: c->ok = copy_event(c, 0); break;
        case 40: push_u64(c, 1); c->ok = 1; break;
        case 41: case 67: case 69: push_u8(c, 0); c->ok = 1; break;
        case 63: push_u32(c, 0); c->ok = 1; break;
        case 90: push_u64(c, 0); c->ok = 1; break;
        case 2000:
            /* GetGraphicsSupervisor. The SDK reads a CMIF copy handle, then
             * speaks TIPC on that session. A move handle comes back as 0. */
            if (copy_session(c, "gsv")) {
                host_log_sync("gsv", "GetGraphicsSupervisor copy handle %u", c->copy_h[c->ncopy - 1]);
                c->ok = 1;
            }
            break;
        case 2100: /* SetRecordingLayerEnabled */
        case 2200: /* SetSharingLayerEnabled */
        case 2300: /* SetCopyrightLayerEnabled */
        case 2400: /* SetRtcScreenSharingAudioEnabled(bool): setter, no output */
        case 2401: /* SetStreamPlayMirroringAudioEnabled */
        case 2402:
            c->ok = 1;
            break;
        default: break;
        }
        return 1;
    }
    if (named(c, "am:IWindowController")) {
        switch (c->cmd) {
        case 1: push_u64(c, 0x1000); c->ok = 1; break;
        case 2: push_u64(c, 0); c->ok = 1; break;
        case 10: case 11: case 12: case 20: case 21: c->ok = 1; break;
        default: break;
        }
        return 1;
    }
    if (named(c, "am:IAudioController")) {
        switch (c->cmd) {
        case 0: case 3: case 4: case 5: c->ok = 1; break;
        case 1: case 2: {
            float one = 1.0f;
            push(c, &one, 4);
            c->ok = 1;
            break;
        }
        default: break;
        }
        return 1;
    }
    if (named(c, "am:IDisplayController") || named(c, "am:IProcessWindingController") ||
        named(c, "am:IDebugFunctions")) {
        return 1;
    }
    if (named(c, "am:ILibraryAppletCreator")) {
        if (c->cmd == 10) {
            child(c, "am:IStorage");
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "am:ILaunchUserStorage")) {
        if (c->cmd == 0) c->ok = child(c, "am:ILaunchUserAccessor");
        return 1;
    }
    if (named(c, "am:ILaunchUserAccessor")) {
        uint8_t data[0x88] = {0};
        if (c->cmd == 0) {
            push_u64(c, sizeof data);
            c->ok = 1;
        } else if (c->cmd == 11) {
            const uint32_t header[2] = {0xc79497ca, 1};
            memcpy(data, header, sizeof header);
            memcpy(data + sizeof header, k_uid, sizeof k_uid);
            const uint64_t offset = arg64(c, 0);
            const uint64_t addr = c->b_addr ? c->b_addr : c->c_addr;
            const uint64_t capacity = c->b_addr ? c->b_sz : c->c_sz;
            if (offset < sizeof data && capacity) {
                size_t n = sizeof data - (size_t)offset;
                if (capacity < n) n = (size_t)capacity;
                if (!guest_range_committed(addr, n)) { c->result = AM_NO_DATA; c->ok = 1; return 1; }
                gwrite(addr, data + offset, n);
            }
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "am:IStorage")) {
        if (c->cmd == 0) {
            child(c, "am:IStorageAccessor");
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "am:IStorageAccessor")) {
        if (c->cmd == 0) {
            push_u64(c, 0);
            c->ok = 1;
        } else if (c->cmd == 10 || c->cmd == 11) {
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "am:IApplicationFunctions")) {
        switch (c->cmd) {
        case 1: /* PopLaunchParameter: the desktop port supplies the local player once. */
            if (arg32(c, 0) == 2 && !__atomic_exchange_n(&am_launch_user_given, 1, __ATOMIC_ACQ_REL)) {
                child(c, "am:ILaunchUserStorage");
            } else {
                c->result = AM_NO_DATA;
            }
            c->ok = 1;
            break;
        case 20: case 25: push_u64(c, 0); c->ok = 1; break;
        case 21: {
            /* GetDesiredLanguage uses a fixed eight-byte, zero-padded code. */
            const BrLanguage *language = br_game_language();
            push(c, language->code, sizeof language->code);
            static atomic_flag reported = ATOMIC_FLAG_INIT;
            if (!atomic_flag_test_and_set(&reported))
                host_log("language", "GetDesiredLanguage returned %s", language->code);
            c->ok = 1;
            break;
        }
        case 23: {
            char v[16] = "1.2.0";
            push(c, v, 16);
            c->ok = 1;
            break;
        }
        case 26: case 28: push_u64(c, 0x10000000); push_u64(c, 0x10000000); c->ok = 1; break;
        case 40: case 65: push_u8(c, 0); c->ok = 1; break;
        case 50: {
            uint8_t id[16] = {0x52, 0x45, 0x43, 0x4f, 0x4d, 0x50};
            push(c, id, 16);
            c->ok = 1;
            break;
        }
        case 123: {
            int32_t n = -1;
            push(c, &n, 4);
            c->ok = 1;
            break;
        }
        case 130: case 140: case 150: case 160: case 210: case 320: case 321:
            c->ok = copy_event(c, 0);
            break;
        case 141: case 151: c->result = AM_NO_DATA; c->ok = 1; break;
        case 22: case 30: case 31: case 32: case 33: case 60: case 66: case 67: case 90:
        case 100: case 101: case 102: case 124: case 131: case 170:
            c->ok = 1;
            break;
        default: break;
        }
        return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------- time */
static int64_t steady_s(void) {
    uint64_t f = rt_cntfrq();
    if (!f) {
        f = 19200000;
    }
    return (int64_t)(rt_cntvct() / f);
}

static void time_shmem(uint8_t *p) {
    int64_t steady = steady_s();
    int64_t now = (int64_t)time(NULL);
    int64_t off = now - steady;
    uint8_t ctx[0x20];
    int i;
    memset(p, 0, 0x1000);
    memset(ctx, 0, sizeof ctx);
    memcpy(ctx, &off, 8);
    memcpy(ctx + 8, &steady, 8);
    memcpy(ctx + 16, k_steady, 16);
    for (i = 0; i < 2; i++) {
        memcpy(p + 8 + i * 0x18 + 8, k_steady, 16);
        memcpy(p + 0x38 + 8 + i * 0x20, ctx, 0x20);
        memcpy(p + 0x80 + 8 + i * 0x20, ctx, 0x20);
        memcpy(p + 0xD8 + i * 0x38 + 0x28, k_steady, 16);
    }
}

/* ClockSnapshot is 0xD0. Location is UTC. Both clocks follow the host clock. */
static void fill_clock_snapshot(uint8_t snap[0xD0], uint8_t type, const uint8_t *user_ctx,
                                const uint8_t *net_ctx) {
    int64_t steady = steady_s();
    int64_t now = (int64_t)time(NULL);
    int64_t off = now - steady;
    uint8_t ctx[0x20];
    time_t tt;
    struct tm g;
    int16_t year;
    int8_t md[6];
    uint32_t extra[2];
    char tz[8];
    uint32_t dst = 0;
    int32_t utc = 0;
    int i;
    memset(snap, 0, 0xD0);
    memset(ctx, 0, sizeof ctx);
    memcpy(ctx, &off, 8);
    memcpy(ctx + 8, &steady, 8);
    memcpy(ctx + 16, k_steady, 16);
    if (!user_ctx) {
        user_ctx = ctx;
    }
    if (!net_ctx) {
        net_ctx = ctx;
    }
    memcpy(snap + 0x00, user_ctx, 0x20);
    memcpy(snap + 0x20, net_ctx, 0x20);
    memcpy(snap + 0x40, &now, 8);
    memcpy(snap + 0x48, &now, 8);
    tt = (time_t)now;
    memset(&g, 0, sizeof g);
    gmtime_r(&tt, &g);
    year = (int16_t)(g.tm_year + 1900);
    md[0] = (int8_t)(g.tm_mon + 1);
    md[1] = (int8_t)g.tm_mday;
    md[2] = (int8_t)g.tm_hour;
    md[3] = (int8_t)g.tm_min;
    md[4] = (int8_t)g.tm_sec;
    md[5] = 0;
    extra[0] = (uint32_t)g.tm_wday;
    extra[1] = (uint32_t)g.tm_yday;
    memset(tz, 0, sizeof tz);
    memcpy(tz, "UTC", 3);
    for (i = 0; i < 2; i++) {
        uint64_t cal = 0x50 + (uint64_t)i * 8;
        uint64_t info = 0x60 + (uint64_t)i * 0x18;
        memcpy(snap + cal, &year, 2);
        memcpy(snap + cal + 2, md, 6);
        memcpy(snap + info, extra, 8);
        memcpy(snap + info + 8, tz, 8);
        memcpy(snap + info + 16, &dst, 4);
        memcpy(snap + info + 20, &utc, 4);
    }
    memcpy(snap + 0x90, &steady, 8);
    memcpy(snap + 0x98, k_steady, 16);
    memcpy(snap + 0xA8, "UTC", 3);
    snap[0xCC] = 0;
    snap[0xCD] = type;
}

static int write_clock_snapshot(IpcCall *c, const uint8_t snap[0xD0]) {
    if (c->c_addr && c->c_sz >= 0xD0) {
        gwrite(c->c_addr, snap, 0xD0);
        return 1;
    }
    if (c->b_addr && c->b_sz >= 0xD0) {
        gwrite(c->b_addr, snap, 0xD0);
        return 1;
    }
    if (c->w_addr && c->w_sz >= 0xD0) {
        gwrite(c->w_addr, snap, 0xD0);
        return 1;
    }
    return 0;
}

static int read_snap(uint64_t addr, uint64_t sz, uint8_t out[0xD0]) {
    if (!addr || sz < 0xD0) {
        return 0;
    }
    gread(addr, out, 0xD0);
    return 1;
}

static int svc_time(IpcCall *c) {
    int root = prefix(c, "time:") && !named(c, "time:ISystemClock") && !named(c, "time:ISteadyClock") &&
               !named(c, "time:ITimeZoneService") && strncmp(c->svc, "time:I", 7) != 0;
    if (root || (c->svc && strncmp(c->svc, "time:", 5) == 0 && strchr(c->svc, 'I') == NULL)) {
        switch (c->cmd) {
        case 0: case 4: child(c, "time:ISystemClock"); c->ok = 1; break;
        case 1: case 5: child(c, "time:ISystemClock"); c->ok = 1; break;
        case 2: child(c, "time:ISteadyClock"); c->ok = 1; break;
        case 3: child(c, "time:ITimeZoneService"); c->ok = 1; break;
        case 20: {
            uint8_t mem[0x1000];
            uint32_t h;
            time_shmem(mem);
            h = ipc_shmem_new(mem, sizeof mem);
            if (h && c->ncopy < 4) {
                c->copy_h[c->ncopy++] = h;
                c->ok = 1;
            }
            break;
        }
        case 30: case 31: c->ok = copy_event(c, 0); break;
        case 50: case 101: c->ok = 1; break;
        case 51: push_u64(c, (uint64_t)time(NULL)); c->ok = 1; break;
        case 100: push_u8(c, 0); c->ok = 1; break;
        case 102: push_u32(c, 2024); c->ok = 1; break;
        case 200: push_u8(c, 1); c->ok = 1; break;
        case 300: push_u64(c, arg64(c, 0)); c->ok = 1; break;
        case 400: {
            uint8_t snap[0xD0];
            uint8_t type = c->in_n ? c->in[0] : 0;
            fill_clock_snapshot(snap, type, NULL, NULL);
            write_clock_snapshot(c, snap);
            host_log_sync("time", "GetClockSnapshot type=%u", type);
            c->ok = 1;
            break;
        }
        case 401: {
            uint8_t snap[0xD0];
            uint8_t type = c->in_n ? c->in[0] : 0;
            const uint8_t *user = c->in_n >= 8 + 0x20 ? c->in + 8 : NULL;
            const uint8_t *net = c->in_n >= 8 + 0x40 ? c->in + 8 + 0x20 : NULL;
            fill_clock_snapshot(snap, type, user, net);
            write_clock_snapshot(c, snap);
            host_log_sync("time", "GetClockSnapshotFromSystemClockContext type=%u", type);
            c->ok = 1;
            break;
        }
        case 500:
        case 501: {
            uint8_t a[0xD0], b[0xD0];
            int64_t span_ns = 0;
            int have_b = read_snap(c->a2_addr, c->a2_sz, b);
            if (!read_snap(c->a_addr ? c->a_addr : c->x_addr, c->a_addr ? c->a_sz : c->x_sz, a)) {
                memset(a, 0, sizeof a);
            }
            if (!have_b) {
                memset(b, 0, sizeof b);
            }
            if (c->cmd == 500) {
                int64_t oa = 0, ob = 0;
                int same = memcmp(a + 0x10, b + 0x10, 16) == 0;
                int both_auto = a[0xCC] && b[0xCC];
                memcpy(&oa, a, 8);
                memcpy(&ob, b, 8);
                if (same && !both_auto) {
                    span_ns = (ob - oa) * 1000000000ll;
                }
            } else {
                int64_t ta = 0, tb = 0;
                int same = memcmp(a + 0x98, b + 0x98, 16) == 0;
                memcpy(&ta, a + 0x90, 8);
                memcpy(&tb, b + 0x90, 8);
                if (same) {
                    span_ns = (tb - ta) * 1000000000ll;
                }
            }
            push_u64(c, (uint64_t)span_ns);
            host_log_sync("time", "time cmd=%u span_ns=%lld", c->cmd, (long long)span_ns);
            c->ok = 1;
            break;
        }
        default: break;
        }
        return 1;
    }
    if (named(c, "time:ISystemClock")) {
        if (c->cmd == 0) {
            push_u64(c, (uint64_t)time(NULL));
            c->ok = 1;
        } else if (c->cmd == 2) {
            int64_t steady = steady_s();
            int64_t off = (int64_t)time(NULL) - steady;
            uint8_t ctx[0x20];
            memset(ctx, 0, sizeof ctx);
            memcpy(ctx, &off, 8);
            memcpy(ctx + 8, &steady, 8);
            memcpy(ctx + 16, k_steady, 16);
            push(c, ctx, 0x20);
            c->ok = 1;
        } else if (c->cmd == 4) {
            c->ok = copy_event(c, 0);
        } else if (c->cmd == 1 || c->cmd == 3) {
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "time:ISteadyClock")) {
        if (c->cmd == 0) {
            int64_t s = steady_s();
            uint8_t tp[0x18];
            memset(tp, 0, sizeof tp);
            memcpy(tp, &s, 8);
            memcpy(tp + 8, k_steady, 16);
            push(c, tp, 0x18);
            c->ok = 1;
        } else if (c->cmd == 2 || c->cmd == 200) {
            push_u64(c, 0);
            c->ok = 1;
        } else if (c->cmd == 100) {
            push_u64(c, (uint64_t)time(NULL));
            c->ok = 1;
        } else if (c->cmd == 101) {
            push_u8(c, 0);
            c->ok = 1;
        } else if (c->cmd == 102) {
            push_u32(c, 0);
            c->ok = 1;
        } else if (c->cmd == 3 || c->cmd == 201) {
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "time:ITimeZoneService")) {
        if (c->cmd == 0) {
            char loc[0x24];
            memset(loc, 0, sizeof loc);
            memcpy(loc, "UTC", 3);
            push(c, loc, 0x24);
            c->ok = 1;
        } else if (c->cmd == 2) {
            push_u32(c, 1);
            c->ok = 1;
        } else if (c->cmd == 100 || c->cmd == 101) {
            time_t tt = (time_t)arg64(c, 0);
            struct tm lt;
            int16_t year;
            int8_t md[6];
            uint32_t extra[2];
            char tz[8];
            uint32_t dst;
            int32_t off = 0;
            memset(&lt, 0, sizeof lt);
            gmtime_r(&tt, &lt);
            year = (int16_t)(lt.tm_year + 1900);
            md[0] = (int8_t)(lt.tm_mon + 1);
            md[1] = (int8_t)lt.tm_mday;
            md[2] = (int8_t)lt.tm_hour;
            md[3] = (int8_t)lt.tm_min;
            md[4] = (int8_t)lt.tm_sec;
            md[5] = 0;
            extra[0] = (uint32_t)lt.tm_wday;
            extra[1] = (uint32_t)lt.tm_yday;
            memset(tz, 0, sizeof tz);
            memcpy(tz, "UTC", 3);
            dst = 0;
            push(c, &year, 2);
            push(c, md, 6);
            push(c, extra, 8);
            push(c, tz, 8);
            push(c, &dst, 4);
            push(c, &off, 4);
            c->ok = 1;
        } else if (c->cmd == 201 || c->cmd == 202) {
            push_u32(c, 1);
            c->ok = 1;
        } else if (c->cmd == 1 || c->cmd == 4 || c->cmd == 5) {
            c->ok = 1;
        }
        return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------- account, nifm, pctl, aoc, nfp, ssl, csrng */
static int svc_acc(IpcCall *c) {
    if (prefix(c, "acc:u") || named(c, "acc:su") || named(c, "acc:aa")) {
        switch (c->cmd) {
        case 0: {
            int32_t n = 1;
            push(c, &n, 4);
            c->ok = 1;
            break;
        }
        case 1: push_u8(c, 1); c->ok = 1; break;
        case 2: case 3: case 60: case 131:
            if (c->b_addr && c->b_sz >= 16) {
                gwrite(c->b_addr, k_uid, 16);
            }
            c->ok = 1;
            break;
        case 4: case 51: push(c, k_uid, 16); c->ok = 1; break;
        case 5: child(c, "acc:IProfile"); c->ok = 1; break;
        case 50: case 150: push_u8(c, 0); c->ok = 1; break;
        case 100: case 110: case 111: case 140: case 160: c->ok = 1; break;
        case 101: child(c, "acc:IManagerForApplication"); c->ok = 1; break;
        default: break;
        }
        return 1;
    }
    if (named(c, "acc:IProfile")) {
        uint8_t pb[0x38];
        memset(pb, 0, sizeof pb);
        memcpy(pb, k_uid, 16);
        {
            uint64_t edit = 1700000000;
            memcpy(pb + 16, &edit, 8);
        }
        memcpy(pb + 24, "Player", 6);
        if (c->cmd == 0) {
            if (c->b_addr) {
                gwrite(c->b_addr, NULL, (size_t)c->b_sz);
            }
            push(c, pb, 0x38);
            c->ok = 1;
        } else if (c->cmd == 1) {
            push(c, pb, 0x38);
            c->ok = 1;
        } else if (c->cmd == 10 || c->cmd == 11) {
            push_u32(c, 0);
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "acc:IManagerForApplication")) {
        if (c->cmd == 0) {
            c->result = MR(124, 280);
            c->ok = 1;
        } else if (c->cmd == 1) {
            push_u64(c, 0x0123456789abcdefull);
            c->ok = 1;
        }
        return 1;
    }
    if (prefix(c, "nifm:")) {
        if (!named(c, "nifm:IGeneralService") && !named(c, "nifm:IRequest")) {
            if (c->cmd == 4 || c->cmd == 5) {
                child(c, "nifm:IGeneralService");
                c->ok = 1;
            }
            return 1;
        }
    }
    if (named(c, "nifm:IGeneralService")) {
        if (c->cmd == 1) {
            uint8_t id[16] = {1};
            push(c, id, 16);
            c->ok = 1;
        } else if (c->cmd == 4) {
            child(c, "nifm:IRequest");
            c->ok = 1;
        } else if (c->cmd == 5 || c->cmd == 12 || c->cmd == 15 || c->cmd == 18) {
            c->result = NIFM_DOWN;
            c->ok = 1;
        } else if (c->cmd == 21 || c->cmd == 22) {
            push_u8(c, 0);
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "nifm:IRequest")) {
        if (c->cmd == 0) {
            int32_t n = 1;
            push(c, &n, 4);
            c->ok = 1;
        } else if (c->cmd == 1) {
            c->result = NIFM_DOWN;
            c->ok = 1;
        } else if (c->cmd == 2) {
            c->ok = copy_event(c, 0) && copy_event(c, 0);
        } else {
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "pctl") || named(c, "pctl:s") || named(c, "pctl:a") || named(c, "pctl:r")) {
        if (c->cmd == 0 || c->cmd == 1) {
            child(c, "pctl:IParentalControlService");
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "pctl:IParentalControlService")) {
        switch (c->cmd) {
        case 1018: case 1065: push_u8(c, 1); c->ok = 1; break;
        case 1031: case 1061: case 1062: push_u8(c, 0); c->ok = 1; break;
        case 1032: push_u32(c, 0); c->ok = 1; break;
        case 1: case 1001: case 1013: case 1017: case 1064: case 1403: c->ok = 1; break;
        default: break;
        }
        return 1;
    }
    if (named(c, "aoc:u")) {
        switch (c->cmd) {
        case 2: case 3: {
            int32_t n = 0;
            push(c, &n, 4);
            c->ok = 1;
            break;
        }
        case 5: push_u64(c, 0x0400E88025B1B000ull); c->ok = 1; break;
        case 7: case 11: case 12: case 50: c->ok = 1; break;
        case 8: case 10: c->ok = copy_event(c, 0); break;
        case 100: case 101: child(c, "aoc:IPurchaseEventManager"); c->ok = 1; break;
        default: break;
        }
        return 1;
    }
    if (named(c, "aoc:IPurchaseEventManager")) {
        if (c->cmd == 2) {
            c->ok = copy_event(c, 0);
        } else if (c->cmd == 3 || c->cmd == 4) {
            c->result = MR(164, 400);
            c->ok = 1;
        } else if (c->cmd == 0 || c->cmd == 1) {
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "nfp:user")) {
        if (c->cmd == 0) {
            child(c, "nfp:IUser");
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "nfp:IUser")) {
        static int inited;
        switch (c->cmd) {
        case 0: inited = 1; c->ok = 1; break;
        case 1: inited = 0; c->ok = 1; break;
        case 2: {
            int32_t n = 0;
            if (inited && c->c_addr && c->c_sz >= 8) {
                uint64_t z = 0;
                gwrite(c->c_addr, &z, 8);
                n = 1;
            } else if (!inited) {
                c->result = NFP_BAD;
            }
            push(c, &n, 4);
            c->ok = 1;
            break;
        }
        case 3: case 4: case 6: c->ok = 1; break;
        case 17: case 18: case 23: c->ok = copy_event(c, 0); break;
        case 19: push_u32(c, inited ? 1 : 0); c->ok = 1; break;
        case 20: case 21: push_u32(c, 0); c->ok = 1; break;
        case 22: push_u32(c, 0xD8); c->ok = 1; break;
        default:
            if (c->cmd >= 5 && c->cmd <= 16) {
                c->result = NFP_BAD;
                c->ok = 1;
            }
            break;
        }
        return 1;
    }
    if (named(c, "csrng")) {
        if (c->cmd == 0 && c->b_addr) {
            size_t i;
            for (i = 0; i < c->b_sz; i++) {
                uint8_t b = (uint8_t)(rt_cntvct() >> (i & 7));
                gwrite(c->b_addr + i, &b, 1);
            }
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "ssl") || named(c, "ssl:s")) {
        if (c->cmd == 0) {
            child(c, "ssl:ISslContext");
            c->ok = 1;
        } else if (c->cmd == 5) {
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "ssl:ISslContext")) {
        c->ok = 1;
        return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------- hid */
static int svc_hid(IpcCall *c) {
    if (!(named(c, "hid") || named(c, "hid:sys") || named(c, "hid:dbg") || named(c, "hid:IAppletResource") ||
          named(c, "hid:IActiveVibrationDeviceList"))) {
        return 0;
    }
    if (named(c, "hid:IAppletResource")) {
        if (c->cmd == 0) {
            uint32_t h = ipc_hid_shmem_new();
            if (h && c->ncopy < 4) {
                c->copy_h[c->ncopy++] = h;
                c->ok = 1;
            }
        }
        return 1;
    }
    if (named(c, "hid:IActiveVibrationDeviceList")) {
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 0) {
        child(c, "hid:IAppletResource");
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 40 || c->cmd == 106 || c->cmd == 211 || c->cmd == 309 || c->cmd == 525 || c->cmd == 1001) {
        c->ok = copy_event(c, 0);
        return 1;
    }
    if (named(c, "hid")) {
        switch (c->cmd) {
        case 100:
            if (c->in_n >= 4) hid_set_styles(arg32(c, 0));
            c->ok = 1;
            return 1;
        case 101:
            push_u64(c, hid_get_styles());
            c->ok = 1;
            return 1;
        case 120:
            if (c->in_n >= 12) hid_set_hold(arg32(c, 8));
            c->ok = 1;
            return 1;
        case 121:
            push_u64(c, hid_get_hold());
            c->ok = 1;
            return 1;
        }
    }
    if (c->cmd == 200) {
        uint32_t h = arg32(c, 0);
        uint32_t info[2] = {1, ((h >> 16) & 0xff) == 1 ? 2u : 1u};
        push(c, info, 8);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 203) {
        child(c, "hid:IActiveVibrationDeviceList");
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 205) {
        uint8_t yes[8] = {1};
        push(c, yes, 8);
        c->ok = 1;
        return 1;
    }
    {
        static uint8_t seen[2048];
        if (c->cmd < 2048 && !seen[c->cmd]) {
            seen[c->cmd] = 1;
            host_log_sync("hid", "command %u accepted", c->cmd);
        }
    }
    c->ok = 1;
    return 1;
}

/* ---------------------------------------------------------------- filesystem */
#define FS_NODES 48
static pthread_mutex_t fs_nodes_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int live;
    int fd;
    char path[360];
    int romfs;
} g_fs[FS_NODES];

static int fs_slot(const char *path, int fd, int romfs) {
    int i;
    pthread_mutex_lock(&fs_nodes_lock);
    for (i = 1; i < FS_NODES; i++) {
        if (!g_fs[i].live) {
            memset(&g_fs[i], 0, sizeof g_fs[i]);
            g_fs[i].live = 1;
            g_fs[i].fd = fd;
            g_fs[i].romfs = romfs;
            snprintf(g_fs[i].path, sizeof g_fs[i].path, "%s", path ? path : "");
            pthread_mutex_unlock(&fs_nodes_lock);
            return i;
        }
    }
    pthread_mutex_unlock(&fs_nodes_lock);
    return 0;
}

static int fs_id(const char *svc) {
    const char *s = strrchr(svc, '/');
    if (!s || !s[1]) {
        return 0;
    }
    return atoi(s + 1);
}

void ipc_svc_resource_change(const char *name, int change) {
    if (!name || (strncmp(name, "fs:file/", 8) && strncmp(name, "fs:dir/", 7))) return;
    int id = fs_id(name);
    pthread_mutex_lock(&fs_nodes_lock);
    if (id > 0 && id < FS_NODES && g_fs[id].live) {
        g_fs[id].live += change;
        if (!g_fs[id].live) {
            if (g_fs[id].fd >= 0) close(g_fs[id].fd);
            memset(&g_fs[id], 0, sizeof g_fs[id]);
        }
    }
    pthread_mutex_unlock(&fs_nodes_lock);
}

/* File I/O is positional. Pin the open file until a request finishes so a
 * simultaneous close cannot recycle its descriptor or its object slot. */
static int fs_acquire_file(int id) {
    int fd = -1;
    pthread_mutex_lock(&fs_nodes_lock);
    if (id > 0 && id < FS_NODES && g_fs[id].live && g_fs[id].fd >= 0) {
        ++g_fs[id].live;
        fd = g_fs[id].fd;
    }
    pthread_mutex_unlock(&fs_nodes_lock);
    return fd;
}

static int join_root(char *out, size_t cap, const char *sub) {
    const char *root = host_data_root();
    int len = snprintf(out, cap, "%s/%s", root ? root : ".", sub);
    return len >= 0 && (size_t)len < cap && (mkdir(out, 0755) == 0 || errno == EEXIST);
}

/* Keep save operations anchored as directories are traversed. */
static int save_parent(const char *root, char *path, const char **leaf) {
    char *state = NULL;
    char *part = strtok_r(path, "/", &state);
    /* The console's *at adapter records directory handles opened by openat. */
    int dir = openat(AT_FDCWD, root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    *leaf = ".";
    while (dir >= 0 && part) {
        char *next = strtok_r(NULL, "/", &state);
        if (!next) {
            *leaf = part;
            break;
        }
        int child_dir = openat(dir, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        close(dir);
        dir = child_dir;
        part = next;
    }
    return dir;
}

static int under_root(const char *root, const char *rel, char *out, size_t cap) {
    size_t i;
    if (!rel) {
        return 0;
    }
    while (*rel == '/') {
        rel++;
    }
    for (i = 0; rel[i]; i++) {
        if (rel[i] == '.' && rel[i + 1] == '.') {
            return 0;
        }
    }
    int n = snprintf(out, cap, "%s/%s", root, rel);
    return n >= 0 && (size_t)n < cap;
}

static int svc_fs(IpcCall *c) {
    if (named(c, "fsp-srv")) {
        switch (c->cmd) {
        case 1: case 22: case 1003: case 1004: case 1006: case 1016: case 1017: case 1018:
            c->ok = 1;
            break;
        case 18: child(c, "fs:sdcard"); c->ok = 1; break;
        case 51: case 52: case 53:
            child(c, "fs:save");
            host_log("fs", "mounted the game save (command %u)", c->cmd);
            c->ok = 1;
            break;
        case 61: child(c, "fs:ISaveDataInfoReader"); c->ok = 1; break;
        case 200: case 203: case 205:
            host_log_sync("fs", "opening the romfs (command %u)", c->cmd);
            child(c, "fs:IStorage");
            c->ok = 1;
            break;
        case 202: c->result = FS_TARGET; c->ok = 1; break;
        case 1005: push_u32(c, 0); c->ok = 1; break;
        case 1011: push_u32(c, 0); push_u32(c, 1); c->ok = 1; break;
        default: break;
        }
        return 1;
    }
    if (named(c, "fs:ISaveDataInfoReader")) {
        if (c->cmd == 0) {
            push_u64(c, 0);
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "fs:IStorage")) {
        if (c->cmd == 0) {
            uint64_t off = arg64(c, 0);
            uint64_t sz = arg64(c, 8);
            uint64_t total = fs_romfs_size();
            // Read directly into the committed output. A transfer can cross
            // archive extents, virtual padding and menu overlays, so consume
            // the actual byte count and bound each call independently.
            uint64_t done = 0;
            static atomic_uint logged;
            if (c->b_sz && sz > c->b_sz) sz = c->b_sz;
            uint8_t *dst = sz ? guest_ptr(c->b_addr) : NULL;
            if (sz && (off >= total || sz > total - off || !dst || !guest_range_committed(c->b_addr, sz))) {
                host_log_sync("fs", "IStorage Read out of range off=0x%llx size=0x%llx storage=0x%llx",
                              (unsigned long long)off, (unsigned long long)sz, (unsigned long long)total);
                c->result = FS_OUT_OF_RANGE;
                c->ok = 1;
                return 1;
            }
            const uint64_t start = sz >= 65536 ? rt_cntvct() : 0;
            unsigned blocks = 0;
            while (done < sz) {
                const uint32_t limit = 256u << 10;
                uint32_t n = (uint32_t)((sz - done) > limit ? limit : (sz - done));
                int got = fs_romfs_read(off + done, dst + done, n);
                if (got <= 0 || (uint32_t)got > n) {
                    host_log_sync("fs", "IStorage Read failed off=0x%llx size=0x%llx at +0x%llx",
                                  (unsigned long long)off, (unsigned long long)sz, (unsigned long long)done);
                    c->result = FS_OUT_OF_RANGE;
                    break;
                }
                ++blocks;
                done += (uint64_t)got;
            }
            const uint64_t ticks = start ? rt_cntvct() - start : 0;
            // Never force a log fsync on the asset loading thread for success.
            if (c->result == 0 && (sz >= 0x100000ull || ticks >= rt_cntfrq()/120 ||
                (atomic_load_explicit(&logged,memory_order_relaxed) < 4 &&
                 atomic_fetch_add_explicit(&logged,1,memory_order_relaxed) < 4))) {
                host_log("fs", "IStorage Read off=0x%llx size=0x%llx copied=%llu blocks=%u elapsed=%.3f ms",
                         (unsigned long long)off, (unsigned long long)sz, (unsigned long long)done,
                         blocks, (double)ticks * 1000. / rt_cntfrq());
            }
            c->ok = 1;
        } else if (c->cmd == 4) {
            push_u64(c, fs_romfs_size());
            c->ok = 1;
        } else if (c->cmd == 5) {
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "fs:save") || named(c, "fs:sdcard")) {
        char root[400], rel[300], full[512];
        struct stat st;
        int save = named(c, "fs:save");
        int dir = AT_FDCWD;
        const char *leaf = full;
        char parts[sizeof rel];
        guest_path(c, rel, sizeof rel);
        int valid = join_root(root, sizeof root, save ? "save" : "sdcard") &&
                    under_root(root, rel, full, sizeof full);
        if (valid && save && (c->cmd <= 10 || c->cmd == 13)) {
            snprintf(parts, sizeof parts, "%s", rel);
            dir = save_parent(root, parts, &leaf);
            valid = dir >= 0;
        }
        if (!valid && c->cmd <= 14) {
            c->result = FS_NOT_FOUND;
            c->ok = 1;
            if (c->cmd == 7 || c->cmd == 8) {
                host_log_sync("fs", "%s cmd=%u path='%s' result=0x%x", c->svc, c->cmd, rel, c->result);
            }
            return 1;
        }
        switch (c->cmd) {
        case 0:
            if (save) {
                uint64_t bytes = arg64(c, 8);
                if (bytes > INT64_MAX) c->result = FS_OUT_OF_RANGE;
                else {
                    int fd = openat(dir, leaf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
                    if (fd < 0) c->result = errno == EEXIST ? FS_EXISTS : FS_NOT_FOUND;
                    else {
                        if (ftruncate(fd, (off_t)bytes) != 0) { c->result = FS_TARGET; unlinkat(dir, leaf, 0); }
                        close(fd);
                    }
                }
            }
            c->ok = 1;
            break;
        case 1:
            if (save && unlinkat(dir, leaf, 0) != 0) {
                int error = errno;
                if (error != ENOENT) {
                    host_log_sync("fs", "DeleteFile '%s' failed (errno %d)", rel, error);
                    c->result = FS_TARGET;
                }
            }
            c->ok = 1;
            break;
        case 2: case 3: case 4: case 10: case 13:
            if (c->cmd == 2 || c->cmd == 13) {
                if (mkdirat(dir, leaf, 0755) != 0 && errno != EEXIST && save) c->result = FS_TARGET;
            }
            c->ok = 1;
            break;
        case 7: {
            int flags = O_RDONLY | O_NONBLOCK | (save ? O_NOFOLLOW : 0);
            int fd = openat(dir, leaf, flags);
            if (fd < 0 || fstat(fd, &st) != 0) {
                c->result = FS_NOT_FOUND;
            } else {
                push_u32(c, S_ISDIR(st.st_mode) ? 0 : 1);
            }
            if (fd >= 0) close(fd);
            host_log_sync("fs", "%s GetEntryType path='%s' result=0x%x", c->svc, rel, c->result);
            c->ok = 1;
            break;
        }
        case 8: {
            int mode = arg32(c, 0);
            int fd = openat(dir, leaf, ((mode & 2) ? O_RDWR : O_RDONLY) | O_NONBLOCK | O_NOFOLLOW);
            int error = fd < 0 ? errno : 0;
            int id = 0;
            char nm[48];
            if (fd >= 0) {
                if (fstat(fd, &st) != 0) error = errno;
                else if (!S_ISREG(st.st_mode)) error = EINVAL;
                else id = fs_slot(full, fd, 0);
            }
            if (!id) {
                if (fd >= 0) {
                    close(fd);
                }
                c->result = FS_NOT_FOUND;
            } else {
                snprintf(nm, sizeof nm, "fs:file/%d", id);
                child(c, nm);
            }
            host_log_sync("fs", "%s OpenFile '%s' mode=%x result=%x errno=%d size=%lld",
                          c->svc, rel, mode, c->result, error, id ? (long long)st.st_size : -1LL);
            c->ok = 1;
            break;
        }
        case 9: {
            if (save) host_log("fs", "OpenDirectory '%s' filter=%x", rel, arg32(c, 0));
            int id = fs_slot(full, -1, 0);
            char nm[48];
            if (!id) {
                c->result = FS_NOT_FOUND;
            } else {
                snprintf(nm, sizeof nm, "fs:dir/%d", id);
                child(c, nm);
            }
            c->ok = 1;
            break;
        }
        case 11: push_u64(c, 4ull << 30); c->ok = 1; break;
        case 12: push_u64(c, 8ull << 30); c->ok = 1; break;
        default: break;
        }
        if (dir >= 0 && dir != AT_FDCWD) close(dir);
        return 1;
    }
    if (prefix(c, "fs:file/")) {
        int id = fs_id(c->svc);
        int fd = fs_acquire_file(id);
        if (fd < 0) {
            host_log_sync("fs", "IFile request %u: file object %d is closed", c->cmd, id);
            c->result = FS_NOT_FOUND;
            c->ok = 1;
            return 1;
        }
        if (c->cmd == 0) {
            uint64_t off = arg64(c, 8);
            uint64_t sz = arg64(c, 16);
            uint8_t tmp[0x1000];
            uint64_t done = 0;
            if (sz > c->b_sz) sz = c->b_sz;
            if (off > INT64_MAX || sz > (uint64_t)INT64_MAX - off ||
                (sz && !guest_range_committed(c->b_addr, sz))) c->result = FS_OUT_OF_RANGE;
            while (!c->result && done < sz) {
                size_t n = (size_t)((sz - done) > sizeof tmp ? sizeof tmp : (sz - done));
                ssize_t got = pread(fd, tmp, n, (off_t)(off + done));
                if (got < 0 && errno == EINTR) continue;
                if (got < 0) { c->result = FS_TARGET; break; }
                if (!got) break;
                gwrite(c->b_addr + done, tmp, (size_t)got);
                done += (uint64_t)got;
            }
            host_log("fs", "IFile Read off=%llu got=%llu requested=%llu result=%x",
                     (unsigned long long)off, (unsigned long long)done, (unsigned long long)sz, c->result);
            push_u64(c, done);
            c->ok = 1;
        } else if (c->cmd == 1) {
            uint64_t off = arg64(c, 8);
            uint64_t sz = arg64(c, 16);
            uint8_t tmp[0x1000];
            uint64_t done = 0;
            uint64_t addr = c->a_addr ? c->a_addr : c->x_addr;
            uint64_t capacity = c->a_addr ? c->a_sz : c->x_sz;
            if (sz > capacity || off > INT64_MAX || sz > (uint64_t)INT64_MAX - off ||
                (sz && !guest_range_committed(addr, sz))) c->result = FS_OUT_OF_RANGE;
            while (!c->result && done < sz) {
                size_t n = (size_t)(sz - done > sizeof tmp ? sizeof tmp : sz - done);
                gread(addr + done, tmp, n);
                ssize_t written = pwrite(fd, tmp, n, (off_t)(off + done));
                if (written < 0 && errno == EINTR) continue;
                if (written <= 0) { c->result = FS_TARGET; break; }
                done += (uint64_t)written;
            }
            host_log("fs", "IFile Write off=%llu wrote=%llu requested=%llu result=%x",
                     (unsigned long long)off, (unsigned long long)done, (unsigned long long)sz, c->result);
            c->ok = 1;
        } else if (c->cmd == 4) {
            struct stat st;
            uint64_t sz = 0;
            if (fstat(fd, &st) == 0) sz = (uint64_t)st.st_size;
            else c->result = FS_TARGET;
            host_log("fs", "IFile GetSize %llu result=%x", (unsigned long long)sz, c->result);
            push_u64(c, sz);
            c->ok = 1;
        } else if (c->cmd == 2) {
            if (fsync(fd) != 0) c->result = FS_TARGET;
            c->ok = 1;
        } else if (c->cmd == 3) {
            uint64_t bytes = arg64(c, 0);
            if (bytes > INT64_MAX || ftruncate(fd, (off_t)bytes) != 0) c->result = FS_OUT_OF_RANGE;
            c->ok = 1;
        } else if (c->cmd == 5) {
            c->ok = 1;
        }
        ipc_svc_resource_change(c->svc, -1);
        return 1;
    }
    if (prefix(c, "fs:dir/")) {
        int id = fs_id(c->svc);
        if (c->cmd == 0 || c->cmd == 1) {
            push_u64(c, 0);
            c->ok = 1;
        }
        (void)id;
        return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------- bsd */
static int svc_bsd(IpcCall *c) {
    if (!(named(c, "bsd:u") || named(c, "bsd:s") || named(c, "bsd:a"))) {
        return 0;
    }
#ifdef SAR_GAME_GPU
    extern void sar_local_bsd(IpcCall *);
    sar_local_bsd(c);
    return 1;
#else
    static int32_t next_fd = 3;
    if (c->cmd == 0 || c->cmd == 1 || c->cmd == 36 || c->cmd == 19 || c->cmd == 20 || c->cmd == 21 ||
        c->cmd == 22 || c->cmd == 23) {
        push(c, &(int32_t){0}, 4);
        push(c, &(int32_t){0}, 4);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 2 || c->cmd == 3 || c->cmd == 31) {
        int32_t fd = next_fd++;
        push(c, &fd, 4);
        push(c, &(int32_t){0}, 4);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 6 || c->cmd == 5) {
        push(c, &(int32_t){0}, 4);
        push(c, &(int32_t){0}, 4);
        c->ok = 1;
        return 1;
    }
    {
        int32_t v = -1;
        int32_t err = 45;
        static uint8_t seen[64];
        if (c->cmd < 64 && !seen[c->cmd]) {
            seen[c->cmd] = 1;
            host_log_sync("bsd", "command %u", c->cmd);
        }
        push(c, &v, 4);
        push(c, &err, 4);
        c->ok = 1;
    }
    return 1;
#endif
}

/* nn::err early init. Upstream does not register these; switchbrew does. */
static int svc_err(IpcCall *c) {
    if (named(c, "ectx:aw") || named(c, "ectx:w")) {
        if (c->cmd == 0) {
            host_log_sync("ectx", "%s CreateContextRegistrar", c->svc);
            child(c, "ectx:IContextRegistrar");
            c->ok = 1;
        } else if (c->cmd == 1 || (named(c, "ectx:w") && c->cmd == 2)) {
            host_log_sync("ectx", "%s cmd=%u", c->svc, c->cmd);
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "ectx:IContextRegistrar")) {
        if (c->cmd == 0) {
            host_log_sync("ectx", "IContextRegistrar Complete result=0x%08x", arg32(c, 0));
            push_u32(c, 0);
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "ectx:r")) {
        if (c->cmd == 0) {
            uint8_t z[0x20];
            memset(z, 0, sizeof z);
            push(c, z, sizeof z);
            c->ok = 1;
        } else if (c->cmd == 1 || c->cmd == 2) {
            push_u32(c, 0);
            c->ok = 1;
        }
        if (c->ok) {
            host_log_sync("ectx", "ectx:r cmd=%u", c->cmd);
        }
        return 1;
    }
    if (named(c, "erpt:c")) {
        if (c->cmd <= 15 || c->cmd == 20 || c->cmd == 21 || c->cmd == 22 || c->cmd == 30 || c->cmd == 40) {
            host_log_sync("erpt", "erpt:c cmd=%u", c->cmd);
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "eupld:c")) {
        if (c->cmd <= 3) {
            host_log_sync("eupld", "eupld:c cmd=%u", c->cmd);
            c->ok = 1;
        } else if (c->cmd == 4) {
            push_u8(c, 0);
            host_log_sync("eupld", "eupld:c GetAutoUpload -> 0");
            c->ok = 1;
        }
        return 1;
    }
    if (named(c, "fatal:u")) {
        if (c->cmd <= 3) {
            host_log_sync("fatal", "FATAL fatal:u cmd=%u result=0x%08x (guest thread stops)", c->cmd,
                          arg32(c, 0));
            pthread_exit(NULL);
        }
        return 1;
    }
    return 0;
}

/* ldr:ro and ro:1 are both nn::ro::detail::IRoInterface. The session itself
 * is the interface. Command 0 is LoadModule (MapManualLoadModuleMemory). */
static int svc_ro(IpcCall *c) {
    uint64_t nro;
    uint64_t nsz;
    uint64_t bss;
    uint64_t bss_sz;
    uint32_t magic;
    char tag[5];
    int i;
    if (!(named(c, "ldr:ro") || named(c, "ro:1"))) {
        return 0;
    }
    switch (c->cmd) {
    case 0:
        nro = arg64(c, 8);
        nsz = arg64(c, 16);
        bss = arg64(c, 24);
        bss_sz = arg64(c, 32);
        magic = 0;
        gread(nro + 0x10, &magic, 4);
        for (i = 0; i < 4; i++) {
            unsigned char ch = (unsigned char)((magic >> (8 * i)) & 0xFF);
            tag[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
        }
        tag[4] = 0;
        host_log_sync("ro",
                      "LOAD NRO %s addr=0x%llx size=0x%llx bss=0x%llx bss_size=0x%llx magic=0x%08x '%s' -> 0x%x "
                      "(not mapped)",
                      c->svc, (unsigned long long)nro, (unsigned long long)nsz, (unsigned long long)bss,
                      (unsigned long long)bss_sz, magic, tag, RO_INVALID_NRO);
        push_u64(c, 0);
        c->result = RO_INVALID_NRO;
        c->ok = 1;
        break;
    case 1:
        host_log_sync("ro", "UnloadModule %s nro=0x%llx", c->svc, (unsigned long long)arg64(c, 8));
        c->ok = 1;
        break;
    case 2:
    case 10:
        host_log_sync("ro", "RegisterModuleInfo %s cmd=%u nrr=0x%llx size=0x%llx", c->svc, c->cmd,
                      (unsigned long long)arg64(c, 8), (unsigned long long)arg64(c, 16));
        c->ok = 1;
        break;
    case 3:
        host_log_sync("ro", "UnregisterModuleInfo %s nrr=0x%llx", c->svc, (unsigned long long)arg64(c, 8));
        c->ok = 1;
        break;
    case 4:
        host_log_sync("ro", "RegisterProcessHandle %s", c->svc);
        c->ok = 1;
        break;
    default:
        break;
    }
    return 1;
}

/* gsv is the TIPC session from ISelfController 2000. Commands are the TIPC
 * ids (header type minus 16). Close is header type 15 and never arrives here. */
static void gsv_log_io(IpcCall *c, const char *title) {
    char hex[160];
    size_t n = c->in_n < 64 ? c->in_n : 64;
    hex_bytes(c->in, n, hex, sizeof hex);
    host_log_sync("gsv",
                  "%s in=%zu copy=%d:%u move=%d:%u x=0x%llx/0x%llx a=0x%llx/0x%llx b=0x%llx/0x%llx "
                  "c=0x%llx/0x%llx w=0x%llx/0x%llx raw=%s",
                  title, c->in_n, c->nin_copy, c->nin_copy ? c->in_copy[0] : 0, c->nin_move,
                  c->nin_move ? c->in_move[0] : 0, (unsigned long long)c->x_addr, (unsigned long long)c->x_sz,
                  (unsigned long long)c->a_addr, (unsigned long long)c->a_sz, (unsigned long long)c->b_addr,
                  (unsigned long long)c->b_sz, (unsigned long long)c->c_addr, (unsigned long long)c->c_sz,
                  (unsigned long long)c->w_addr, (unsigned long long)c->w_sz, hex[0] ? hex : "-");
}

#define KR_NOT_IMPL MR(1, 33)
#define KR_BAD_SIZE MR(1, 101)
#define KR_BAD_ADDR MR(1, 102)
#define KR_NO_RES MR(1, 103)
#define KR_BAD_MEM MR(1, 106)
#define KR_BAD_HANDLE MR(1, 114)
#define KR_NOT_FOUND MR(1, 121)
#define KR_BAD_STATE MR(1, 125)
#define KR_BAD_COMBINATION MR(1, 126)

static int g_gsv_boot;
static int g_sync_ctx;
static int g_sync_bound;
static int g_disp_ctx;
static int g_gpu_ctx;
static int g_frame_ctx;

#define NMEM_MAX 1024
static struct {
    int live;
    uint32_t kind;
    uint64_t size;
    uint64_t addr;
} g_nmem[NMEM_MAX];
static uint32_t g_nmem_n;

static uint32_t nmem_alloc(uint32_t kind, uint64_t size) {
    uint32_t i;
    if (g_nmem_n >= NMEM_MAX) {
        return 0;
    }
    for (i = 0; i < NMEM_MAX; i++) {
        if (g_nmem[i].live) {
            continue;
        }
        memset(&g_nmem[i], 0, sizeof g_nmem[i]);
        g_nmem[i].live = 1;
        g_nmem[i].kind = kind;
        g_nmem[i].size = size;
        g_nmem_n++;
        return i + 1;
    }
    return 0;
}

static int nmem_get(uint32_t id, uint32_t *kind, uint64_t *size, uint64_t *addr) {
    if (!id || id > NMEM_MAX || !g_nmem[id - 1].live) {
        return 0;
    }
    if (kind) {
        *kind = g_nmem[id - 1].kind;
    }
    if (size) {
        *size = g_nmem[id - 1].size;
    }
    if (addr) {
        *addr = g_nmem[id - 1].addr;
    }
    return 1;
}

static void nmem_free(uint32_t id) {
    if (!id || id > NMEM_MAX || !g_nmem[id - 1].live) {
        return;
    }
    memset(&g_nmem[id - 1], 0, sizeof g_nmem[id - 1]);
    if (g_nmem_n) {
        g_nmem_n--;
    }
}

static void nmem_bind(uint32_t id, uint64_t addr) {
    if (id && id <= NMEM_MAX && g_nmem[id - 1].live) {
        g_nmem[id - 1].addr = addr;
    }
}

/* Payload word 2 is the first u32 after the TIPC header. */
static uint32_t w32(const IpcCall *c, int word) { return arg32(c, (size_t)(word - 2) * 4u); }
static uint64_t w64(const IpcCall *c, int word) { return arg64(c, (size_t)(word - 2) * 4u); }
static struct {
    uint32_t event;
    uint32_t id;
    uint32_t val;
    int armed;
} g_slot[64];
static uint8_t *g_sync_rw;
static uint8_t *g_sync_ro;
static uint32_t g_ev_req;
static uint32_t g_ev_done;
static uint32_t g_sync_clock;
static uint64_t g_sync_prev[192];
static atomic_int g_sync_thread;

void gsv_syncpoint_tick(void) {
    __atomic_fetch_add(&g_sync_clock, 1, __ATOMIC_RELAXED);
    ipc_display_vblank();
}

static uint32_t sync_cur(void) { return __atomic_load_n(&g_sync_clock, __ATOMIC_RELAXED); }

static uint64_t sync_extend(uint64_t prev, uint32_t cur) {
    uint64_t base;
    if (prev == ~0ull) {
        return cur;
    }
    base = prev & ~0xffffffffull;
    if (cur < (uint32_t)prev) {
        base += 0x100000000ull;
    }
    return base | cur;
}

static uint32_t slot_event(int s) {
    if (!g_slot[s].event) {
        g_slot[s].event = ipc_event_new(0);
    }
    return g_slot[s].event;
}

static void gsv_poll_one(int s) {
    uint32_t cur;
    if (!g_slot[s].armed || !g_slot[s].event) {
        return;
    }
    cur = sync_cur();
    if ((int32_t)(cur - g_slot[s].val) >= 0) {
        g_slot[s].armed = 0;
        ipc_event_signal(g_slot[s].event);
    }
}

static void gsv_poll_slots(void) {
    int s;
    for (s = 0; s < 64; s++) {
        gsv_poll_one(s);
    }
}

static uint64_t sync_counter(uint32_t id) {
    uint32_t cur = sync_cur();
    if (id >= 192) {
        return cur;
    }
    if (g_sync_prev[id] == ~0ull) {
        return cur;
    }
    return sync_extend(g_sync_prev[id], cur);
}

static void *gsv_sync_thread(void *arg) {
    (void)arg;
    for (;;) {
        struct timespec ts;
        uint8_t *rw = g_sync_rw;
        uint8_t *ro = g_sync_ro;
        uint64_t req, ack, groups;
        int g;
        ts.tv_sec = 0;
        ts.tv_nsec = 1000000L;
        nanosleep(&ts, NULL);
        // The controller loop polls about every 16 ms. Waiting for that loop
        // alone can postpone an event by another complete refresh interval.
        ipc_display_vblank();
        gsv_poll_slots();
        if (!g_sync_bound || !rw || !ro) {
            continue;
        }
        req = __atomic_load_n((uint64_t *)rw, __ATOMIC_ACQUIRE);
        ack = __atomic_load_n((uint64_t *)(ro + 0x640), __ATOMIC_ACQUIRE);
        groups = (req ^ ack) & 7ull;
        for (g = 0; g < 3; g++) {
            uint64_t want, have, slots;
            int b;
            if ((groups & (1ull << g)) == 0) {
                continue;
            }
            want = __atomic_load_n((uint64_t *)(rw + 8 + g * 8), __ATOMIC_ACQUIRE);
            have = __atomic_load_n((uint64_t *)(ro + 0x648 + g * 8), __ATOMIC_ACQUIRE);
            slots = want ^ have;
            for (b = 0; b < 64; b++) {
                int id;
                uint32_t cur;
                uint64_t ext;
                if ((slots & (1ull << b)) == 0) {
                    continue;
                }
                id = g * 64 + b;
                cur = sync_cur();
                ext = sync_extend(g_sync_prev[id], cur);
                g_sync_prev[id] = ext;
                __atomic_store_n((uint64_t *)(ro + 0x40 + id * 8), ext, __ATOMIC_RELAXED);
            }
            __atomic_thread_fence(__ATOMIC_RELEASE);
            __atomic_store_n((uint64_t *)(ro + 0x648 + g * 8), want, __ATOMIC_RELEASE);
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n((uint64_t *)(ro + 0x640), req, __ATOMIC_RELEASE);
        ipc_event_clear(g_ev_req);
        ipc_event_signal(g_ev_done);
    }
    return NULL;
}

static void gsv_sync_start(void) {
    pthread_t th;
    if (atomic_exchange(&g_sync_thread, 1)) {
        return;
    }
    if (pthread_create(&th, NULL, gsv_sync_thread, NULL) != 0) {
        atomic_store(&g_sync_thread, 0);
        host_log_sync("gsv", "syncpoint thread failed to start");
        return;
    }
    pthread_detach(th);
}

static void gsv_two_zeros(IpcCall *c, uint32_t result) {
    c->move_h[0] = 0;
    c->move_h[1] = 0;
    c->nmove = 2;
    c->result = result;
    c->ok = 1;
}

/* The virtual device identifies the GPU ABI expected by this game's shaders.
 * The physical renderer queries its own VkPhysicalDevice separately. */
typedef struct {
    uint32_t architecture, implementation, revision, gpc_count;
    uint64_t l2_bytes, dedicated_bytes;
    uint32_t tpc_per_gpc, bus, page_bytes, compression_page_bytes;
    uint32_t pde_bits, page_sizes, gpc_mask, sm_version, spa_version;
    uint32_t warps, va_bits, reserved;
    uint64_t flags;
    uint32_t engines[6];
    int16_t ioctl_level[9];
    uint8_t reserved82[0xb4 - 0x82];
    uint32_t subcontexts;
    uint8_t reservedb8[0xd0 - 0xb8];
} NvGpuCharacteristics;

_Static_assert(sizeof(NvGpuCharacteristics) == 0xd0 &&
               offsetof(NvGpuCharacteristics, flags) == 0x50 &&
               offsetof(NvGpuCharacteristics, ioctl_level) == 0x70 &&
               offsetof(NvGpuCharacteristics, subcontexts) == 0xb4, "guest GPU descriptor layout");

static const NvGpuCharacteristics nv_gpu_profile = {
    .architecture = 0x170, .implementation = 0xe, .revision = 0xa1, .gpc_count = 1,
    .l2_bytes = 256 * 1024, .tpc_per_gpc = 2, .bus = 0x20,
    .page_bytes = 4096, .compression_page_bytes = 128 * 1024,
    .pde_bits = 27, .page_sizes = 0x11000, .gpc_mask = 1,
    .sm_version = 0x808, .spa_version = 0x808, .warps = 128, .va_bits = 40,
    .flags = 0x55ull | (1ull << 8) | (1ull << 22) | (1ull << 26) | (1ull << 34) | (15ull << 40),
    .engines = {0x902d, 0xb197, 0xb1c0, 0xb06f, 0xa140, 0xb0b5},
    .ioctl_level = {28, 11, -1, 31, 20}, .subcontexts = 64
};

enum { NV_OK = 0, NV_NOT_SUPPORTED = 2, NV_BAD_PARAMETER = 4, NV_NO_MEMORY = 6,
       NV_BAD_ADDRESS = 9, NV_BAD_SIZE = 10, NV_FILE_ERROR = 0x30003 };
#define NV_GPU_CHARACTERISTICS 0xc0e04705u

static pthread_mutex_t nv_file_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned char nv_ctrl_open[128];

static uint32_t nv_open_control(const IpcCall *c, uint32_t *out_fd) {
    static const char name[] = "/dev/nvhost-ctrl-gpu";
    uint64_t addr = c->a_sz ? c->a_addr : c->x_addr;
    uint64_t size = c->a_sz ? c->a_sz : c->x_sz;
    *out_fd = UINT32_MAX;
    if (size != sizeof(name) - 1 && size != sizeof(name)) return NV_FILE_ERROR;
    if (!guest_range_committed(addr, size)) return NV_BAD_ADDRESS;
    if (memcmp(guest_ptr(addr), name, (size_t)size) != 0) return NV_FILE_ERROR;

    pthread_mutex_lock(&nv_file_lock);
    for (uint32_t fd = 1; fd < sizeof(nv_ctrl_open); ++fd) {
        if (!nv_ctrl_open[fd]) {
            nv_ctrl_open[fd] = 1;
            *out_fd = fd;
            break;
        }
    }
    pthread_mutex_unlock(&nv_file_lock);
    return *out_fd == UINT32_MAX ? NV_NO_MEMORY : NV_OK;
}

static int nv_control_fd(uint32_t fd, int close_file) {
    pthread_mutex_lock(&nv_file_lock);
    int valid = fd < sizeof(nv_ctrl_open) && nv_ctrl_open[fd];
    if (valid && close_file) nv_ctrl_open[fd] = 0;
    pthread_mutex_unlock(&nv_file_lock);
    return valid;
}

static uint32_t nv_read_property(const IpcCall *c, const void *value, size_t length) {
    /* Ioctl3 uses two receive buffers. Either one can be encoded as a static
     * pointer (C) or a mapped buffer (B), with an empty descriptor in its place. */
    uint64_t in = c->a_sz ? c->a_addr : c->x_addr, insz = c->a_sz ? c->a_sz : c->x_sz;
    uint64_t out = c->b_sz ? c->b_addr : c->c_addr, outsz = c->b_sz ? c->b_sz : c->c_sz;
    uint64_t extra = c->b2_sz ? c->b2_addr : c->c2_addr, extrasz = c->b2_sz ? c->b2_sz : c->c2_sz;
    uint64_t header[2];
    if (insz < sizeof header || outsz < sizeof header) return NV_BAD_SIZE;
    if (!guest_range_committed(in, sizeof header)) return NV_BAD_ADDRESS;
    memcpy(header, guest_ptr(in), sizeof header);
    size_t n = header[0] < length ? (size_t)header[0] : length;
    if (outsz - sizeof header < n || (c->cmd == 12 && extrasz < n)) return NV_BAD_SIZE;
    if (!guest_range_committed(out, sizeof header + n) ||
        (c->cmd == 12 && n && !guest_range_committed(extra, n))) return NV_BAD_ADDRESS;

    header[0] = length;
    unsigned char *dst = guest_ptr(out);
    memcpy(dst, header, sizeof header);
    memcpy(dst + sizeof header, value, n);
    if (c->cmd == 12 && n) memcpy(guest_ptr(extra), value, n);
    return NV_OK;
}

static int svc_nvdrv(IpcCall *c) {
    if (!named(c, "nvdrv:gsv")) return 0;
    uint32_t result = NV_OK;
    switch (c->cmd) {
    case 0: {
        uint32_t fd;
        result = nv_open_control(c, &fd);
        push_u32(c, fd);
        break;
    }
    case 1:
    case 11:
    case 12: {
        uint32_t fd = arg32(c, 0), request = arg32(c, 4);
        if (c->in_n < 8 || !nv_control_fd(fd, 0)) result = NV_BAD_PARAMETER;
        else if (request == NV_GPU_CHARACTERISTICS && c->cmd != 11) {
            result = nv_read_property(c, &nv_gpu_profile, sizeof nv_gpu_profile);
            if (result == NV_OK) host_log_sync("nvdrv", "GPU characteristics SM %x", nv_gpu_profile.sm_version);
        } else if (request == 0xc0184706u && c->cmd != 11) {
            uint32_t tpc_mask = (1u << nv_gpu_profile.tpc_per_gpc) - 1;
            result = nv_read_property(c, &tpc_mask, sizeof tpc_mask);
        }
        else {
            host_log_sync("nvdrv", "Unsupported virtual GPU request %08x on fd %u", request, fd);
            result = NV_NOT_SUPPORTED;
        }
        break;
    }
    case 2:
        if (c->in_n < 4 || !nv_control_fd(arg32(c, 0), 1)) result = NV_BAD_PARAMETER;
        break;
    case 4:
        if (!nv_control_fd(arg32(c, 0), 0)) result = NV_BAD_PARAMETER;
        else if (!copy_event(c, 0)) return 1;
        break;
    case 5: case 6: case 8: case 9: case 10: case 13:
        break;
    default:
        host_log_sync("nvdrv", "Unsupported service request %u", c->cmd);
        return 1;
    }
    push_u32(c, result);
    c->ok = 1;
    return 1;
}

static int svc_sync(IpcCall *c) {
    uint32_t slot;
    uint32_t id;
    uint64_t counter;
    uint32_t ev;
    if (!named(c, "gsv:ISyncpointSupervisor")) {
        return 0;
    }
    if (c->cmd == 1) {
        push_u32(c, 63);
        host_log_sync("gsv", "ISyncpointSupervisor GetMaximumEventCount -> 63");
        c->ok = 1;
        return 1;
    }
    slot = arg32(c, 0);
    if (c->cmd == 21) {
        if (slot > 63) {
            host_log_sync("gsv", "ISyncpointSupervisor cmd 21 slot %u invalid", slot);
            c->result = KR_BAD_COMBINATION;
            c->ok = 1;
            return 1;
        }
        host_log_sync("gsv", "ISyncpointSupervisor cmd 21 slot %u", slot);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 22) {
        ev = slot_event((int)(slot & 63u));
        if (!ev || c->nmove >= 4) {
            return 1;
        }
        c->move_h[c->nmove++] = ev;
        host_log_sync("gsv", "ISyncpointSupervisor cmd 22 slot %u event %u", slot & 63u, ev);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 201) {
        int s = (int)(slot & 63u);
        ev = slot_event(s);
        if (!ev) {
            return 1;
        }
        ipc_event_clear(ev);
        g_slot[s].id = ~arg32(c, 4);
        g_slot[s].val = arg32(c, 8);
        g_slot[s].armed = 1;
        gsv_poll_one(s);
        host_log_sync("gsv", "ISyncpointSupervisor arm slot %d id %u val %u", s, g_slot[s].id, g_slot[s].val);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 202) {
        int s = (int)(slot & 63u);
        ev = slot_event(s);
        g_slot[s].armed = 0;
        if (ev) {
            ipc_event_signal(ev);
        }
        host_log_sync("gsv", "ISyncpointSupervisor disarm slot %d", s);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 103) {
        id = ~arg32(c, 0);
        counter = sync_counter(id);
        push_u64(c, counter);
        push_u32(c, 0);
        host_log_sync("gsv", "ISyncpointSupervisor counter id %u -> 0x%llx", id, (unsigned long long)counter);
        c->ok = 1;
        return 1;
    }
    host_log_sync("gsv", "UNSUPPORTED ISyncpointSupervisor cmd=%u in=%zu", c->cmd, c->in_n);
    return 1;
}

static struct {
    int as_id[8];
    int as_reg[8];
    uint32_t ev[64];
    int worker;
    int dev_used[256];
    uint64_t dev_name[256];
} g_gpu;
static int g_as_next = 1;
static uint32_t g_wmem[1024];
static uint32_t g_nwmem;
static struct {
    uint32_t as;
    uint64_t gva;
    uint64_t size;
    uint32_t mem;
} g_maps[256];
static uint32_t g_nmaps;
static struct {
    uint64_t gva;
    uint64_t size;
} g_sparse[64];
static uint32_t g_nsparse;

static int as_owned(uint32_t id) {
    int i;
    for (i = 0; i < 8; i++) {
        if (g_gpu.as_id[i] == (int)id && g_gpu.as_reg[i]) {
            return 1;
        }
    }
    return 0;
}

static void ev_sig(uint32_t i) {
    if (i < 64 && g_gpu.ev[i]) {
        ipc_event_signal(g_gpu.ev[i]);
    }
}

static int kind_select(uint8_t req, uint8_t fb, uint8_t *sel) {
    if (req == fb && (req == 0 || req == 1 || req == 3 || req == 6)) {
        *sel = req;
        return 1;
    }
    if ((req == 8 && fb == 6) || (req == 0xB && fb == 1) || (req == 0xC && fb == 3)) {
        *sel = fb;
        return 1;
    }
    return 0;
}

static int gpu_accessible(uint64_t begin, uint64_t end) {
    uint64_t p = begin;
    while (p <= end) {
        uint64_t addr = 0, size = 0, next;
        uint32_t state = 0, perm = 0, attr = 0;
        if (guest_query(p, &addr, &size, &state, &perm, &attr) != 0 || !size || !(attr & 0x20u)) {
            return 0;
        }
        next = addr + size;
        if (next <= p) {
            return 0;
        }
        p = next;
    }
    return 1;
}

static void gpu_out_err(IpcCall *c, uint32_t result, uint32_t id) {
    push_u32(c, id);
    c->result = result;
    c->ok = 1;
}

static int svc_worker(IpcCall *c) {
    uint32_t result = 0;
    if (!named(c, "gsv:IGpuWorker")) {
        return 0;
    }
    if (c->cmd == 101) {
        uint64_t begin = w64(c, 2), end = w64(c, 4);
        uint32_t flags = w32(c, 6) & 0xFFu, dev = w32(c, 7) & 0xFFu, id = 0;
        if (flags) {
            result = KR_NOT_IMPL;
        } else if (!g_gpu.dev_used[dev]) {
            result = KR_NOT_FOUND;
        } else if (end < begin || end == ~0ull) {
            result = KR_BAD_SIZE;
        } else if (((begin | (end - begin + 1)) & 0xFFFu) != 0) {
            result = (begin & 0xFFFu) ? KR_BAD_ADDR : KR_BAD_SIZE;
        } else if (g_nwmem >= 1024) {
            result = KR_NO_RES;
        } else if (!gpu_accessible(begin, end)) {
            result = KR_BAD_MEM;
        } else {
            id = nmem_alloc(0, end - begin + 1);
            result = id ? 0 : KR_NO_RES;
            if (id) {
                g_wmem[g_nwmem++] = id;
            }
        }
        host_log_sync("gsv", "GPU memory 0x%llx-0x%llx id=%u result=0x%x", (unsigned long long)begin,
                      (unsigned long long)end, id, result);
        gpu_out_err(c, result, id);
        return 1;
    }
    if (c->cmd == 102) {
        uint32_t id = w32(c, 2), note = w32(c, 3), i;
        int found = 0;
        for (i = 0; i < g_nwmem; i++) {
            if (g_wmem[i] != id) {
                continue;
            }
            nmem_free(id);
            g_wmem[i] = g_wmem[--g_nwmem];
            found = 1;
            break;
        }
        ev_sig(note);
        host_log_sync("gsv", "GPU memory free id=%u %s", id, found ? "ok" : "missing");
        if (!found) {
            c->result = KR_NOT_FOUND;
        }
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 211) {
        uint32_t as = w32(c, 2), mem = w32(c, 7), dev = w32(c, 15) & 0xFFu, note = w32(c, 17);
        uint64_t begin = w64(c, 3), end = w64(c, 5), off = w64(c, 8);
        uint8_t sel = 0;
        if (!as_owned(as) || !nmem_get(mem, NULL, NULL, NULL) || !g_gpu.dev_used[dev]) {
            result = KR_NOT_FOUND;
        } else if (!kind_select((uint8_t)w32(c, 12), (uint8_t)w32(c, 13), &sel)) {
            result = KR_NOT_IMPL;
        } else if (end < begin || end == ~0ull || g_nmaps >= 256) {
            result = end < begin || end == ~0ull ? KR_BAD_SIZE : KR_NO_RES;
        } else {
            /* No GPU page table yet: record the mapping and report the selected kind. */
            g_maps[g_nmaps].as = as;
            g_maps[g_nmaps].gva = begin;
            g_maps[g_nmaps].size = end - begin + 1;
            g_maps[g_nmaps].mem = mem;
            g_nmaps++;
            result = 0;
        }
        ev_sig(note);
        host_log_sync("gsv", "GPU map 0x%llx-0x%llx mem=%u +0x%llx kind=%u result=0x%x (recorded)",
                      (unsigned long long)begin, (unsigned long long)end, mem, (unsigned long long)off, sel, result);
        gpu_out_err(c, result, sel);
        return 1;
    }
    if (c->cmd == 212) {
        uint64_t begin = w64(c, 3), end = w64(c, 5);
        uint8_t sel = 0;
        uint32_t i;
        result = KR_NOT_FOUND;
        if (kind_select((uint8_t)w32(c, 7), (uint8_t)w32(c, 8), &sel)) {
            for (i = 0; i < g_nmaps; i++) {
                if (g_maps[i].as == w32(c, 2) && begin >= g_maps[i].gva && end < g_maps[i].gva + g_maps[i].size) {
                    result = 0;
                    break;
                }
            }
        }
        ev_sig(w32(c, 10));
        host_log_sync("gsv", "GPU modify kind 0x%llx-0x%llx kind=%u result=0x%x", (unsigned long long)begin,
                      (unsigned long long)end, sel, result);
        gpu_out_err(c, result, sel);
        return 1;
    }
    if (c->cmd == 213) {
        uint64_t begin = w64(c, 3), end = w64(c, 5), n = 0;
        uint32_t i;
        result = KR_NOT_FOUND;
        for (i = 0; i < g_nmaps; i++) {
            if (g_maps[i].as == w32(c, 2) && g_maps[i].gva == begin && end - begin + 1 == g_maps[i].size) {
                n = g_maps[i].size;
                g_maps[i] = g_maps[--g_nmaps];
                result = 0;
                break;
            }
        }
        ev_sig(w32(c, 8));
        host_log_sync("gsv", "GPU unmap 0x%llx size=0x%llx result=0x%x", (unsigned long long)begin,
                      (unsigned long long)n, result);
        push_u64(c, n);
        c->result = result;
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 214) {
        uint64_t begin = w64(c, 3), end = w64(c, 5);
        uint64_t size = end >= begin ? end - begin + 1 : 0;
        result = 0;
        if (!size || (begin & 0xFFFu) || (size & 0xFFFu)) {
            result = KR_BAD_SIZE;
        } else if (g_nsparse < 64) {
            g_sparse[g_nsparse].gva = begin;
            g_sparse[g_nsparse].size = size;
            g_nsparse++;
        }
        ev_sig(w32(c, 11));
        host_log_sync("gsv", "sparse GPU region 0x%llx-0x%llx (%llu MB) recorded unbacked result=0x%x",
                      (unsigned long long)begin, (unsigned long long)end, (unsigned long long)(size >> 20), result);
        c->result = result;
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 215) {
        uint64_t begin = w64(c, 3);
        uint32_t i;
        for (i = 0; i < g_nsparse; i++) {
            if (g_sparse[i].gva != begin) {
                continue;
            }
            g_sparse[i] = g_sparse[--g_nsparse];
            break;
        }
        ev_sig(w32(c, 11));
        host_log_sync("gsv", "sparse GPU region free 0x%llx", (unsigned long long)begin);
        c->ok = 1;
        return 1;
    }
    host_log_sync("gsv", "UNSUPPORTED IGpuWorker cmd=%u in=%zu", c->cmd, c->in_n);
    return 1;
}

static int svc_gpusess(IpcCall *c) {
    if (!named(c, "gsv:IGpuSession")) {
        return 0;
    }
    if (c->cmd == 11) {
        push_u32(c, 0);
        push_u32(c, 63);
        host_log_sync("gsv", "IGpuSession GetNotificationRange 0..63");
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 12) {
        uint32_t i = w32(c, 2);
        if (i >= 64) {
            c->move_h[0] = 0;
            c->nmove = 1;
            c->result = KR_BAD_COMBINATION;
            c->ok = 1;
            return 1;
        }
        if (!g_gpu.ev[i]) {
            g_gpu.ev[i] = ipc_event_new(0);
        }
        if (!g_gpu.ev[i]) {
            return 1;
        }
        c->move_h[0] = g_gpu.ev[i];
        c->nmove = 1;
        host_log_sync("gsv", "IGpuSession notification %u -> event %u", i, g_gpu.ev[i]);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 21) {
        uint32_t i = w32(c, 2);
        if (i >= 64 || !g_gpu.ev[i]) {
            c->result = KR_BAD_STATE;
            c->ok = 1;
            return 1;
        }
        g_gpu.worker = 1;
        ipc_event_signal(g_gpu.ev[i]);
        host_log_sync("gsv", "IGpuSession RequestWorker %u", i);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 22) {
        if (!g_gpu.worker) {
            c->move_h[0] = 0;
            c->nmove = 1;
            c->result = KR_BAD_STATE;
            c->ok = 1;
            return 1;
        }
        if (!child(c, "gsv:IGpuWorker")) {
            return 1;
        }
        host_log_sync("gsv", "IGpuSession AcquireWorker -> move gsv:IGpuWorker");
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 33) {
        int i, made = 0;
        for (i = 0; i < 8; i++) {
            if (g_gpu.as_id[i]) {
                continue;
            }
            g_gpu.as_id[i] = g_as_next++;
            g_gpu.as_reg[i] = 1;
            push_u32(c, (uint32_t)g_gpu.as_id[i]);
            host_log_sync("gsv", "IGpuSession CreateAddressSpace -> %d", g_gpu.as_id[i]);
            made = 1;
            break;
        }
        if (!made) {
            push_u32(c, 0);
            c->result = KR_NO_RES;
        }
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 41) {
        uint64_t name = w64(c, 2), flags = w64(c, 4);
        uint32_t id = 0, i;
        if (flags) {
            c->result = KR_NOT_IMPL;
        } else {
            c->result = KR_NO_RES;
            for (i = 1; i < 256; i++) {
                if (g_gpu.dev_used[i]) {
                    continue;
                }
                g_gpu.dev_used[i] = 1;
                g_gpu.dev_name[i] = name;
                id = i;
                c->result = 0;
                break;
            }
        }
        push_u32(c, id);
        host_log_sync("gsv", "IGpuSession CreateGraphicsDevice name=0x%llx -> %u result=0x%x",
                      (unsigned long long)name, id, c->result);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 42) {
        uint32_t i = w32(c, 2) & 0xFFu;
        if (!g_gpu.dev_used[i]) {
            c->result = KR_NOT_FOUND;
        }
        g_gpu.dev_used[i] = 0;
        host_log_sync("gsv", "IGpuSession DestroyGraphicsDevice %u result=0x%x", i, c->result);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 202 || c->cmd == 203) {
        uint32_t id = w32(c, 2);
        int ok = as_owned(id);
        int k;
        if (!ok) {
            c->result = KR_NOT_FOUND;
        }
        if (c->cmd == 202) {
            push_u64(c, ~0ull);
            push_u64(c, 0);
        } else {
            push_u64(c, ok ? 1 : 0);
            push_u64(c, 0x04000000ull);
            push_u64(c, 0xFFFFFFFFFFull);
            for (k = 0; k < 6; k++) {
                push_u64(c, 0);
            }
        }
        host_log_sync("gsv", "IGpuSession partition cmd=%u id=%u result=0x%x", c->cmd, id, c->result);
        c->ok = 1;
        return 1;
    }
    host_log_sync("gsv", "UNSUPPORTED IGpuSession cmd=%u in=%zu", c->cmd, c->in_n);
    return 1;
}

static int svc_vi2(IpcCall *c) {
    if (!named(c, "gsv:IVi2Session")) return 0;
    switch (c->cmd) {
    case 1:
    case 3:
    case 5:
        push_u32(c, c->cmd == 5 ? 7 : 0);
        break;
    case 11:
    case 31:
    case 32: {
        unsigned slot = c->cmd == 11 ? 0u : c->cmd - 30u;
        uint32_t event = ipc_display_event(c->session, slot);
        if (event && slot) gsv_sync_start();
        c->move_h[c->nmove++] = event;
        if (!event) c->result = MR(1, 103);
        break;
    }
    case 13:
        break;
    case 21: {
        uint32_t notes[32];
        uint64_t addr = c->b_addr ? c->b_addr : c->c_addr;
        uint64_t size = c->b_addr ? c->b_sz : c->c_sz;
        if (size < sizeof(notes) || !guest_range_committed(addr, sizeof(notes))) c->result = KR_BAD_SIZE;
        else if (!ipc_display_take_notes(c->session, notes)) c->result = KR_BAD_HANDLE;
        else memcpy(guest_ptr(addr), notes, sizeof(notes));
        break;
    }
    case 101:
    case 102:
        if (c->in_n < (c->cmd == 101 ? 12u : 8u)) c->result = KR_BAD_SIZE;
        else if (arg64(c, 0) != 0x746c7561666564ULL || (c->cmd == 101 && arg32(c, 8) != 1u)) c->result = MR(1, 120);
        else if (!ipc_display_default_ref(c->session, c->cmd == 101)) c->result = KR_BAD_STATE;
        break;
    case 51:
        if (c->in_n < 4 || arg32(c, 0) >= 8) c->result = MR(1, 116);
        break;
    default:
        host_log_sync("gsv", "Unimplemented display command %u input %zu arg0 0x%llx", c->cmd, c->in_n,
                      (unsigned long long)arg64(c, 0));
        return 1;
    }
    host_log_sync("gsv", "Display command %u -> 0x%x", c->cmd, c->result);
    c->ok = 1;
    return 1;
}

static int svc_gsv(IpcCall *c) {
    char hex[128];
    if (!named(c, "gsv")) {
        return 0;
    }
    if (c->cmd == 4) {
        size_t n = c->in_n < 48 ? c->in_n : 48;
        hex_bytes(c->in, n, hex, sizeof hex);
        host_log_sync("gsv", "TIPC 4 BootWithRemoteMemory bytes=%zu hex=%s", c->in_n, hex[0] ? hex : "-");
        gsv_log_io(c, "TIPC 4 handles");
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 11) {
        host_log_sync("gsv", "TIPC 11 SetCurrentProcessHandle in=%zu", c->in_n);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 101) {
        g_gsv_boot = 1;
        host_log_sync("gsv", "TIPC 101 CreateContext (bootstrap)");
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 1501 || c->cmd == 1502) {
        host_log_sync("gsv", "TIPC %u result-only", c->cmd);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 1402) {
        if (!g_gsv_boot) {
            host_log_sync("gsv", "GetNvidiaDriver before bootstrap");
            c->result = KR_BAD_STATE;
            c->ok = 1;
            return 1;
        }
        if (!child(c, "nvdrv:gsv")) {
            return 1;
        }
        host_log_sync("gsv", "GetNvidiaDriver -> move nvdrv:gsv");
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 201) {
        if (!g_gsv_boot) {
            host_log_sync("gsv", "InitializeSyncpointContext before bootstrap");
            c->result = KR_BAD_STATE;
            c->ok = 1;
            return 1;
        }
        g_sync_ctx = 1;
        gsv_sync_start();
        host_log_sync("gsv", "InitializeSyncpointContext");
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 202) {
        if (!g_sync_ctx) {
            host_log_sync("gsv", "GetSyncpointSession before InitializeSyncpointContext");
            c->result = KR_BAD_STATE;
            c->ok = 1;
            return 1;
        }
        if (!child(c, "gsv:ISyncpointSupervisor")) {
            return 1;
        }
        host_log_sync("gsv", "GetSyncpointSession -> move gsv:ISyncpointSupervisor");
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 301) {
        if (!g_gsv_boot) {
            c->result = KR_BAD_STATE;
            c->ok = 1;
            return 1;
        }
        g_disp_ctx = 1;
        host_log_sync("gsv", "InitializeDisplayContext flag=%d", g_disp_ctx);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 305) {
        if (!g_disp_ctx || !child(c, "gsv:IVi2Session")) {
            c->result = g_disp_ctx ? MR(1, 103) : KR_BAD_STATE;
            c->move_h[c->nmove++] = 0;
        }
        host_log_sync("gsv", "OpenDisplaySession result 0x%x", c->result);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 401) {
        if (!g_gsv_boot) {
            c->result = KR_BAD_STATE;
            c->ok = 1;
            return 1;
        }
        g_gpu_ctx = 1;
        host_log_sync("gsv", "InitializeGpuContext");
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 402) {
        if (!g_gpu_ctx) {
            c->result = KR_BAD_STATE;
            c->ok = 1;
            return 1;
        }
        host_log_sync("gsv", "ActivateGpuContext");
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 1101) {
        if (!g_gsv_boot) {
            c->result = KR_BAD_STATE;
            c->ok = 1;
            return 1;
        }
        g_frame_ctx = 1;
        host_log_sync("gsv", "InitializeFrameContext");
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 1102) {
        if (!g_frame_ctx) {
            c->result = KR_BAD_STATE;
            c->ok = 1;
            return 1;
        }
        host_log_sync("gsv", "ActivateFrameContext");
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 204) {
        uint64_t rw_addr = 0, rw_sz = 0, ro_addr = 0, ro_sz = 0;
        uint8_t *rw;
        uint8_t *ro;
        uint32_t hdr[8] = {1, 0, 191, 0x40, 0, 0x640, 8, 0x648};
        int i;
        if (!g_sync_ctx || g_sync_bound) {
            host_log_sync("gsv", "BindSyncpointMemory invalid state sync=%d bound=%d", g_sync_ctx, g_sync_bound);
            gsv_two_zeros(c, KR_BAD_STATE);
            return 1;
        }
        if (c->nin_copy < 2 || c->in_copy[0] == 0 || c->in_copy[1] == 0 || c->in_copy[0] == c->in_copy[1] ||
            !ipc_tmem_query(c->in_copy[0], &rw_addr, &rw_sz) || !ipc_tmem_query(c->in_copy[1], &ro_addr, &ro_sz)) {
            host_log_sync("gsv", "BindSyncpointMemory bad handles n=%d %u %u", c->nin_copy,
                          c->nin_copy > 0 ? c->in_copy[0] : 0, c->nin_copy > 1 ? c->in_copy[1] : 0);
            gsv_two_zeros(c, KR_BAD_HANDLE);
            return 1;
        }
        if (rw_sz != 0x1000 || ro_sz != 0x2000) {
            host_log_sync("gsv", "BindSyncpointMemory bad size rw=0x%llx ro=0x%llx", (unsigned long long)rw_sz,
                          (unsigned long long)ro_sz);
            gsv_two_zeros(c, KR_BAD_SIZE);
            return 1;
        }
        rw = guest_ptr(rw_addr);
        ro = guest_ptr(ro_addr);
        if (!rw || !ro) {
            gsv_two_zeros(c, KR_BAD_STATE);
            return 1;
        }
        memset(rw, 0, 0x1000);
        memset(ro, 0, 0x2000);
        memcpy(ro, hdr, sizeof hdr);
        for (i = 0; i < 192; i++) {
            uint64_t ones = ~0ull;
            g_sync_prev[i] = ~0ull;
            memcpy(ro + 0x40 + i * 8, &ones, 8);
        }
        g_ev_req = ipc_event_new(0);
        g_ev_done = ipc_event_new(0);
        if (!g_ev_req || !g_ev_done || c->nmove > 2) {
            gsv_two_zeros(c, KR_BAD_STATE);
            return 1;
        }
        c->move_h[0] = g_ev_req;
        c->move_h[1] = g_ev_done;
        c->nmove = 2;
        g_sync_rw = rw;
        g_sync_ro = ro;
        g_sync_bound = 1;
        gsv_sync_start();
        host_log_sync("gsv", "BindSyncpointMemory rw=%u ro=%u events %u %u", c->in_copy[0], c->in_copy[1], g_ev_req,
                      g_ev_done);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 115) {
        if (!g_gsv_boot) {
            c->result = KR_BAD_STATE;
            c->ok = 1;
            return 1;
        }
        push_u64(c, 0);
        host_log_sync("gsv", "ConfigureNativeMemory value=%u -> 0", w32(c, 2));
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 111) {
        uint32_t kind = w32(c, 2);
        uint64_t size = w64(c, 3);
        uint32_t id = 0;
        if (!g_gsv_boot) {
            c->result = KR_BAD_STATE;
        } else if (!size || size > (1ull << 32) || (size & 0xFFFu)) {
            c->result = KR_BAD_SIZE;
        } else {
            id = nmem_alloc(kind, size);
            c->result = id ? 0 : KR_NO_RES;
        }
        push_u32(c, id);
        host_log_sync("gsv", "CreateNativeMemory kind=%u size=0x%llx -> id %u result=0x%x", kind,
                      (unsigned long long)size, id, c->result);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 112) {
        uint32_t id = w32(c, 2);
        if (!nmem_get(id, NULL, NULL, NULL)) {
            c->result = KR_NOT_FOUND;
            host_log_sync("gsv", "DestroyNativeMemory id=%u not found", id);
        } else {
            nmem_free(id);
            host_log_sync("gsv", "DestroyNativeMemory id=%u", id);
        }
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 114) {
        uint32_t id = w32(c, 2);
        uint64_t addr = w64(c, 3), size = w64(c, 5), flags = w64(c, 7), offset = w64(c, 9);
        uint64_t obj_size = 0;
        if (!nmem_get(id, NULL, &obj_size, NULL)) {
            c->result = KR_NOT_FOUND;
        } else if ((flags != 0 && flags != 2) || offset != 0) {
            c->result = KR_NOT_IMPL;
        } else if (!addr || size != obj_size) {
            c->result = KR_BAD_SIZE;
        } else if (addr & 0xFFFu) {
            c->result = KR_BAD_ADDR;
        } else {
            nmem_bind(id, addr);
        }
        host_log_sync("gsv", "BindNativeMemory id=%u addr=0x%llx size=0x%llx flags=%llu off=0x%llx result=0x%x", id,
                      (unsigned long long)addr, (unsigned long long)size, (unsigned long long)flags,
                      (unsigned long long)offset, c->result);
        c->ok = 1;
        return 1;
    }
    if (c->cmd == 497) {
        if (!g_gsv_boot) {
            c->move_h[0] = 0;
            c->nmove = 1;
            c->result = KR_BAD_STATE;
            host_log_sync("gsv", "OpenGpuSession before phase 3");
            c->ok = 1;
            return 1;
        }
        if (!child(c, "gsv:IGpuSession")) {
            return 1;
        }
        host_log_sync("gsv", "OpenGpuSession -> move gsv:IGpuSession");
        c->ok = 1;
        return 1;
    }
    {
        char title[64];
        snprintf(title, sizeof title, "UNSUPPORTED cmd=%u", c->cmd);
        gsv_log_io(c, title);
        return 1;
    }
}

void ipc_svc_call(IpcCall *c) {
    if (!c || !c->svc) {
        return;
    }
    if (named(c, "prepo:u")) {
        /* The offline port consumes gameplay report notifications locally. */
        if (c->cmd >= 10100 && c->cmd <= 10107) c->ok = 1;
        else if (c->cmd == 10400) { push_u64(c, 1); c->ok = 1; }
        else if (c->cmd == 10300) { push_u32(c, 0); c->ok = 1; }
        else if (c->cmd == 10200) c->ok = 1;
        return;
    }
    if (svc_lm(c) || svc_am(c) || svc_time(c) || svc_acc(c) || svc_hid(c) || svc_fs(c) || svc_bsd(c) ||
        svc_err(c) || svc_ro(c) || svc_vi2(c) || svc_gsv(c) || svc_nvdrv(c) || svc_sync(c) || svc_gpusess(c) ||
        svc_worker(c)) {
        return;
    }
}
