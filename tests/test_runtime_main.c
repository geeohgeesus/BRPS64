#define _GNU_SOURCE
#include "ps5host.h"
#include "runtime.h"
#include "ipc_svc.h"
#include "game_language.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

uint32_t ipc_sess_open(const char *name);
uint32_t ipc_send_sync_request(CPUState *ctx, uint32_t handle, uint64_t buf, uint64_t size);
int ipc_sess_get(uint32_t handle, char *name, size_t name_n, int *domain, uint32_t *group, uint16_t *ptr);
void svc_dispatch(CPUState *ctx, uint32_t imm, uint64_t pc);
int test_thread_waits(uint64_t base);

extern uint64_t rt_window_dispatches(void);
static void dispatch_a(CPUState *ctx) {ctx->x[0]=1;}
static void dispatch_b(CPUState *ctx) {ctx->x[0]=2;}

static int test_dispatch_index(void) {
    enum {n = 32768};
    const uint64_t start = UINT64_C(0x9100000000);
    uint64_t *addresses = malloc(n*sizeof(*addresses));
    RecompFn *entries = malloc(n*sizeof(*entries));
    if (!addresses || !entries) return 0;
    for (unsigned i=0; i<n; ++i) {
        addresses[i] = start + (((i*3701u) & (n-1)) * UINT64_C(0x408));
        entries[i] = i%3 ? dispatch_a : dispatch_b;
    }
    rt_register_functions(addresses,entries,n);
    for (unsigned pass=0; pass<2; ++pass) {
        if (pass) rt_dispatch_finalize();
        for (unsigned i=0; i<n; ++i) {
            if (rt_lookup(addresses[i])!=entries[i] || rt_lookup(addresses[i]+4)!=NULL) return 0;
        }
    }
    rt_trace_thread(1, 1);
    for (unsigned i = 0; i < n; ++i) {
        if (rt_lookup(addresses[i])!=entries[i] || rt_lookup(addresses[i])!=entries[i] ||
            rt_lookup(addresses[i]+4)) return 0;
    }
    CPUState cpu = {0};
    rt_window_dispatches();
    for (unsigned j=0; j<8192; ++j) {
        unsigned k = (j*6781u) % n;
        if (j % 2) rt_call(&cpu, addresses[k]);
        else rt_tailcall(&cpu, addresses[k]);
        if (cpu.x[0] != (k%3 ? 1u : 2u) || cpu.pc != addresses[k] || host_guest_pc() != addresses[k])
            return 0;
    }
    if (rt_window_dispatches() != 8192) return 0;
    host_set_guest_pc(addresses[1]);
    host_set_guest_pc(addresses[2]);
    if (host_guest_pc() != addresses[2]) return 0;
    if (rt_lookup(addresses[1])!=dispatch_a) return 0;
    rt_trace_thread(62, 2);
    if (rt_lookup(addresses[1])!=dispatch_a) return 0;
    // Re-registering must invalidate the old index and keep the last entry.
    RecompFn replacement = dispatch_b;
    rt_register_functions(addresses+1,&replacement,1);
    if (rt_lookup(addresses[1])!=dispatch_b) return 0;
    rt_dispatch_finalize();
    rt_dispatch_finalize();
    int ok=rt_lookup(addresses[1])==dispatch_b && rt_lookup(addresses[2])==dispatch_a &&
           !rt_lookup(UINT64_MAX) && !rt_lookup(addresses[n-1]+1);
    rt_trace_thread(1, 1);
    if (rt_lookup(addresses[1])!=dispatch_b) return 0;
    rt_trace_thread(64, 0);
    free(entries); free(addresses);
    return ok;
}

static int write_file(const char *path, const char *text) {
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        return -1;
    }
    fputs(text, fp);
    fclose(fp);
    return 0;
}

static uint32_t vi_event(uint32_t session, uint32_t cmd) {
    IpcCall c = {.svc = "gsv:IVi2Session", .session = session, .cmd = cmd};
    ipc_svc_call(&c);
    return c.ok && !c.result && c.nmove == 1 ? c.move_h[0] : 0;
}

static int test_event_ready(uint32_t handle, uint64_t addr) {
    CPUState c = {0};
    memcpy(guest_ptr(addr), &handle, sizeof(handle));
    c.x[1] = addr; c.x[2] = 1;
    svc_dispatch(&c, 0x18, 0);
    return c.x[0] == 0 && c.x[1] == 0;
}

static void close_test_handle(uint32_t handle) {
    CPUState c = {0};
    c.x[0] = handle;
    svc_dispatch(&c, 0x16, 0);
}

void **sar_capture_created_event(void **);
void sar_event_signal(void *);
void sar_event_release(void *);

static int test_audio_event(uint64_t addr) {
    CPUState c = {0};
    void *ref = NULL;
    void **previous = sar_capture_created_event(&ref);
    svc_dispatch(&c, 0x45, 0);
    sar_capture_created_event(previous);
    if (c.x[0] || !ref) return 1;
    uint32_t write_handle = (uint32_t)c.x[1], read_handle = (uint32_t)c.x[2];
    if (test_event_ready(read_handle, addr)) return 2;
    sar_event_signal(ref);
    if (!test_event_ready(read_handle, addr)) return 3;
    close_test_handle(write_handle);
    close_test_handle(read_handle);
    svc_dispatch(&c, 0x45, 0);
    if (c.x[0]) return 4;
    sar_event_signal(ref);
    if (test_event_ready((uint32_t)c.x[2], addr)) return 5;
    close_test_handle((uint32_t)c.x[1]);
    close_test_handle((uint32_t)c.x[2]);
    sar_event_release(ref);
    return 0;
}

static int test_display_session(uint64_t scratch) {
    uint32_t a = ipc_sess_open("gsv:IVi2Session"), b = ipc_sess_open("gsv:IVi2Session");
    uint32_t n1 = vi_event(a, 11), n2 = vi_event(a, 11), other = vi_event(b, 11);
    uint32_t vsync = vi_event(a, 32);
    if (!a || !b || !n1 || !n2 || n1 == n2 || !other || !vsync) return 1;
    close_test_handle(n1);
    uint8_t request[12] = {'d','e','f','a','u','l','t',0,1,0,0,0};
    for (int i = 0; i < 4; ++i) {
        IpcCall c = {.svc = "gsv:IVi2Session", .session = a, .cmd = i < 2 ? 101u : 102u,
                     .in = request, .in_n = sizeof(request)};
        ipc_svc_call(&c);
        if (!c.ok || c.result || test_event_ready(n2, scratch) != (i == 3)) return 2;
    }
    if (test_event_ready(other,scratch)) return 3;
    IpcCall notes = {.svc = "gsv:IVi2Session", .session = a, .cmd = 21, .b_addr = scratch + 16,
                     .b_sz = 32 * sizeof(uint32_t)};
    ipc_svc_call(&notes);
    uint32_t first = 0;
    memcpy(&first, guest_ptr(scratch+16), sizeof(first));
    if (!notes.ok || notes.result || first != 2 || test_event_ready(n2,scratch)) return 4;
    gsv_syncpoint_tick();
    if (!test_event_ready(vsync,scratch)) return 5;
    close_test_handle(vsync); close_test_handle(other); close_test_handle(n2);
    close_test_handle(a); close_test_handle(b);
    return 0;
}

static uint32_t nv_test_word(const IpcCall *c, size_t off) {
    uint32_t v = UINT32_MAX;
    if (c->ok && !c->result && off + sizeof v <= c->raw_n) memcpy(&v, c->raw + off, sizeof v);
    return v;
}

static int test_gpu_properties(uint64_t scratch) {
    const char device[] = "/dev/nvhost-ctrl-gpu";
    uint8_t *bytes = guest_ptr(scratch);
    memcpy(bytes, device, sizeof device - 1);
    IpcCall open = {.svc = "nvdrv:gsv", .cmd = 0, .a_addr = scratch, .a_sz = sizeof device - 1};
    ipc_svc_call(&open);
    uint32_t fd = nv_test_word(&open, 0);
    if (fd == UINT32_MAX || nv_test_word(&open, 4) != 0) return 1;

    uint32_t args[2] = {fd, 0xc0e04705};
    uint64_t header[] = {208, 0x1122334455667788};
    memcpy(bytes + 0x30, header, sizeof header);
    IpcCall call = {.svc = "nvdrv:gsv", .cmd = 12, .in = (uint8_t *)args, .in_n = sizeof args,
                    .x_addr = scratch + 0x30, .x_sz = 224, .c_addr = scratch + 0x140, .c_sz = 224,
                    .c2_addr = scratch + 0x240, .c2_sz = 208};
    memset(bytes + 0x13f, 0x5a, 0x200);
    ipc_svc_call(&call);
    if (nv_test_word(&call, 0) || memcmp(bytes + 0x140, header, sizeof header) ||
        memcmp(bytes + 0x150, bytes + 0x240, 208)) return 2;
    uint32_t arch, sm;
    memcpy(&arch, bytes + 0x240, 4);
    memcpy(&sm, bytes + 0x240 + 0x3c, 4);
    if (arch != 0x170 || sm != 0x808 || bytes[0x13f] != 0x5a || bytes[0x220] != 0x5a ||
        bytes[0x23f] != 0x5a || bytes[0x310] != 0x5a) return 3;
    memset(bytes + 0x140, 0x66, 224);
    call.raw_n = 0; call.c2_sz = 207;
    ipc_svc_call(&call);
    if (nv_test_word(&call, 0) != 10 || bytes[0x140] != 0x66 || bytes[0x21f] != 0x66) return 4;
    call.raw_n = 0; call.c2_sz = 208; call.c2_addr = 1;
    ipc_svc_call(&call);
    if (nv_test_word(&call, 0) != 9 || bytes[0x140] != 0x66) return 5;
    call.raw_n = 0; call.cmd = 1; call.a_addr = call.x_addr; call.a_sz = 16;
    call.b_addr = call.c_addr; call.b_sz = 16;
    header[0] = 0; memcpy(bytes + 0x30, header, sizeof header);
    ipc_svc_call(&call);
    memcpy(header, bytes + 0x140, sizeof header);
    if (nv_test_word(&call, 0) || header[0] != 208 || bytes[0x150] != 0x66) return 6;
    call.raw_n = 0; call.cmd = 12; call.b_sz = 24; call.b2_addr = scratch + 0x240; call.b2_sz = 4;
    args[1] = 0xc0184706; header[0] = 4; memcpy(bytes + 0x30, header, sizeof header);
    ipc_svc_call(&call);
    uint32_t mask = 0; memcpy(&mask, bytes + 0x240, sizeof mask);
    if (nv_test_word(&call, 0) || mask != 3 || memcmp(bytes + 0x150, &mask, sizeof mask)) return 7;
    call.raw_n = 0; call.cmd = 2; ipc_svc_call(&call);
    if (nv_test_word(&call, 0)) return 8;
    call.raw_n = 0; ipc_svc_call(&call);
    if (nv_test_word(&call, 0) != 4) return 9;
    call.raw_n = 0; call.cmd = 12; ipc_svc_call(&call);
    return nv_test_word(&call, 0) == 4 ? 0 : 10;
}

int test_game_services(uint64_t scratch);

static int physical_backing_regression(void) {
    const uint64_t page = 65536, base = guest_alias_base() + 0x180000;
    const uint64_t before = guest_committed();
    if (guest_commit_physical(base, 3 * page)) return 1;
    unsigned char *p = guest_ptr(base);
    p[0] = 17; p[page] = 33; p[2 * page] = 45;
    /* Only the fully covered middle page is free. Adjacent live bytes stay resident. */
    if (guest_discard_physical(base + 4096, 3 * page - 8192) != page ||
        guest_range_committed(base + page, 1) || p[0] != 17 || p[2 * page] != 45) return 2;
    if (guest_discard_physical(base + page, page) != 0 || guest_commit_physical(base + page, page) ||
        p[page] != 0 || guest_committed() != before + 3 * page) return 3;
    if (guest_discard_physical(base, 3 * page) != 3 * page || guest_committed() != before) return 4;
    /* A busy graphics queue retains the release until idle. A remap in the
     * middle must survive retries for its neighbours and duplicate unmaps. */
    if (guest_commit_physical(base, 3 * page)) return 6;
    guest_mark_physical_release(base, 3 * page);
    guest_mark_physical_release(base, 3 * page);
    if (guest_commit_physical(base + page, page)) return 7;
    p[page] = 93;
    uint64_t cursor = 0, addr = 0, length = 0;
    if (!guest_next_physical_release(&cursor, &addr, &length) || addr != base || length != page) return 8;
    if (!guest_next_physical_release(&cursor, &addr, &length) || addr != base + 2 * page || length != page) return 9;
    svc_retry_physical_releases();
    svc_retry_physical_releases();
    if (guest_has_pending_releases() || !guest_range_committed(base + page, page) ||
        guest_range_committed(base, page) || guest_range_committed(base + 2 * page, page) || p[page] != 93) return 10;
    if (guest_discard_physical(base + page, page) != page) return 11;
    /* A sub-page physical mapping cannot discard backing shared with another mapping. */
    if (guest_commit_physical(base, page) || guest_commit(base + 4096, 4096) ||
        guest_discard_physical(base, page) || !guest_range_committed(base, page)) return 5;
    return 0;
}

static int test_languages(const char *root) {
    static const char codes[BR_LANG_COUNT][8] = {
        "ja", "ja", "en-US", "en-GB", "fr", "fr-CA", "de", "it", "es",
        "es-419", "nl", "pt", "pt-BR", "ru", "ko", "zh-Hans", "zh-Hant"
    };
    for (unsigned i = 0; i < BR_LANG_COUNT; ++i) {
        if (!br_language_select(root, i, 1) || !br_language_load(root, 0) ||
            br_language_choice() != i) return 1;
        IpcCall msg = {.svc = "am:IApplicationFunctions", .cmd = 21};
        ipc_svc_call(&msg);
        if (!msg.ok || msg.result || msg.raw_n != 8 || memcmp(msg.raw, codes[i], 8)) return 2;
    }
    return 0;
}

extern int brps64_current_menu(const char *rows, uint64_t archive_size);

static int test_menu_update(const char *file) {
    // A text-only change updates the overlay without triggering a game relink.
    uint8_t header[24] = "BRROWS1";
    header[8] = 64;
    header[16] = 1;
    for (unsigned revision = 1; revision <= 3; ++revision) {
        header[20] = (uint8_t)revision;
        FILE *fp = fopen(file, "wb");
        if (!fp) return 0;
        size_t n = fwrite(header, 1, sizeof header, fp);
        if (fclose(fp) || n != sizeof header) return 0;
        if (brps64_current_menu(file, 0) != (revision >= 2) ||
            brps64_current_menu(file, 64) != (revision == 3) ||
            brps64_current_menu(file, 65)) return 0;
    }
    return remove(file) == 0;
}

int main(void) {
    char tmpl[] = "/tmp/sar-rt-XXXXXX";
    char *root = mkdtemp(tmpl);
    char game[256], rom[256], path[256];
    uint8_t hdr[0x50];
    uint64_t file_off = 0, file_data = 0, data_off = 0, data_size = 0;
    char name[32];
    char got[16];
    uint32_t name_len;
    if (!root) {
        return 1;
    }
    snprintf(path, sizeof path, "%s/overlay-check", root);
    if (!test_menu_update(path)) return 1;
    snprintf(game, sizeof game, "%s/game", root);
    snprintf(rom, sizeof rom, "%s/romfs", game);
    mkdir(game, 0777);
    mkdir(rom, 0777);
    snprintf(path, sizeof path, "%s/note.txt", rom);
    if (write_file(path, "hello-rom") != 0) {
        return 2;
    }
    for (unsigned i = 0; i < 4; ++i) {
        snprintf(path, sizeof path, "%s/resource-%u", rom, i);
        if (i==3) {
            FILE *asset=fopen(path,"wb");
            if (!asset) return 2;
            for (unsigned k=0;k<300013;k++) if (fputc((k*31u+k/4093u)&255,asset)==EOF) return 2;
            if (fclose(asset)) return 2;
        } else if (write_file(path, "asset") != 0) return 2;
    }
    snprintf(path, sizeof path, "%s/.nrr", rom);
    mkdir(path, 0777);
    snprintf(path, sizeof path, "%s/.nrr/viper.nrr", rom);
    if (write_file(path, "VIPER-NRR") != 0) {
        return 2;
    }
    snprintf(path, sizeof path, "%s/../exefs", rom);
    mkdir(path, 0777);
    snprintf(path, sizeof path, "%s/../exefs/should-not-appear", rom);
    if (write_file(path, "exe") != 0) {
        return 2;
    }
    snprintf(path, sizeof path, "%s/veclipse_build.cvar", rom);
    if (write_file(path, "{}") != 0) return 58;
    snprintf(path, sizeof path, "%s/romfs_override", game);
    mkdir(path, 0777);
    snprintf(path, sizeof path, "%s/romfs_override/veclipse_build.cvar", game);
    if (write_file(path, "{\"test\":true}") != 0) return 58;
    setenv("SAR_PS5_DATA", root, 1);
    setenv("SAR_FORCE_RELOCATE", "1", 1);
    setenv("SAR_COMMIT_BUDGET", "1048576", 1);
    host_boot(0, NULL);
    if (test_languages(root)) return 91;
    if (runtime_boot() != 0 || !runtime_selftest_ok()) {
        fprintf(stderr, "selftest failed\n");
        return 3;
    }
    if (guest_memory_fixed() || guest_memory_delta() == 0) {
        fprintf(stderr, "relocation did not apply\n");
        return 4;
    }
    if (fs_read_path("romfs/note.txt", got, 0, 9) != 9 || memcmp(got, "hello-rom", 9) != 0) {
        fprintf(stderr, "path read failed\n");
        return 5;
    }
    if (fs_romfs_read(0, hdr, sizeof hdr) != (int)sizeof hdr || memcmp(hdr, "\x50\0\0\0\0\0\0\0", 8) != 0) {
        fprintf(stderr, "romfs header read failed\n");
        return 6;
    }
    {
        uint64_t dir_hash_off = 0, dir_hash_size = 0;
        uint32_t nb, bucket = 0xFFFFFFFFu, root_hash = 123456789u;
        int is_dir = 0;
        memcpy(&dir_hash_off, hdr + 8, 8);
        memcpy(&dir_hash_size, hdr + 16, 8);
        nb = (uint32_t)(dir_hash_size / 4u);
        if (!nb || fs_romfs_read(dir_hash_off + (uint64_t)(root_hash & (nb - 1u)) * 4u, &bucket, 4) != 4 ||
            bucket != 0) {
            fprintf(stderr, "romfs root not in directory hash bucket=%u\n", bucket);
            return 7;
        }
        if (fs_romfs_find("", &is_dir, &data_off, &data_size) != 0 || !is_dir) {
            fprintf(stderr, "romfs root lookup failed\n");
            return 8;
        }
        if (fs_file_count() != 7) {
            fprintf(stderr, "romfs index omitted a game resource\n");
            return 1;
        }
        if (fs_romfs_find("veclipse_build.cvar", &is_dir, &file_data, &data_size) != 0 ||
            is_dir || data_size != 13 || fs_romfs_read(file_data, got, 13) != 13 ||
            memcmp(got, "{\"test\":true}", 13) != 0) return 58;
        if (fs_romfs_find("note.txt", &is_dir, &file_data, &data_size) != 0 || is_dir || data_size != 9 ||
            fs_romfs_read(file_data, got, 9) != 9 || memcmp(got, "hello-rom", 9) != 0) {
            fprintf(stderr, "romfs note.txt mismatch size=%llu\n", (unsigned long long)data_size);
            return 9;
        }
        if (fs_romfs_find(".nrr", &is_dir, &data_off, &data_size) != 0 || !is_dir ||
            fs_romfs_find(".nrr/viper.nrr", &is_dir, &file_data, &data_size) != 0 || is_dir || data_size != 9 ||
            fs_romfs_read(file_data, got, 9) != 9 || memcmp(got, "VIPER-NRR", 9) != 0) {
            fprintf(stderr, "romfs .nrr/viper.nrr missing\n");
            return 10;
        }
        if (fs_romfs_find("should-not-appear", &is_dir, &data_off, &data_size) == 0 ||
            fs_romfs_find("exefs/should-not-appear", &is_dir, &data_off, &data_size) == 0) {
            fprintf(stderr, "exefs was indexed into romfs\n");
            return 11;
        }
        (void)file_off;
        (void)name_len;
        (void)name;
    }
    if (guest_commit(0x7200000000ull + 0x10000ull, 4096) != 0) {
        return 12;
    }
    {
        IpcCall call;
        uint8_t in[16];
        uint64_t page = 0x7200000000ull + 0x10000ull;
        uint64_t off = 0, sz = 0x50;
        uint8_t *outp;
        uint8_t raw[48];
        CPUState ctx;
        uint32_t sess, w0, w1, w2, w3, ncopy, nmove;
        char sname[48];
        void *msg;
        memset(&call, 0, sizeof call);
        memcpy(in, &off, 8);
        memcpy(in + 8, &sz, 8);
        call.svc = "fs:IStorage";
        call.cmd = 0;
        call.in = in;
        call.in_n = sizeof in;
        call.b_addr = page;
        call.b_sz = 0x50;
        ipc_svc_call(&call);
        outp = guest_ptr(page);
        if (!call.ok || call.result || !outp || memcmp(outp, hdr, 0x50) != 0) {
            fprintf(stderr, "IStorage header read result=0x%x ok=%d\n", call.result, call.ok);
            return 14;
        }
        // Unaligned read across a 256 KiB boundary. Clamp the request to
        // the descriptor and check both guard bytes and every payload byte.
        const uint64_t buffer=page+0x300000;
        uint64_t data_offset=0, length=0;
        int is_directory=1;
        if (fs_romfs_find("resource-3",&is_directory,&data_offset,&length) || is_directory ||
            length!=300013 || guest_commit(buffer,327680)) return 94;
        uint8_t *large=guest_ptr(buffer);
        memset(large,0xc5,327680);
        off=data_offset+3;
        sz=length;
        memcpy(in,&off,8);
        memcpy(in+8,&sz,8);
        call.b_addr=buffer+1;
        call.b_sz=length-3;
        call.ok=0;
        ipc_svc_call(&call);
        if (!call.ok || call.result || large[0]!=0xc5 || large[1+length-3]!=0xc5) return 95;
        for (unsigned k=3;k<length;k++) if (large[1+k-3]!=((k*31u+k/4093u)&255)) return 96;
        call.b_addr=buffer+327680-16;
        call.ok=0;
        ipc_svc_call(&call);
        if (!call.ok || call.result!=(2u | (3005u << 9)) || large[327679]!=0xc5) return 97;
        off = fs_romfs_size();
        sz = 16;
        memcpy(in, &off, 8);
        memcpy(in + 8, &sz, 8);
        memset(&call, 0, sizeof call);
        call.svc = "fs:IStorage";
        call.cmd = 0;
        call.in = in;
        call.in_n = sizeof in;
        call.b_addr = page;
        call.b_sz = 16;
        ipc_svc_call(&call);
        if (!call.ok || call.result != (2u | (3005u << 9))) {
            fprintf(stderr, "IStorage OOB result=0x%x ok=%d\n", call.result, call.ok);
            return 15;
        }
        memcpy(guest_ptr(page + 0x800), "missing-file", 13);
        memset(&call, 0, sizeof call);
        call.svc = "fs:sdcard";
        call.cmd = 8;
        call.x_addr = page + 0x800;
        call.x_sz = 13;
        ipc_svc_call(&call);
        if (!call.ok || call.result != 0x202u) {
            fprintf(stderr, "OpenFile missing result=0x%x\n", call.result);
            return 16;
        }
        memset(&call, 0, sizeof call);
        call.svc = "fs:sdcard";
        call.cmd = 7;
        call.x_addr = page + 0x800;
        call.x_sz = 13;
        ipc_svc_call(&call);
        if (!call.ok || call.result != 0x202u) {
            fprintf(stderr, "GetEntryType missing result=0x%x\n", call.result);
            return 17;
        }
        memset(&call, 0, sizeof call);
        call.svc = "am:ISelfController";
        call.cmd = 2000;
        ipc_svc_call(&call);
        if (!call.ok || call.ncopy != 1 || call.copy_h[0] == 0 || call.nchild != 0) {
            fprintf(stderr, "gsv copy handle missing ncopy=%d h=%u children=%d\n", call.ncopy,
                    call.ncopy ? call.copy_h[0] : 0, call.nchild);
            return 18;
        }
        memset(raw, 0x5a, sizeof raw);
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 4;
        call.in = raw;
        call.in_n = sizeof raw;
        ipc_svc_call(&call);
        if (!call.ok || call.result || call.raw_n) {
            fprintf(stderr, "gsv cmd 4 ok=%d result=0x%x out=%zu\n", call.ok, call.result, call.raw_n);
            return 19;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 11;
        ipc_svc_call(&call);
        if (!call.ok || call.raw_n) {
            return 20;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 1402;
        ipc_svc_call(&call);
        if (!call.ok || call.result != (1u | (125u << 9)) || call.nchild) {
            fprintf(stderr, "gsv 1402 before bootstrap result=0x%x\n", call.result);
            return 29;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 101;
        ipc_svc_call(&call);
        if (!call.ok || call.raw_n) {
            return 21;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 1501;
        ipc_svc_call(&call);
        if (!call.ok || call.raw_n) {
            fprintf(stderr, "gsv 1501 ok=%d out=%zu\n", call.ok, call.raw_n);
            return 22;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 1502;
        ipc_svc_call(&call);
        if (!call.ok || call.raw_n) {
            return 27;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 1402;
        ipc_svc_call(&call);
        if (!call.ok || call.result || call.raw_n || call.nchild != 1 || strcmp(call.child[0], "nvdrv:gsv") != 0) {
            fprintf(stderr, "gsv 1402 child=%d name=%s\n", call.nchild, call.nchild ? call.child[0] : "");
            return 28;
        }
        memset(&call, 0, sizeof call);
        call.svc = "nvdrv:gsv";
        call.cmd = 13;
        ipc_svc_call(&call);
        if (!call.ok || call.raw_n != 4) {
            fprintf(stderr, "nvdrv 13 raw=%zu\n", call.raw_n);
            return 30;
        }
        memset(&call, 0, sizeof call);
        call.svc = "nvdrv:gsv";
        call.cmd = 0;
        ipc_svc_call(&call);
        if (!call.ok || call.raw_n != 8) {
            return 31;
        }
        memset(&call, 0, sizeof call);
        call.svc = "nvdrv:gsv";
        call.cmd = 99;
        ipc_svc_call(&call);
        if (call.ok) {
            fprintf(stderr, "nvdrv 99 should stay unsupported\n");
            return 32;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 202;
        ipc_svc_call(&call);
        if (!call.ok || call.result != (1u | (125u << 9))) {
            fprintf(stderr, "gsv 202 before sync result=0x%x\n", call.result);
            return 41;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 402;
        ipc_svc_call(&call);
        if (!call.ok || call.result != (1u | (125u << 9))) {
            return 42;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 201;
        ipc_svc_call(&call);
        if (!call.ok || call.raw_n || call.result) {
            return 33;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 202;
        ipc_svc_call(&call);
        if (!call.ok || call.nchild != 1 || strcmp(call.child[0], "gsv:ISyncpointSupervisor") != 0) {
            fprintf(stderr, "gsv 202 child missing\n");
            return 43;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv:ISyncpointSupervisor";
        call.cmd = 1;
        ipc_svc_call(&call);
        if (!call.ok || call.raw_n != 4 || call.raw[0] != 63) {
            fprintf(stderr, "sync max count raw0=%u n=%zu\n", call.raw_n ? call.raw[0] : 0, call.raw_n);
            return 44;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv:ISyncpointSupervisor";
        call.cmd = 21;
        {
            static const uint32_t big = 100;
            call.in = (const uint8_t *)&big;
            call.in_n = 4;
        }
        ipc_svc_call(&call);
        if (!call.ok || call.result != (1u | (126u << 9))) {
            fprintf(stderr, "sync slot 100 result=0x%x\n", call.result);
            return 45;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 301;
        ipc_svc_call(&call);
        if (!call.ok || call.result) {
            return 46;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 401;
        ipc_svc_call(&call);
        if (!call.ok || call.result) {
            return 47;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 402;
        ipc_svc_call(&call);
        if (!call.ok || call.result) {
            return 48;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 1101;
        ipc_svc_call(&call);
        if (!call.ok || call.result) {
            return 49;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 1102;
        ipc_svc_call(&call);
        if (!call.ok || call.result) {
            return 50;
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 305;
        ipc_svc_call(&call);
        if (!call.ok || call.result || call.nchild != 1 || strcmp(call.child[0], "gsv:IVi2Session")) {
            fprintf(stderr, "open display session failed\n");
            return 51;
        }
        {
            uint8_t body[40];
            uint32_t id = 0;
            uint64_t sz = 0x1000;
            memset(body, 0, sizeof body);
            memset(&call, 0, sizeof call);
            call.svc = "gsv";
            call.cmd = 115;
            call.in = body;
            call.in_n = 4;
            ipc_svc_call(&call);
            if (!call.ok || call.result || call.raw_n != 8) {
                fprintf(stderr, "gsv 115 ok=%d result=0x%x n=%zu\n", call.ok, call.result, call.raw_n);
                return 53;
            }
            memset(&call, 0, sizeof call);
            call.svc = "gsv";
            call.cmd = 111;
            call.in = body;
            call.in_n = 12;
            ipc_svc_call(&call);
            if (!call.ok || call.result != (1u | (101u << 9)) || call.raw_n < 4) {
                fprintf(stderr, "gsv 111 empty size result=0x%x\n", call.result);
                return 54;
            }
            memcpy(body + 4, &sz, 8);
            memset(&call, 0, sizeof call);
            call.svc = "gsv";
            call.cmd = 111;
            call.in = body;
            call.in_n = 12;
            ipc_svc_call(&call);
            memcpy(&id, call.raw, 4);
            if (!call.ok || call.result || !id) {
                fprintf(stderr, "gsv 111 id=%u result=0x%x\n", id, call.result);
                return 55;
            }
            memset(body, 0, sizeof body);
            memcpy(body, &id, 4);
            sz = 0x720010000ull;
            memcpy(body + 4, &sz, 8);
            sz = 0x1000;
            memcpy(body + 12, &sz, 8);
            memset(&call, 0, sizeof call);
            call.svc = "gsv";
            call.cmd = 114;
            call.in = body;
            call.in_n = 32;
            ipc_svc_call(&call);
            if (!call.ok || call.result) {
                fprintf(stderr, "gsv 114 result=0x%x\n", call.result);
                return 56;
            }
            memset(&call, 0, sizeof call);
            call.svc = "gsv";
            call.cmd = 497;
            ipc_svc_call(&call);
            if (!call.ok || call.nchild != 1 || strcmp(call.child[0], "gsv:IGpuSession") != 0) {
                fprintf(stderr, "gsv 497 missing session\n");
                return 57;
            }
            memset(&call, 0, sizeof call);
            call.svc = "gsv:IGpuSession";
            call.cmd = 11;
            ipc_svc_call(&call);
            if (!call.ok || call.raw_n != 8 || call.raw[4] != 63) {
                fprintf(stderr, "gpu range n=%zu b4=%u\n", call.raw_n, call.raw_n > 4 ? call.raw[4] : 0);
                return 58;
            }
        }
        memset(&call, 0, sizeof call);
        call.svc = "gsv";
        call.cmd = 204;
        ipc_svc_call(&call);
        if (!call.ok || call.result != (1u | (114u << 9)) || call.nmove != 2) {
            fprintf(stderr, "gsv 204 missing handles result=0x%x nmove=%d\n", call.result, call.nmove);
            return 34;
        }
        {
            CPUState sc;
            uint64_t rw = 0x7200004000ull;
            uint64_t ro = 0x7200008000ull;
            uint32_t hrw, hro, words[8];
            uint64_t ones = 0;
            if (guest_commit(rw, 0x1000) != 0 || guest_commit(ro, 0x2000) != 0) {
                fprintf(stderr, "syncpoint memory commit failed\n");
                return 35;
            }
            memset(&sc, 0, sizeof sc);
            sc.x[1] = rw;
            sc.x[2] = 0x1000;
            sc.x[3] = 3;
            svc_dispatch(&sc, 0x15, 0);
            hrw = (uint32_t)sc.x[1];
            if (sc.x[0] != 0) {
                return 36;
            }
            memset(&sc, 0, sizeof sc);
            sc.x[1] = ro;
            sc.x[2] = 0x2000;
            sc.x[3] = 1;
            svc_dispatch(&sc, 0x15, 0);
            hro = (uint32_t)sc.x[1];
            if (sc.x[0] != 0) {
                return 37;
            }
            memset(&call, 0, sizeof call);
            call.svc = "gsv";
            call.cmd = 204;
            call.in_copy[0] = hrw;
            call.in_copy[1] = hro;
            call.nin_copy = 2;
            ipc_svc_call(&call);
            if (!call.ok || call.result || call.nmove != 2 || call.move_h[0] == 0 || call.move_h[1] == 0) {
                fprintf(stderr, "gsv 204 bind result=0x%x nmove=%d\n", call.result, call.nmove);
                return 38;
            }
            memcpy(words, guest_ptr(ro), sizeof words);
            memcpy(&ones, guest_ptr(ro + 0x40), 8);
            if (words[0] != 1 || words[2] != 191 || words[3] != 0x40 || words[5] != 0x640 || words[7] != 0x648 ||
                ones != ~0ull) {
                fprintf(stderr, "syncpoint header %u %u %u\n", words[0], words[2], words[3]);
                return 39;
            }
        }
        sess = ipc_sess_open("am:ISelfController");
        msg = guest_ptr(page + 0x200);
        if (!sess || !msg) {
            return 23;
        }
        memset(msg, 0, 0x80);
        ((uint32_t *)msg)[0] = 4;
        ((uint32_t *)msg)[1] = 6;
        ((uint32_t *)msg)[4] = 0x49434653u;
        ((uint32_t *)msg)[6] = 2000;
        memset(&ctx, 0, sizeof ctx);
        if (ipc_send_sync_request(&ctx, sess, page + 0x200, 0x100) != 0) {
            fprintf(stderr, "gsv ipc send failed\n");
            return 24;
        }
        w0 = ((uint32_t *)msg)[0];
        w1 = ((uint32_t *)msg)[1];
        w2 = ((uint32_t *)msg)[2];
        w3 = ((uint32_t *)msg)[3];
        ncopy = (w2 >> 1) & 0xFu;
        nmove = (w2 >> 5) & 0xFu;
        if (w0 != 0 || (w1 & 0x80000000u) == 0 || ncopy != 1 || nmove != 0 || w3 == 0) {
            fprintf(stderr, "gsv reply w0=%08x w1=%08x w2=%08x w3=%08x\n", w0, w1, w2, w3);
            return 25;
        }
        if (!ipc_sess_get(w3, sname, sizeof sname, NULL, NULL, NULL) || strcmp(sname, "gsv") != 0) {
            fprintf(stderr, "gsv session name '%s'\n", sname);
            return 26;
        }
        (void)hdr;
    }
    if (guest_commit(0x7200000000ull + 0x20000ull, 1ull << 20) == 0) {
        fprintf(stderr, "budget was not enforced\n");
        return 13;
    }
    {
        int wait_test = test_thread_waits(0x7200010100ull);
        if (wait_test) {
            fprintf(stderr, "condition variable regression %d\n", wait_test);
            return 52;
        }
    }
    {
        int display_test = test_display_session(0x7200010300ull);
        if (display_test) {
            fprintf(stderr, "display session regression %d\n", display_test);
            return 53;
        }
    }
    {
        int audio_test = test_audio_event(0x7200010600ull);
        if (audio_test) { fprintf(stderr, "Audio event lifetime regression %d\n", audio_test); return 56; }
    }
    {
        int gpu_test = test_gpu_properties(0x7200010600ull);
        if (gpu_test) { fprintf(stderr, "GPU properties regression %d\n", gpu_test); return 54; }
    }
    {
        CPUState info = {0};
        info.x[1] = 2; svc_dispatch(&info, 0x29, 0);
        uint64_t base = info.x[1];
        info.x[1] = 3; svc_dispatch(&info, 0x29, 0);
        uint64_t extent = info.x[1];
        uint64_t before = guest_committed();
        uint64_t expected_ram = guest_commit_budget() < (8ull << 30) ? guest_commit_budget() : (8ull << 30);
        info.x[1] = 6; svc_dispatch(&info, 0x29, 0);
        if (info.x[1] != expected_ram) return 56;
        info.x[1] = 21; svc_dispatch(&info, 0x29, 0);
        if (info.x[1] != expected_ram) return 57;
        if (base != 0x7500000000ull || extent != (16ull << 30) ||
            !guest_ptr(base) || !guest_ptr(base + extent - 1) ||
            guest_range_committed(base + extent - 0x1000, 0x1000) ||
            guest_commit(base + extent - 0x1000, 0x1000) ||
            guest_committed() != before + 0x10000 || guest_committed() > guest_commit_budget()) {
            fprintf(stderr, "graphics address reservation and physical accounting failed\n");
            return 55;
        }
        const uint64_t page = 0x10000;
        const uint64_t start = base + extent - 3 * page;
        before = guest_committed();
        if (guest_commit(start, page) || guest_range_committed(start, 3 * page) ||
            guest_commit(start + page, page) || !guest_range_committed(start + 4, 3 * page - 4) ||
            guest_commit(start, 3 * page) || guest_committed() != before + 2 * page ||
            guest_range_committed(UINT64_MAX - 8, 64) || guest_commit(UINT64_MAX - 8, 64) == 0) {
            fprintf(stderr, "texture pool coverage or overlapping-page accounting failed\n");
            return 61;
        }
    }
    {
        int game_test = test_game_services(0x7200010600ull);
        if (game_test) { fprintf(stderr, "Game service regression %d\n", game_test); return 60; }
    }
    {
        const uint64_t pad_addr = 0x7200000000ull;
        IpcCall req = {0};
        req.svc = "hid:IAppletResource";
        ipc_svc_call(&req);
        if (!req.ok || req.ncopy != 1) return 59;
        CPUState pad = {0};
        uint32_t handle = req.copy_h[0];
        pad.x[0] = handle; pad.x[1] = pad_addr; pad.x[2] = hid_shared_size(); pad.x[3] = 1;
        svc_dispatch(&pad, 0x13, 0);
        if (pad.x[0]) return 59;
        uint8_t *base = guest_ptr(pad_addr);
        uint8_t *ring = base + 0x9a00 + 0x28;
        uint64_t sample, next, buttons;
        int32_t y;
        memcpy(&sample, ring, sizeof sample);
        if (!sample || base[0x9a00] != 1 || base[0x3e204] != 1) return 59;
        pad.x[0] = handle; svc_dispatch(&pad, 0x16, 0);
        hid_set_ps5(0x4000u, 128, 0, 128, 128, 0, 0);
        memcpy(&next, ring + 16, sizeof next);
        if (next >= 17) return 59;
        memcpy(&buttons, ring + 32 + 0x30*next + 16, sizeof buttons);
        memcpy(&y, ring + 32 + 0x30*next + 28, sizeof y);
        if (buttons != 1 || y != 32767) return 59;
        hid_set_ps5(0, 128, 128, 128, 128, 0, 0);
        memcpy(&next, ring + 16, sizeof next);
        memcpy(&buttons, ring + 32 + 0x30*next + 16, sizeof buttons);
        if (buttons) return 59;
        pad.x[1] = pad_addr; pad.x[2] = hid_shared_size(); svc_dispatch(&pad, 0x14, 0);
        memcpy(&sample, ring, sizeof sample);
        hid_set_ps5(0x4000u, 128, 128, 128, 128, 0, 0);
        if (memcmp(ring, &sample, sizeof sample)) return 59;
    }
    int physical = physical_backing_regression();
    if (physical) { fprintf(stderr, "Physical backing regression %d\n", physical); return 65; }
    if (!test_dispatch_index()) return 66;
    printf("SELFTEST ok delta=0x%llx heap=%llu\n", (unsigned long long)guest_memory_delta(),
           (unsigned long long)guest_heap_size());
    return 0;
}
