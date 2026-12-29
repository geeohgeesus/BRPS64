#ifndef PS5HOST_INTERNAL_H
#define PS5HOST_INTERNAL_H

#include "ps5host.h"

void host_ini_load(const char *path);
int host_ini_write_default(const char *path, int debug, int port);

void host_log_set_fd(int fd);
int host_log_fd(void);
uint32_t host_log_seq(void);
int host_log_read(uint32_t index, char *dst, size_t cap);
void host_log_write_line(const char *line);
void host_log_prime(void);
void host_log_thread_start(void);

void host_crash_install(void);

int host_debug_start(int port);
int host_debug_port(void);

// The dispatch loop needs both the current worker and an exact fault PC.
// Keep the two in a single emulated TLS object on PS5.
void host_bind_guest_worker(void *worker);
void *host_guest_worker(void);
void *host_record_guest_pc(uint64_t pc);

void host_paths_init(void);
const char *host_ini_path(void);

int host_region_contains(uint64_t addr, uint32_t len);
int host_region_count(void);
int host_region_at(int index, uint64_t *base, uint64_t *size, char *name, size_t name_cap);

int host_thread_count(void);
int host_thread_at(int slot, uint64_t *pc, char *name, size_t name_cap);

void host_klog(const char *line);

#endif
