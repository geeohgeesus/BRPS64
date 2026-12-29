/* Reusable PS5 host for a Switch 2 static recomp. No game-specific names. */
#ifndef PS5HOST_H
#define PS5HOST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef SAR_DATA_DEFAULT
#define SAR_DATA_DEFAULT "/data/BRPS64"
#endif
#ifndef SAR_INI_NAME
#define SAR_INI_NAME "sar.ini"
#endif
#ifndef SAR_MARKER
#define SAR_MARKER "sar_data_root.txt"
#endif
#ifndef SAR_TITLE_NAME
#define SAR_TITLE_NAME "Barrel Roll"
#endif

/* Starts paths, the log, the crash handler and (if the ini asks) the debug port.
 * Returns after the log file is open. Does not touch the display. */
void host_boot(int argc, char **argv);

uint32_t ps5_pad_buttons(void);
void ps5_pad_sticks(uint8_t *lx, uint8_t *ly, uint8_t *rx, uint8_t *ry, uint8_t *l2, uint8_t *r2);
int ps5_pad_second(uint32_t *buttons, uint8_t *lx, uint8_t *ly, uint8_t *rx, uint8_t *ry,
                   uint8_t *l2, uint8_t *r2);
void ps5_pad_gravity(int player, float xyz[3]);

void host_log(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* Same as host_log, then writes that one line to the log file before returning. */
void host_log_sync(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

void host_set_guest_pc(uint64_t pc);
uint64_t host_guest_pc(void);

void host_frame_tick(void);
uint64_t host_frame_count(void);
int host_fps_milli(void);

/* slot is 0..15. name is copied. */
void host_thread_set(int slot, uint64_t guest_pc, const char *name);

/* Debug reads succeed only for ranges registered here, and only after a
 * protection check. size is capped by the debug command (4096). */
void host_register_region(uint64_t base, uint64_t size, const char *name);

const char *host_data_root(void);
const char *host_build_root(void);
const char *host_refresh_build_root(void);
int host_ini_int(const char *key, int fallback);

/* 0 on success. The debug service calls this only on its own thread.
 * A fault during the copy returns -1 and does not kill the process. */
int host_copy_memory(uint64_t addr, void *dst, uint32_t len);

/* memcpy wrapped in sigsetjmp. 0 on success, -1 if the copy faulted. */
int host_guarded_memcpy(void *dst, const void *src, uint32_t len);
/* 0 on success, -1 if the load or the call raised SIGSEGV or SIGBUS. */
int host_guarded_load(const void *src, unsigned char *byte);
int host_guarded_call(void (*fn)(void));
/* Set by the guest loader. The crash handler uses it to name a RIP inside guest.elf. */
extern void (*host_rip_describe)(uint64_t rip, char *out, size_t cap);
/* Guest virtual address: which module segment or free gap it falls in. */
extern void (*host_fault_describe)(uint64_t addr, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
