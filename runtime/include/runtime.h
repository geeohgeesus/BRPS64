/* Runtime ABI for recompiled Switch 2 code. CPUState matches SpaceAnimalsRecomp cpu.h. */
#ifndef SAR_RUNTIME_H
#define SAR_RUNTIME_H

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdalign.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* The generated C++ uses vmovaps on this state. A byte array is only 1-byte
 * aligned, so the vector file is a real union with an explicit 16-byte alignment.
 * CPUState stays 864 bytes; alignment 16 does not add padding. */
typedef union V128 {
    uint8_t u8[16];
    uint16_t u16[8];
    uint32_t u32[4];
    uint64_t u64[2];
    float f32[4];
    double f64[2];
} __attribute__((aligned(16))) V128;

typedef struct CPUState {
    uint64_t x[31];
    uint64_t sp;
    uint64_t pc;
    uint32_t nf, zf, cf, vf;
    uint32_t fpcr, fpsr;
    uint64_t tpidr_el0, tpidrro_el0;
    uint64_t excl_addr, excl_val0, excl_val1;
    uint32_t excl_size, excl_valid;
    uint64_t user;
    uint64_t pad;
    V128 v[32];
} __attribute__((aligned(16))) CPUState;

_Static_assert(alignof(CPUState) == 16 && alignof(V128) == 16 && sizeof(CPUState) == 864 &&
                   offsetof(CPUState, v) == 352,
               "CPUState ABI");

/* Logs and aborts when a context the guest will use with vmovaps is misaligned. */
void cpu_state_require(const CPUState *ctx);
void rt_trace_thread(unsigned slot, uint64_t id);
void rt_report_flight_workers(void);
void rt_request_flight_sample(void);
void svc_report_address_waits(void);
/* Horizon TLS page for this thread. tpidrro_el0 is the 0x200-byte IPC region;
 * tpidr_el0 and the pointer at tpidrro+0x1f8 are the static TLS block. */
int guest_tls_attach(CPUState *ctx, uint64_t thread_id);

typedef void (*RecompFn)(CPUState *ctx);

void rt_register_functions(const uint64_t *addrs, const RecompFn *fns, size_t n);
size_t rt_registered_count(void);
void rt_dispatch_finalize(void);
RecompFn rt_lookup(uint64_t addr);
void rt_call(CPUState *ctx, uint64_t target);
void rt_tailcall(CPUState *ctx, uint64_t target);
void rt_tailjump(CPUState *ctx);
void rt_svc(CPUState *ctx, uint32_t imm, uint64_t pc);
void rt_trap(CPUState *ctx, uint64_t pc, uint32_t word);
void rt_undefined(CPUState *ctx, uint64_t pc, uint32_t word);
void rt_unimpl(CPUState *ctx, uint64_t pc, uint32_t word);
uint64_t rt_mrs(CPUState *ctx, uint32_t enc, uint64_t pc);
void rt_msr(CPUState *ctx, uint32_t enc, uint64_t val, uint64_t pc);
void rt_set_fpcr(CPUState *ctx, uint32_t v);
uint64_t rt_cntvct(void);
uint64_t rt_cntfrq(void);

/* GetInfo 14/15. Base stays 0x7010000000. The region is 2 GiB virtual.
 * Only the first 1 MiB is the committed main-thread stack. MapAliasStack
 * probes the rest and must see Free until svcMapMemory. */
#define GUEST_STACK_REGION_BASE 0x7010000000ull
#define GUEST_STACK_REGION_SIZE 0x80000000ull
#define GUEST_THREAD_STACK_SIZE 0x100000ull
/* GetInfo 20. Past the TLS block, not inside the stack region. */
#define GUEST_USER_EXC_CTX 0x7003000000ull

/* Guest window. Natural base is 0x7000000000. Delta is 0 when that reservation
 * succeeded. Heaps are sized from the PS5 direct-memory budget (~12 GB). */
extern uint64_t guest_host_delta;
int guest_memory_init(void);
uint64_t guest_memory_delta(void);
int guest_memory_fixed(void);
uint64_t guest_memory_span(void);
uint64_t guest_alias_base(void);
uint64_t guest_alias_size(void);
uint64_t guest_commit_budget(void);
uint64_t guest_committed(void);
uint64_t guest_heap_size(void);
void *guest_ptr(uint64_t guest);
int guest_range_committed(uint64_t guest, uint64_t size);
int guest_commit(uint64_t guest, uint64_t size);
int guest_commit_physical(uint64_t guest, uint64_t size);
uint64_t guest_discard_physical(uint64_t guest, uint64_t size);
void guest_mark_physical_release(uint64_t address, uint64_t size);
int guest_has_pending_releases(void);
int guest_next_physical_release(uint64_t *cursor, uint64_t *address, uint64_t *length);
void svc_retry_physical_releases(void);
int guest_query(uint64_t guest, uint64_t *addr, uint64_t *size, uint32_t *state, uint32_t *perm,
                uint32_t *attr);
/* Name the committed slice QueryMemory will report. The slice must already exist. */
void guest_label_region(uint64_t addr, uint64_t size, const char *tag);
void guest_format_addr(uint64_t addr, char *out, size_t cap);
/* Split the committed region that contains [addr, addr+size) and update the middle. */
int guest_set_region(uint64_t addr, uint64_t size, int set_state, uint32_t state, int set_perm,
                     uint32_t perm, int set_attr, uint32_t attr);
/* Handle passed to nn::init::Start for the thread that calls this. */
uint32_t svc_create_main_thread(void);

int fs_set_root(const char *game_dir);
int fs_index(void);
int fs_read_path(const char *rel, void *dst, uint64_t off, uint32_t n);
uint64_t fs_romfs_size(void);
int fs_romfs_read(uint64_t off, void *dst, uint32_t n);
/* 0 when path is in the romfs image. An empty path is the root directory.
 * For a file, data_off is the absolute image offset of the first byte. */
int fs_romfs_find(const char *path, int *is_dir, uint64_t *data_off, uint64_t *size);
uint32_t fs_file_count(void);

/* Mesh and task SPIR-V are submitted when the device has VK_EXT_mesh_shader or
 * VK_NV_mesh_shader. Otherwise they are skipped and logged. */
void shader_set_mesh_native(int enabled);
int shader_mesh_native(void);
int shader_entry_model(const uint32_t *words, size_t nwords, uint32_t *model);
int shader_model_skipped(uint32_t model);
const char *shader_model_name(uint32_t model);
int shader_classify(const void *bytes, size_t n, char *why, size_t why_cap);

uint64_t hid_from_ps5(uint32_t buttons, uint8_t l2, uint8_t r2);
void hid_set_ps5(uint32_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry, uint8_t l2, uint8_t r2);
uint64_t hid_switch_buttons(void);
int hid_map_shared(void *memory, size_t size);
void hid_unmap_shared(void *memory);
void *hid_shared(void);
uint32_t hid_shared_size(void);

/* Map /data/sar-ps5/guest.elf (the lifted code) and bind it to this process.
 * 0 if there is no blob, or the blob was mapped and its constructors ran.
 * -1 if a blob was present and could not be mapped. The shell keeps running. */
int guest_blob_load(void);
void *guest_blob_resolve_import(const char *name);
/* After selftest. No-op unless guest.elf was mapped. Runs on its own thread. */
void guest_start(void);
typedef void *(*BlobResolveFn)(const char *name, int weak, void *user);
int blob_elf_map(int fd, BlobResolveFn resolve, void *user, void **base_out);
void *blob_symbol(void *base, const char *name);
int nso_reloc_selftest(void);

void runtime_set_program_id(uint64_t id);
int runtime_boot(void);
void runtime_frame(void);
/* Stand-in syncpoint clock. The present path calls this once per frame. */
void gsv_syncpoint_tick(void);
int runtime_selftest_ok(void);

#ifdef __cplusplus
}
#endif

#endif
