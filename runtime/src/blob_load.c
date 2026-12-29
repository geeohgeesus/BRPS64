#define _GNU_SOURCE
#include "runtime.h"
#include "hid_coop.h"
#include "boot_progress.h"
#include "ps5host.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern size_t malloc_usable_size(void *);

#ifdef PS5_TARGET
#include <ps5platform/kernel.h>
#else
#include <sys/mman.h>
#endif

#define ET_DYN 3
#define PT_LOAD 1
#define PT_DYNAMIC 2
#define SHT_RELA 4
#define SHT_DYNSYM 11
#define SHN_UNDEF 0
#define STB_WEAK 2
#define DT_NULL 0
#define DT_PLTRELSZ 2
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_STRSZ 10
#define DT_SYMENT 11
#define DT_INIT 12
#define DT_FINI 13
#define DT_JMPREL 23
#define DT_INIT_ARRAY 25
#define DT_FINI_ARRAY 26
#define DT_INIT_ARRAYSZ 27
#define DT_FINI_ARRAYSZ 28
#define DT_RELRSZ 35
#define DT_RELR 36
#define R_AARCH64_ABS64 257
#define R_AARCH64_GLOB_DAT 1025
#define R_AARCH64_JUMP_SLOT 1026
#define R_AARCH64_RELATIVE 1027
#define R_AARCH64_TLSDESC 1031
/* Static TLS image for TLSDESC (tpidr_el0). Per-thread Horizon pages start
 * after it: 0x200 bytes of IPC buffer, and the user TLS pointer at +0x1f8. */
#define TLS_STATIC_BASE 0x7002000000ull
#define TLS_BYTES (4ull << 20)
#define TLS_TLR_BASE (TLS_STATIC_BASE + (2ull << 20))
#define TLS_TLR_STRIDE 0x1000ull
#define TLS_TLR_SLOTS 64u
#define TLS_RESOLVER 0x7F10000000ull
#define NSO_IMPORT_BASE 0x7F00000000ull
#define NSO_IMPORT_STRIDE 0x10ull
#define R_X86_64_64 1
#define R_X86_64_PC32 2
#define R_X86_64_GLOB_DAT 6
#define R_X86_64_JUMP_SLOT 7
#define R_X86_64_RELATIVE 8
#define R_X86_64_32 10

typedef struct {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} Elf64Ehdr;

typedef struct {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} Elf64Phdr;

typedef struct {
    uint32_t name, type;
    uint64_t flags, addr, offset, size;
    uint32_t link, info;
    uint64_t addralign, entsize;
} Elf64Shdr;

typedef struct {
    int64_t tag;
    uint64_t val;
} Elf64Dyn;

typedef struct {
    uint64_t offset, info, addend;
} Elf64Rela;

typedef struct {
    uint32_t name;
    unsigned char info, other;
    uint16_t shndx;
    uint64_t value, size;
} Elf64Sym;

/* g_exec is where the CPU runs the blob. g_write is where relocations are stored.
 * They differ when the console will not map one range read/write/execute: Bananza
 * maps direct memory read/write only, and executable bytes use a second view. */
static uint8_t *g_exec;
static uint8_t *g_write;
static const Elf64Phdr *g_phdr;
static uint16_t g_phnum;
static uint16_t g_phentsize;
static const Elf64Sym *g_syms;
static const char *g_str;
static size_t g_str_n;
static size_t g_sym_n;
static uint64_t g_lo;
static uint64_t g_hi;
static uint64_t g_aligned;
static int g_blob_ok;
#define GUEST_LOAD_MAX 16
static struct {
    uint64_t vaddr, offset, filesz, memsz;
    uint32_t flags;
} g_loads[GUEST_LOAD_MAX];
static int g_load_n;
static uint64_t g_file_bytes;

static int pread_full(int fd, void *dst, size_t n, uint64_t off) {
    unsigned char *p = dst;
    while (n) {
        ssize_t got = pread(fd, p, n, (off_t)off);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (got == 0) {
            return -1;
        }
        p += got;
        n -= (size_t)got;
        off += (uint64_t)got;
    }
    return 0;
}

static uint8_t *base_for(uint64_t vaddr) {
    uint16_t i;
    if (!g_exec || g_exec == g_write || !g_phdr) {
        return g_exec ? g_exec : g_write;
    }
    for (i = 0; i < g_phnum; i++) {
        const Elf64Phdr *one = (const Elf64Phdr *)((const uint8_t *)g_phdr + (size_t)i * g_phentsize);
        if (one->type != PT_LOAD) {
            continue;
        }
        if (vaddr >= one->vaddr && vaddr < one->vaddr + one->memsz) {
            return (one->flags & 1u) ? g_exec : g_write;
        }
    }
    return g_exec;
}

static void *symbol_addr(const Elf64Sym *sym, const char *str, BlobResolveFn resolve, void *user,
                         int *unresolved) {
    const char *name;
    int weak;
    void *addr;
    if (sym->shndx != SHN_UNDEF) {
        return base_for(sym->value) + sym->value;
    }
    name = str + sym->name;
    weak = (sym->info >> 4) == STB_WEAK;
    addr = resolve ? resolve(name, weak, user) : NULL;
    if (!addr && !weak) {
        if (*unresolved < 16) {
            host_log_sync("guest", "unresolved %s", name);
        }
        *unresolved += 1;
    }
    return addr;
}

static int apply_rela(const Elf64Rela *rela, size_t count, const Elf64Sym *syms, size_t nsyms,
                      const char *str, BlobResolveFn resolve, void *user, int *unresolved) {
    size_t i;
    for (i = 0; i < count; i++) {
        uint32_t type = (uint32_t)rela[i].info;
        uint32_t sym_i = (uint32_t)(rela[i].info >> 32);
        uint8_t *loc = g_write + rela[i].offset;
        uint64_t place = (uint64_t)(uintptr_t)(base_for(rela[i].offset) + rela[i].offset);
        void *sym = NULL;
        uint64_t value;
        if (type == R_X86_64_RELATIVE) {
            *(uint64_t *)loc = (uint64_t)(uintptr_t)(base_for(rela[i].addend) + rela[i].addend);
            continue;
        }
        if (sym_i >= nsyms) {
            host_log_sync("guest", "reloc symbol index %u out of range", sym_i);
            return -1;
        }
        sym = symbol_addr(&syms[sym_i], str, resolve, user, unresolved);
        value = (uint64_t)(uintptr_t)sym + rela[i].addend;
        if (type == R_X86_64_64 || type == R_X86_64_GLOB_DAT || type == R_X86_64_JUMP_SLOT) {
            *(uint64_t *)loc = value;
        } else if (type == R_X86_64_PC32) {
            *(uint32_t *)loc = (uint32_t)(value - place);
        } else if (type == 24) {
            *(uint64_t *)loc = value - place;
        } else if (type == R_X86_64_32) {
            *(uint32_t *)loc = (uint32_t)value;
        } else {
            host_log_sync("guest", "reloc type %u not handled", type);
            return -1;
        }
    }
    return 0;
}

static int ptr_in_image(uintptr_t p) {
    uintptr_t lo = (uintptr_t)g_exec + (uintptr_t)g_lo;
    uintptr_t hi = (uintptr_t)g_exec + (uintptr_t)g_hi;
    uintptr_t wlo = (uintptr_t)g_write + (uintptr_t)g_lo;
    uintptr_t whi = (uintptr_t)g_write + (uintptr_t)g_hi;
    return (p >= lo && p < hi) || (p >= wlo && p < whi);
}

static size_t call_fn_list(void **fns, size_t n, const char *tag) {
    size_t i;
    size_t called = 0;
    host_log_sync("guest", "init %s entries=%zu first=%p", tag, n, n ? fns[0] : NULL);
    for (i = 0; i < n; i++) {
        uintptr_t raw = (uintptr_t)fns[i];
        void (*fn)(void);
        if (!raw) {
            continue;
        }
        if (raw >= g_lo && raw < g_hi) {
            fn = (void (*)(void))(base_for(raw) + raw);
        } else {
            fn = (void (*)(void))raw;
        }
        if (!ptr_in_image((uintptr_t)fn)) {
            if (i < 4) {
                host_log_sync("guest", "init %s[%zu]=%p outside image", tag, i, (void *)fn);
            }
            continue;
        }
        if (i < 6 || i + 1 == n) {
            host_log_sync("guest", "init %s[%zu] call %p", tag, i, (void *)fn);
        }
        fn();
        called++;
    }
    host_log_sync("guest", "init %s called=%zu registered=%zu", tag, called, rt_registered_count());
    return called;
}

static void call_inits(uint64_t init, uint64_t array, uint64_t array_size) {
    host_log_sync("guest", "init dynamic DT_INIT=0x%llx array=0x%llx size=%llu",
                  (unsigned long long)init, (unsigned long long)array, (unsigned long long)array_size);
    if (init) {
        void (*fn)(void) = (void (*)(void))(base_for(init) + init);
        host_log_sync("guest", "init DT_INIT call %p", (void *)fn);
        if (ptr_in_image((uintptr_t)fn)) {
            fn();
        }
    }
    if (array && array_size >= sizeof(void *) && array >= g_lo && array < g_hi) {
        call_fn_list((void **)(g_write + array), (size_t)(array_size / sizeof(void *)), "DT_INIT_ARRAY");
    }
}

#ifdef PS5_TARGET
static int64_t g_phys;
static size_t g_map_bytes;
static void *g_rx_raw;
static void *g_rw_raw;
static int g_jit_exec_fd = -1;
static int g_jit_write_fd = -1;
static int g_need_mprotect;

static int32_t refuse_direct_for_app(int64_t a, int64_t b, size_t c, size_t d, int e, int64_t *f) {
    (void)a;
    (void)b;
    (void)c;
    (void)d;
    (void)e;
    (void)f;
    host_log("guest", "AllocateDirectMemoryForApp refused");
    return (int32_t)0x80020001;
}

static void set_bases(void *rx, void *rw, uint64_t aligned) {
    g_rx_raw = rx;
    g_rw_raw = rw;
    g_aligned = aligned;
    g_exec = (uint8_t *)((uintptr_t)rx - (uintptr_t)aligned);
    g_write = (uint8_t *)((uintptr_t)rw - (uintptr_t)aligned);
}

static void ps5_release(void) {
    if (g_rw_raw && g_map_bytes) {
        sceKernelMunmap(g_rw_raw, g_map_bytes);
    }
    if (g_rx_raw && g_rx_raw != g_rw_raw && g_map_bytes) {
        sceKernelMunmap(g_rx_raw, g_map_bytes);
    }
    g_rx_raw = NULL;
    g_rw_raw = NULL;
    if (g_phys && g_map_bytes) {
        sceKernelReleaseDirectMemory(g_phys, g_map_bytes);
    }
    g_phys = 0;
    if (g_jit_exec_fd >= 0) {
        close(g_jit_exec_fd);
        g_jit_exec_fd = -1;
    }
    if (g_jit_write_fd >= 0) {
        close(g_jit_write_fd);
        g_jit_write_fd = -1;
    }
    g_exec = NULL;
    g_write = NULL;
    g_need_mprotect = 0;
}

static int32_t map_direct(int64_t phys, size_t bytes, int prot, void **out, const char *tag) {
    void *mapped = NULL;
    int32_t rc = sceKernelMapDirectMemory(&mapped, bytes, prot, 0, phys, 65536);
    host_log_sync("guest", "MapDirectMemory %s prot=0x%x rc=0x%08x va=%p", tag, prot, (unsigned)rc,
                  mapped);
    if (rc != 0 && mapped) {
        sceKernelMunmap(mapped, bytes);
        mapped = NULL;
    }
    *out = rc == 0 ? mapped : NULL;
    return rc;
}

static int ps5_acquire_jit(size_t bytes, uint64_t aligned) {
    int exec_fd = -1;
    int write_fd = -1;
    void *rx = NULL;
    void *rw = NULL;
    int prot_rw = PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE;
    int prot_rx = PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_EXEC;
    int prot_rwx = prot_rw | PS5_KERNEL_PROT_CPU_EXEC;
    int32_t rc = sceKernelJitCreateSharedMemory("sar-guest", bytes, prot_rwx, &exec_fd);
    host_log_sync("guest", "JitCreateSharedMemory rwx rc=0x%08x", (unsigned)rc);
    if (rc != 0) {
        rc = sceKernelJitCreateSharedMemory("sar-guest", bytes, prot_rx, &exec_fd);
        host_log_sync("guest", "JitCreateSharedMemory rx rc=0x%08x", (unsigned)rc);
    }
    if (rc != 0) {
        return -1;
    }
    rc = sceKernelJitCreateAliasOfSharedMemory(exec_fd, prot_rw, &write_fd);
    host_log_sync("guest", "JitCreateAlias rw rc=0x%08x", (unsigned)rc);
    if (rc != 0) {
        close(exec_fd);
        return -1;
    }
    rc = sceKernelJitMapSharedMemory(exec_fd, prot_rx, &rx);
    host_log_sync("guest", "JitMapSharedMemory rx rc=0x%08x va=%p", (unsigned)rc, rx);
    if (rc != 0) {
        rc = sceKernelJitMapSharedMemory(exec_fd, prot_rwx, &rx);
        host_log_sync("guest", "JitMapSharedMemory rwx rc=0x%08x va=%p", (unsigned)rc, rx);
    }
    if (rc != 0 || !rx) {
        close(exec_fd);
        close(write_fd);
        return -1;
    }
    rc = sceKernelJitMapSharedMemory(write_fd, prot_rw, &rw);
    host_log_sync("guest", "JitMapSharedMemory rw rc=0x%08x va=%p", (unsigned)rc, rw);
    if (rc != 0 || !rw) {
        sceKernelMunmap(rx, bytes);
        close(exec_fd);
        close(write_fd);
        return -1;
    }
    g_jit_exec_fd = exec_fd;
    g_jit_write_fd = write_fd;
    g_map_bytes = bytes;
    g_need_mprotect = 0;
    set_bases(rx, rw, aligned);
    host_log_sync("guest", "map method=jit-alias");
    return 0;
}

/* Direct memory is what Bananza uses for guest data, read/write only. One
 * mapping cannot be read/write/execute on this firmware (EINVAL 0x80020016).
 * A second view of the same pages is execute-only, then mprotect, then JIT. */
static int ps5_acquire(size_t bytes, uint64_t aligned) {
    int64_t phys = 0;
    void *rwx = NULL;
    void *rw = NULL;
    void *rx = NULL;
    int prot_rw = PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE;
    int prot_rx = PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_EXEC;
    int prot_rwx = prot_rw | PS5_KERNEL_PROT_CPU_EXEC;
    int32_t rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), bytes, 65536,
                                               PS5_KERNEL_DIRECT_TYPE_CPU, &phys);
    host_log_sync("guest", "AllocateDirectMemory rc=0x%08x bytes=%zu", (unsigned)rc, bytes);
    if (rc == 0) {
        g_phys = phys;
        g_map_bytes = bytes;
        rc = map_direct(phys, bytes, prot_rwx, &rwx, "rwx");
        if (rc == 0 && rwx) {
            g_need_mprotect = 0;
            set_bases(rwx, rwx, aligned);
            host_log_sync("guest", "map method=direct-rwx");
            return 0;
        }
        rc = map_direct(phys, bytes, prot_rw, &rw, "rw");
        if (rc == 0 && rw) {
            rc = map_direct(phys, bytes, prot_rx, &rx, "rx-alias");
            if (rc == 0 && rx) {
                g_need_mprotect = 0;
                set_bases(rx, rw, aligned);
                host_log_sync("guest", "map method=direct-rw+rx");
                return 0;
            }
            g_need_mprotect = 1;
            set_bases(rw, rw, aligned);
            host_log_sync("guest", "map method=direct-rw pending mprotect");
            return 0;
        }
        sceKernelReleaseDirectMemory(phys, bytes);
        g_phys = 0;
        g_map_bytes = 0;
    }
    return ps5_acquire_jit(bytes, aligned);
}

static int ps5_lock_text(void) {
    uint16_t i;
    int prot_rx = PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_EXEC;
    if (!g_need_mprotect) {
        return 0;
    }
    for (i = 0; i < g_phnum; i++) {
        const Elf64Phdr *one = (const Elf64Phdr *)((const uint8_t *)g_phdr + (size_t)i * g_phentsize);
        uint64_t start;
        uint64_t end;
        int32_t rc;
        if (one->type != PT_LOAD || (one->flags & 1u) == 0) {
            continue;
        }
        if (one->flags & 2u) {
            host_log_sync("guest", "Mprotect skip writable+exec vaddr=0x%llx",
                          (unsigned long long)one->vaddr);
            return -1;
        }
        start = one->vaddr & ~0x3fffull;
        end = (one->vaddr + one->memsz + 0x3fffull) & ~0x3fffull;
        rc = sceKernelMprotect(g_exec + start, (size_t)(end - start), prot_rx);
        host_log_sync("guest", "Mprotect rx rc=0x%08x va=%p len=%llu", (unsigned)rc,
                      (void *)(g_exec + start), (unsigned long long)(end - start));
        if (rc != 0) {
            return -1;
        }
    }
    g_need_mprotect = 0;
    host_log_sync("guest", "map method=direct-rw+mprotect");
    return 0;
}
#else
static void *g_host_raw;
static size_t g_host_bytes;

static int ps5_acquire(size_t bytes, uint64_t aligned) {
    void *mapped = mmap(NULL, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped == MAP_FAILED) {
        return -1;
    }
    g_host_raw = mapped;
    g_host_bytes = bytes;
    g_aligned = aligned;
    g_exec = (uint8_t *)((uintptr_t)mapped - (uintptr_t)aligned);
    g_write = g_exec;
    return 0;
}

static int ps5_acquire_jit(size_t bytes, uint64_t aligned) {
    (void)bytes;
    (void)aligned;
    return -1;
}

static int ps5_lock_text(void) { return 0; }

static void ps5_release(void) {
    if (g_host_raw && g_host_bytes) {
        munmap(g_host_raw, g_host_bytes);
    }
    g_host_raw = NULL;
    g_host_bytes = 0;
    g_exec = NULL;
    g_write = NULL;
}
#endif

void blob_describe_rip(uint64_t rip, char *out, size_t cap) {
    uintptr_t base;
    uint64_t vaddr;
    int seg = -1;
    int i;
    uint64_t best_val = 0;
    const char *name = NULL;
    if (!out || !cap) {
        return;
    }
    out[0] = '\0';
    if (!g_exec) {
        return;
    }
    base = (uintptr_t)g_exec;
    if (rip < base + g_aligned || rip >= base + g_hi) {
        return;
    }
    vaddr = rip - base;
    for (i = 0; i < g_load_n; i++) {
        if (vaddr >= g_loads[i].vaddr && vaddr < g_loads[i].vaddr + g_loads[i].memsz) {
            seg = i;
            break;
        }
    }
    if (g_syms && g_str) {
        for (i = 0; i < (int)g_sym_n; i++) {
            uint64_t value;
            uint32_t name_off;
            if (g_syms[i].shndx == SHN_UNDEF) {
                continue;
            }
            value = g_syms[i].value;
            if (value > vaddr || value < best_val) {
                continue;
            }
            name_off = g_syms[i].name;
            if (name_off >= g_str_n) {
                continue;
            }
            best_val = value;
            name = g_str + name_off;
        }
        if (name && vaddr - best_val > 0x400000ull) {
            name = NULL;
        }
    }
    if (seg >= 0) {
        uint64_t file_off = 0;
        const char *where = "bss";
        if (vaddr < g_loads[seg].vaddr + g_loads[seg].filesz) {
            file_off = g_loads[seg].offset + (vaddr - g_loads[seg].vaddr);
            where = "file";
        }
        if (name && name[0]) {
            snprintf(out, cap, "elf_va=0x%llx seg=%d %s=0x%llx %s+0x%llx", (unsigned long long)vaddr, seg,
                     where, (unsigned long long)file_off, name, (unsigned long long)(vaddr - best_val));
        } else {
            snprintf(out, cap, "elf_va=0x%llx seg=%d %s=0x%llx", (unsigned long long)vaddr, seg, where,
                     (unsigned long long)file_off);
        }
    } else if (name && name[0]) {
        snprintf(out, cap, "elf_va=0x%llx gap %s+0x%llx", (unsigned long long)vaddr, name,
                 (unsigned long long)(vaddr - best_val));
    } else {
        snprintf(out, cap, "elf_va=0x%llx gap", (unsigned long long)vaddr);
    }
}

int blob_elf_map(int fd, BlobResolveFn resolve, void *user, void **base_out) {
    Elf64Ehdr eh;
    Elf64Phdr *ph = NULL;
    Elf64Shdr *sh = NULL;
    int jit_only = 0;
    uint64_t lo = ~0ull;
    uint64_t hi = 0;
    uint64_t init = 0;
    uint64_t init_array = 0;
    uint64_t init_size = 0;
    int unresolved = 0;
    int failed = 0;
    uint16_t i;
    if (base_out) {
        *base_out = NULL;
    }
    host_rip_describe = blob_describe_rip;
    uint64_t code_total=0;
    g_file_bytes = 0;
    if (lseek(fd, 0, SEEK_END) >= 0) {
        g_file_bytes = (uint64_t)lseek(fd, 0, SEEK_CUR);
    }
    if (pread_full(fd, &eh, sizeof eh, 0) != 0 || eh.ident[0] != 0x7f || eh.ident[1] != 'E' ||
        eh.ident[2] != 'L' || eh.ident[3] != 'F' || eh.ident[4] != 2 || eh.type != ET_DYN ||
        eh.phentsize < sizeof(Elf64Phdr) || eh.phnum == 0) {
        host_log_sync("guest", "guest.elf is not an ELF64 shared object");
        return -1;
    }
    ph = calloc(eh.phnum, eh.phentsize);
    if (!ph || pread_full(fd, ph, (size_t)eh.phnum * eh.phentsize, eh.phoff) != 0) {
        free(ph);
        return -1;
    }
    for (i = 0; i < eh.phnum; i++) {
        Elf64Phdr *one = (Elf64Phdr *)((uint8_t *)ph + (size_t)i * eh.phentsize);
        uint64_t end;
        if (one->type != PT_LOAD) {
            continue;
        }
        code_total+=one->filesz;
        if (one->vaddr < lo) {
            lo = one->vaddr;
        }
        end = one->vaddr + one->memsz;
        if (end > hi) {
            hi = end;
        }
    }
    g_lo = lo;
    g_hi = hi;
    if (hi <= lo || hi - lo > (3ull << 30)) {
        host_log_sync("guest", "guest.elf span rejected lo=0x%llx hi=0x%llx", (unsigned long long)lo,
                      (unsigned long long)hi);
        free(ph);
        return -1;
    }
retry_views:
    {
        uint64_t code_done=0;
        sar_boot_progress(SAR_BOOT_CODE,0,code_total);
        uint64_t aligned = lo & ~65535ull;
        size_t bytes = (size_t)(((hi - aligned) + 65535ull) & ~65535ull);
        g_phdr = ph;
        g_phnum = eh.phnum;
        g_phentsize = eh.phentsize;
        host_log_sync("guest", "elf file=%llu span=%zu lo=0x%llx hi=0x%llx aligned=0x%llx",
                      (unsigned long long)g_file_bytes, bytes, (unsigned long long)lo,
                      (unsigned long long)hi, (unsigned long long)aligned);
        if ((jit_only ? ps5_acquire_jit(bytes, aligned) : ps5_acquire(bytes, aligned)) != 0) {
            free(ph);
            g_phdr = NULL;
            return -1;
        }
        g_load_n = 0;
        for (i = 0; i < eh.phnum; i++) {
            Elf64Phdr *one = (Elf64Phdr *)((uint8_t *)ph + (size_t)i * eh.phentsize);
            if (one->type != PT_LOAD) {
                continue;
            }
            if (one->align && (one->vaddr % one->align) != (one->offset % one->align)) {
                host_log_sync("guest", "LOAD[%u] align mismatch vaddr=0x%llx off=0x%llx align=0x%llx", i,
                              (unsigned long long)one->vaddr, (unsigned long long)one->offset,
                              (unsigned long long)one->align);
            }
            host_log_sync("guest",
                          "LOAD[%u] vaddr=0x%llx off=0x%llx filesz=0x%llx memsz=0x%llx flags=0x%x host=%p", i,
                          (unsigned long long)one->vaddr, (unsigned long long)one->offset,
                          (unsigned long long)one->filesz, (unsigned long long)one->memsz, one->flags,
                          (void *)(g_write + one->vaddr));
            if (g_load_n < GUEST_LOAD_MAX) {
                g_loads[g_load_n].vaddr = one->vaddr;
                g_loads[g_load_n].offset = one->offset;
                g_loads[g_load_n].filesz = one->filesz;
                g_loads[g_load_n].memsz = one->memsz;
                g_loads[g_load_n].flags = one->flags;
                g_load_n++;
            }
            for (uint64_t part=0;part<one->filesz;) {
                uint64_t remaining=one->filesz-part;
                size_t chunk=(size_t)(remaining>(16u<<20)?(16u<<20):remaining);
                if (pread_full(fd,g_write+one->vaddr+part,chunk,one->offset+part)!=0) {
                    failed=1;break;
                }
                part+=chunk;code_done+=chunk;
                sar_boot_progress(SAR_BOOT_CODE,code_done,code_total);
            }
            if (failed) break;
            if (one->memsz > one->filesz) {
                memset(g_write + one->vaddr + one->filesz, 0, (size_t)(one->memsz - one->filesz));
            }
        }
        host_log_sync("guest", "map done exec=%p write=%p bytes=%zu", (void *)g_exec, (void *)g_write,
                      bytes);
    }
    sar_boot_progress(SAR_BOOT_LINK,0,0);
    if (!failed && eh.shoff && eh.shnum && eh.shentsize >= sizeof(Elf64Shdr)) {
        sh = calloc(eh.shnum, eh.shentsize);
        if (!sh || pread_full(fd, sh, (size_t)eh.shnum * eh.shentsize, eh.shoff) != 0) {
            failed = 1;
        }
    }
    host_log_sync("guest", "init elf shoff=0x%llx shnum=%u shentsize=%u headers=%s",
                  (unsigned long long)eh.shoff, eh.shnum, eh.shentsize, sh ? "ok" : "missing");
    if (!failed && sh) {
        unsigned n_dynamic = 0;
        unsigned n_init = 0;
        unsigned n_rela = 0;
        unsigned n_dynsym = 0;
        /* Read these before relocations. A RELATIVE reloc can rewrite the dynamic tags. */
        for (i = 0; i < eh.shnum; i++) {
            Elf64Shdr *sec = (Elf64Shdr *)((uint8_t *)sh + (size_t)i * eh.shentsize);
            Elf64Dyn *dyn;
            size_t entsize;
            size_t n;
            size_t d;
            if (sec->type == 6) {
                n_dynamic++;
            } else if (sec->type == 14 || sec->type == 16) {
                n_init++;
            } else if (sec->type == SHT_RELA) {
                n_rela++;
            } else if (sec->type == SHT_DYNSYM) {
                n_dynsym++;
                entsize = sec->entsize ? sec->entsize : sizeof(Elf64Sym);
                if (sec->link < eh.shnum && sec->addr >= g_lo && sec->addr < g_hi) {
                    Elf64Shdr *strsec = (Elf64Shdr *)((uint8_t *)sh + (size_t)sec->link * eh.shentsize);
                    g_syms = (const Elf64Sym *)(g_write + sec->addr);
                    g_str = (const char *)(g_write + strsec->addr);
                    g_str_n = (size_t)strsec->size;
                    g_sym_n = (size_t)(sec->size / entsize);
                }
            }
            if (sec->type != 6) {
                continue;
            }
            entsize = sec->entsize ? sec->entsize : sizeof(Elf64Dyn);
            if (sec->addr < g_lo || sec->addr >= g_hi || sec->size < entsize) {
                host_log_sync("guest", "init dynamic[%u] addr=0x%llx size=%llu skipped", i,
                              (unsigned long long)sec->addr, (unsigned long long)sec->size);
                continue;
            }
            dyn = (Elf64Dyn *)(g_write + sec->addr);
            n = (size_t)(sec->size / entsize);
            host_log_sync("guest", "init dynamic[%u] addr=0x%llx entries=%zu", i,
                          (unsigned long long)sec->addr, n);
            for (d = 0; d < n && dyn[d].tag != DT_NULL; d++) {
                if (d < 8) {
                    host_log_sync("guest", "init dyn[%zu] tag=%lld val=0x%llx", d,
                                  (long long)dyn[d].tag, (unsigned long long)dyn[d].val);
                }
                if (dyn[d].tag == DT_INIT) {
                    init = dyn[d].val;
                } else if (dyn[d].tag == DT_INIT_ARRAY) {
                    init_array = dyn[d].val;
                } else if (dyn[d].tag == DT_INIT_ARRAYSZ) {
                    init_size = dyn[d].val;
                }
            }
        }
        host_log_sync("guest", "init sections dynamic=%u init_array=%u rela=%u dynsym=%u syms=%zu",
                      n_dynamic, n_init, n_rela, n_dynsym, g_sym_n);
    }
    if (!failed && sh) {
        for (i = 0; i < eh.shnum; i++) {
            Elf64Shdr *sec = (Elf64Shdr *)((uint8_t *)sh + (size_t)i * eh.shentsize);
            Elf64Shdr *symsec;
            Elf64Shdr *strsec;
            Elf64Rela *rela;
            size_t count;
            const Elf64Sym *syms;
            const char *str;
            size_t nsyms;
            if (sec->type != SHT_RELA || sec->entsize < sizeof(Elf64Rela) || !sec->size) {
                continue;
            }
            if (sec->link >= eh.shnum) {
                failed = 1;
                break;
            }
            symsec = (Elf64Shdr *)((uint8_t *)sh + (size_t)sec->link * eh.shentsize);
            if (symsec->link >= eh.shnum || symsec->entsize < sizeof(Elf64Sym)) {
                failed = 1;
                break;
            }
            strsec = (Elf64Shdr *)((uint8_t *)sh + (size_t)symsec->link * eh.shentsize);
            rela = malloc((size_t)sec->size);
            if (!rela || pread_full(fd, rela, (size_t)sec->size, sec->offset) != 0) {
                free(rela);
                failed = 1;
                break;
            }
            syms = (const Elf64Sym *)(g_write + symsec->addr);
            str = (const char *)(g_write + strsec->addr);
            nsyms = (size_t)(symsec->size / symsec->entsize);
            count = (size_t)(sec->size / sec->entsize);
            if (symsec->type == SHT_DYNSYM) {
                g_syms = syms;
                g_str = str;
                g_str_n = (size_t)strsec->size;
                g_sym_n = nsyms;
            }
            if (apply_rela(rela, count, syms, nsyms, str, resolve, user, &unresolved) != 0) {
                free(rela);
                failed = 1;
                break;
            }
            free(rela);
        }
    }
    if (!failed && !unresolved && ps5_lock_text() != 0 && !jit_only) {
        host_log_sync("guest", "mprotect rx failed; retrying jit");
        ps5_release();
        free(sh);
        sh = NULL;
        failed = 0;
        unresolved = 0;
        init = 0;
        init_array = 0;
        init_size = 0;
        jit_only = 1;
        goto retry_views;
    }
    if (failed || unresolved) {
        host_log_sync("guest", "guest.elf not started (failed=%d unresolved=%d)", failed, unresolved);
        ps5_release();
        g_phdr = NULL;
        free(ph);
        free(sh);
        return -1;
    }
    call_inits(init, init_array, init_size);
    if (sh) {
        for (i = 0; i < eh.shnum; i++) {
            Elf64Shdr *sec = (Elf64Shdr *)((uint8_t *)sh + (size_t)i * eh.shentsize);
            if ((sec->type != 14 && sec->type != 16) || sec->size < sizeof(void *)) {
                continue;
            }
            if (sec->addr < g_lo || sec->addr >= g_hi) {
                host_log_sync("guest", "init section[%u] type=%u addr=0x%llx outside", i, sec->type,
                              (unsigned long long)sec->addr);
                continue;
            }
            call_fn_list((void **)(g_write + sec->addr), (size_t)(sec->size / sizeof(void *)),
                         sec->type == 16 ? "preinit" : "section");
        }
    }
    if (g_syms && g_str) {
        size_t called = 0;
        size_t s;
        for (s = 0; s < g_sym_n; s++) {
            const char *name;
            void (*fn)(void);
            if (g_syms[s].shndx == SHN_UNDEF || g_syms[s].name >= g_str_n) {
                continue;
            }
            name = g_str + g_syms[s].name;
            {
                size_t max = g_str_n - g_syms[s].name;
                size_t k;
                int terminated = 0;
                if (max > 160) {
                    max = 160;
                }
                for (k = 0; k < max; k++) {
                    if (name[k] == '\0') {
                        terminated = 1;
                        break;
                    }
                }
                /* Split registration tables are called by their module entry. */
                if (!terminated || !strstr(name, "recomp_register_") || strstr(name, "_part_")) {
                    continue;
                }
            }
            fn = (void (*)(void))(base_for(g_syms[s].value) + g_syms[s].value);
            host_log_sync("guest", "init symbol %s ptr=%p", name, (void *)fn);
            if (ptr_in_image((uintptr_t)fn)) {
                fn();
                called++;
            }
        }
        host_log_sync("guest", "init symbols called=%zu registered=%zu", called, rt_registered_count());
    } else {
        host_log_sync("guest", "init dynsym not loaded");
    }
    g_phdr = NULL;
    free(ph);
    free(sh);
    if (base_out) {
        *base_out = g_exec;
    }
    g_blob_ok = 1;
    host_log_sync("guest", "guest blob ready");
    return 0;
}

void *blob_symbol(void *base, const char *name) {
    size_t i;
    if (base != g_exec || !g_syms || !g_str || !name) {
        return NULL;
    }
    for (i = 0; i < g_sym_n; i++) {
        if (g_syms[i].shndx != SHN_UNDEF && strcmp(g_str + g_syms[i].name, name) == 0) {
            return base_for(g_syms[i].value) + g_syms[i].value;
        }
    }
    return NULL;
}

#ifdef PS5_TARGET
#include "../../games/spaceanimals/debug_menu.h"

static void *bind_shell(const char *name, int weak, void *user) {
    (void)user;
    if (!strcmp(name, "rt_call")) return (void *)rt_call;
    if (!strcmp(name, "rt_svc")) return (void *)rt_svc;
    if (!strcmp(name, "rt_trap")) return (void *)rt_trap;
    if (!strcmp(name, "rt_undefined")) return (void *)rt_undefined;
    if (!strcmp(name, "rt_unimpl")) return (void *)rt_unimpl;
    if (!strcmp(name, "rt_mrs")) return (void *)rt_mrs;
    if (!strcmp(name, "rt_msr")) return (void *)rt_msr;
    if (!strcmp(name, "rt_set_fpcr")) return (void *)rt_set_fpcr;
    if (!strcmp(name, "rt_cntvct")) return (void *)rt_cntvct;
    if (!strcmp(name, "rt_cntfrq")) return (void *)rt_cntfrq;
    if (!strcmp(name, "rt_tailjump")) return (void *)rt_tailjump;
    if (!strcmp(name, "rt_tailcall")) return (void *)rt_tailcall;
    if (!strcmp(name, "rt_lookup")) return (void *)rt_lookup;
    if (!strcmp(name, "rt_register_functions")) return (void *)rt_register_functions;
    if (!strcmp(name, "barrel_mission_menu_event")) return (void *)barrel_mission_menu_event;
    if (!strcmp(name, "barrel_shortcut_event")) return (void *)barrel_shortcut_event;
    if (!strcmp(name, "barrel_native_adjust")) return (void *)barrel_native_adjust;
    if (!strcmp(name, "barrel_native_caption")) return (void *)barrel_native_caption;
    if (!strcmp(name, "barrel_native_revision")) return (void *)barrel_native_revision;
    if (!strcmp(name, "barrel_native_painted")) return (void *)barrel_native_painted;
    if (!strcmp(name, "barrel_flight_step")) return (void *)barrel_flight_step;
    if (!strcmp(name, "barrel_cheat_mask")) return (void *)barrel_cheat_mask;
    if (!strcmp(name, "barrel_cheat_applied")) return (void *)barrel_cheat_applied;
    if (!strcmp(name, "barrel_aim_sample")) return (void *)barrel_aim_sample;
    if (!strcmp(name, "barrel_aim_parts")) return (void *)barrel_aim_parts;
    if (!strcmp(name, "barrel_aim_damage")) return (void *)barrel_aim_damage;
    if (!strcmp(name, "guest_host_delta")) return (void *)&guest_host_delta;
    if (!strcmp(name, "fclose")) return (void *)fclose;
    if (!strcmp(name, "fflush")) return (void *)fflush;
    if (!strcmp(name, "malloc")) return (void *)malloc;
    if (!strcmp(name, "free")) return (void *)free;
    if (!strcmp(name, "calloc")) return (void *)calloc;
    if (!strcmp(name, "realloc")) return (void *)realloc;
    if (!strcmp(name, "memcpy")) return (void *)memcpy;
    if (!strcmp(name, "memset")) return (void *)memset;
    if (!strcmp(name, "memmove")) return (void *)memmove;
    if (!strcmp(name, "memcmp")) return (void *)memcmp;
    if (!strcmp(name, "ldexp")) return (void *)ldexp;
    if (!strcmp(name, "ldexpf")) return (void *)ldexpf;
    if (!strcmp(name, "malloc_usable_size")) return (void *)malloc_usable_size;
    if (!strcmp(name, "sceKernelAllocateDirectMemoryForApp")) return (void *)refuse_direct_for_app;
    (void)weak;
    return NULL;
}
#else
static void *bind_shell(const char *name, int weak, void *user) {
    (void)user;
    if (!strcmp(name, "rt_call")) return (void *)rt_call;
    if (!strcmp(name, "rt_svc")) return (void *)rt_svc;
    if (!strcmp(name, "rt_trap")) return (void *)rt_trap;
    if (!strcmp(name, "rt_undefined")) return (void *)rt_undefined;
    if (!strcmp(name, "rt_unimpl")) return (void *)rt_unimpl;
    if (!strcmp(name, "rt_mrs")) return (void *)rt_mrs;
    if (!strcmp(name, "rt_msr")) return (void *)rt_msr;
    if (!strcmp(name, "rt_set_fpcr")) return (void *)rt_set_fpcr;
    if (!strcmp(name, "rt_cntvct")) return (void *)rt_cntvct;
    if (!strcmp(name, "rt_cntfrq")) return (void *)rt_cntfrq;
    if (!strcmp(name, "rt_tailjump")) return (void *)rt_tailjump;
    if (!strcmp(name, "rt_tailcall")) return (void *)rt_tailcall;
    if (!strcmp(name, "rt_lookup")) return (void *)rt_lookup;
    if (!strcmp(name, "rt_register_functions")) return (void *)rt_register_functions;
    if (!strcmp(name, "guest_host_delta")) return (void *)&guest_host_delta;
    if (!strcmp(name, "fclose")) return (void *)fclose;
    if (!strcmp(name, "fflush")) return (void *)fflush;
    if (!strcmp(name, "malloc")) return (void *)malloc;
    if (!strcmp(name, "free")) return (void *)free;
    if (!strcmp(name, "calloc")) return (void *)calloc;
    if (!strcmp(name, "realloc")) return (void *)realloc;
    if (!strcmp(name, "memcpy")) return (void *)memcpy;
    if (!strcmp(name, "memset")) return (void *)memset;
    if (!strcmp(name, "memmove")) return (void *)memmove;
    if (!strcmp(name, "memcmp")) return (void *)memcmp;
    if (!strcmp(name, "ldexp")) return (void *)ldexp;
    if (!strcmp(name, "ldexpf")) return (void *)ldexpf;
    if (!strcmp(name, "malloc_usable_size")) return (void *)malloc_usable_size;
    (void)weak;
    return NULL;
}
#endif

void *guest_blob_resolve_import(const char *name) {
    return name && *name ? bind_shell(name, 0, NULL) : NULL;
}

int guest_blob_load(void) {
    char path[576];
    const char *root = host_build_root();
    int fd;
    off_t size;
    int rc;
    if (!root || !root[0]) {
        return -1;
    }
    snprintf(path, sizeof path, "%s/guest.elf", root);
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        host_log_sync("guest", "no guest.elf; shell only");
        return 0;
    }
    size = lseek(fd, 0, SEEK_END);
    host_log_sync("guest", "map begin bytes=%lld", (long long)size);
    if (guest_memory_fixed()) sar_boot_progress(SAR_BOOT_START,0,0);
    rc = blob_elf_map(fd, bind_shell, NULL, NULL);
    close(fd);
    return rc;
}

int brps64_lz4_with_dictionary(const uint8_t *src, size_t src_n, uint8_t *dst, size_t dst_n, const uint8_t *dict, size_t dict_n) {
    size_t s = 0;
    size_t d = 0;
    while (s < src_n) {
        unsigned token;
        size_t lit;
        size_t match;
        unsigned offset;
        size_t i;
        uint8_t extra;
        if (s >= src_n) {
            return -1;
        }
        token = src[s++];
        lit = token >> 4;
        if (lit == 15) {
            do {
                if (s >= src_n) {
                    return -1;
                }
                extra = src[s++];
                lit += extra;
            } while (extra == 255);
        }
        if (s + lit > src_n || d + lit > dst_n) {
            return -1;
        }
        memcpy(dst + d, src + s, lit);
        s += lit;
        d += lit;
        if (s >= src_n) {
            break;
        }
        if (s + 2 > src_n) {
            return -1;
        }
        offset = (unsigned)src[s] | ((unsigned)src[s + 1] << 8);
        s += 2;
        if (offset == 0 || offset > d + dict_n) {
            return -1;
        }
        match = (token & 15u) + 4u;
        if ((token & 15u) == 15u) {
            do {
                if (s >= src_n) {
                    return -1;
                }
                extra = src[s++];
                match += extra;
            } while (extra == 255);
        }
        if (d + match > dst_n) {
            return -1;
        }
        for (i = 0; i < match; i++) {
            dst[d + i] = offset > d + i ? dict[dict_n - (offset - d - i)] : dst[d + i - offset];
        }
        d += match;
    }
    return d == dst_n ? 0 : -1;
}

int brps64_lz4_block(const uint8_t *src, size_t src_n, uint8_t *dst, size_t dst_n) {
    return brps64_lz4_with_dictionary(src,src_n,dst,dst_n,NULL,0);
}

static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64(const uint8_t *p) {
    uint64_t v = 0;
    int i;
    for (i = 0; i < 8; i++) {
        v |= (uint64_t)p[i] << (8 * i);
    }
    return v;
}

static void wr_u64(uint8_t *p, uint64_t v) {
    int i;
    for (i = 0; i < 8; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static int mod0_find(const uint8_t *img, size_t n, uint64_t *dyn, uint64_t *bss_lo, uint64_t *bss_hi) {
    uint32_t mod0;
    int32_t rel_dyn, rel_lo, rel_hi;
    if (n < 8) {
        return -1;
    }
    mod0 = rd_u32(img + 4);
    if ((uint64_t)mod0 + 16 > n || memcmp(img + mod0, "MOD0", 4) != 0) {
        return -1;
    }
    rel_dyn = (int32_t)rd_u32(img + mod0 + 4);
    rel_lo = (int32_t)rd_u32(img + mod0 + 8);
    rel_hi = (int32_t)rd_u32(img + mod0 + 12);
    *dyn = (uint64_t)((int64_t)mod0 + rel_dyn);
    *bss_lo = (uint64_t)((int64_t)mod0 + rel_lo);
    *bss_hi = (uint64_t)((int64_t)mod0 + rel_hi);
    if (*dyn >= n) {
        return -1;
    }
    return 0;
}

static int dyn_find(const uint8_t *img, size_t n, uint64_t dyn, int64_t want, uint64_t *out) {
    uint64_t off = dyn;
    unsigned steps = 0;
    while (off + 16 <= n && steps < 65536) {
        int64_t tag = (int64_t)rd_u64(img + off);
        uint64_t val = rd_u64(img + off + 8);
        if (tag == DT_NULL) {
            return 0;
        }
        if (tag == want) {
            *out = val;
            return 1;
        }
        off += 16;
        steps++;
    }
    return 0;
}

static const char *sym_name(const uint8_t *img, size_t n, uint64_t strtab, uint64_t strsz, uint32_t name_off) {
    uint64_t i;
    if ((uint64_t)name_off >= strsz || strtab + name_off >= n) {
        return NULL;
    }
    for (i = name_off; i < strsz && strtab + i < n; i++) {
        if (img[strtab + i] == 0) {
            return (const char *)(img + strtab + name_off);
        }
    }
    return NULL;
}

typedef struct {
    const char *name;
    uint64_t addr;
} ExpSlot;

static ExpSlot *g_exp;
static size_t g_exp_mask;
static size_t g_exp_count;
static uint64_t g_thunk_n;
static unsigned g_unresolved_logged;

static uint32_t exp_hash(const char *s) {
    uint32_t h = 5381;
    unsigned char c;
    while ((c = (unsigned char)*s++) != 0) {
        h = ((h << 5) + h) + c;
    }
    return h;
}

static void exp_insert(const char *name, uint64_t addr) {
    size_t i = (size_t)exp_hash(name) & g_exp_mask;
    while (g_exp[i].name) {
        if (strcmp(g_exp[i].name, name) == 0) {
            return;
        }
        i = (i + 1) & g_exp_mask;
    }
    g_exp[i].name = name;
    g_exp[i].addr = addr;
    g_exp_count++;
}

static void exp_free(void) {
    free(g_exp);
    g_exp = NULL;
    g_exp_mask = 0;
    g_exp_count = 0;
}

static void exp_reset(void) {
    exp_free();
    g_thunk_n = 0;
    g_unresolved_logged = 0;
}

static int exp_reserve(void) {
    size_t old_n = g_exp_mask ? g_exp_mask + 1 : 0;
    size_t new_n = old_n ? old_n * 2 : 1024;
    ExpSlot *grown;
    ExpSlot *old;
    size_t i;
    if (g_exp && g_exp_count * 2 < old_n) {
        return 0;
    }
    grown = calloc(new_n, sizeof *grown);
    if (!grown) {
        return -1;
    }
    old = g_exp;
    g_exp = grown;
    g_exp_mask = new_n - 1;
    g_exp_count = 0;
    for (i = 0; i < old_n; i++) {
        if (old[i].name) {
            exp_insert(old[i].name, old[i].addr);
        }
    }
    free(old);
    return 0;
}

static void exp_put(const char *name, uint64_t addr) {
    if (!name || !name[0] || exp_reserve() != 0) {
        return;
    }
    exp_insert(name, addr);
}

static int exp_get(const char *name, uint64_t *addr) {
    size_t i;
    if (!name || !g_exp || !name[0]) {
        return 0;
    }
    i = (size_t)exp_hash(name) & g_exp_mask;
    while (g_exp[i].name) {
        if (strcmp(g_exp[i].name, name) == 0) {
            *addr = g_exp[i].addr;
            return 1;
        }
        i = (i + 1) & g_exp_mask;
    }
    return 0;
}
#ifdef SAR_GAME_GPU
extern int sar_graphics_install(void);
uint64_t sar_guest_export(const char *name) {
    uint64_t addr = 0;
    exp_get(name, &addr);
    return addr;
}

/* Visit callable SDK entries for an optional service while the export table is live. */
size_t sar_visit_guest_exports(const char *prefix, void (*visit)(uint64_t)) {
    size_t count = 0;
    if (!g_exp || !prefix || !*prefix || !visit) return 0;
    const size_t length = strlen(prefix);
    for (size_t i = 0; i <= g_exp_mask; ++i) {
        if (g_exp[i].name && !strncmp(g_exp[i].name, prefix, length) && rt_lookup(g_exp[i].addr)) {
            visit(g_exp[i].addr);
            ++count;
        }
    }
    return count;
}
#endif


static uint64_t g_nnmain;

static void nso_collect_exports(const uint8_t *img, size_t n, uint64_t base) {
    uint64_t dyn = 0, bss_lo = 0, bss_hi = 0, strtab = 0, strsz = 0, symtab = 0, syment = 24, i, nsym;
    if (mod0_find(img, n, &dyn, &bss_lo, &bss_hi) != 0) {
        return;
    }
    if (!dyn_find(img, n, dyn, DT_SYMTAB, &symtab) || !dyn_find(img, n, dyn, DT_STRTAB, &strtab)) {
        return;
    }
    dyn_find(img, n, dyn, DT_STRSZ, &strsz);
    if (dyn_find(img, n, dyn, DT_SYMENT, &syment) && syment < 24) {
        return;
    }
    if (!syment) {
        syment = 24;
    }
    if (strtab <= symtab || strsz == 0) {
        return;
    }
    nsym = (strtab - symtab) / syment;
    if (nsym > 2000000ull) {
        nsym = 2000000ull;
    }
    for (i = 0; i < nsym; i++) {
        const uint8_t *ent;
        const char *name;
        uint32_t name_off;
        uint16_t shndx;
        uint64_t value;
        if (symtab + (i + 1) * syment > n) {
            break;
        }
        ent = img + symtab + i * syment;
        name_off = rd_u32(ent);
        shndx = (uint16_t)(ent[6] | (ent[7] << 8));
        value = rd_u64(ent + 8);
        if (shndx == 0) {
            continue;
        }
        name = sym_name(img, n, strtab, strsz, name_off);
        if (name && name[0]) {
            if (strstr(name, "nnMain") || strstr(name, "nninitStartup") ||
                strstr(name, "nnInitStartup") || strstr(name, "NintendoSdkRuntimeObjectFile") ||
                strcmp(name, "_ZN2nn4init5StartEmmPFvvES2_S2_") == 0) {
                host_log_sync("guest", "export %s -> 0x%llx", name, (unsigned long long)(base + value));
            }
            if (strcmp(name, "nnMain") == 0 || strcmp(name, "_ZN6nnMainEv") == 0) {
                g_nnmain = base + value;
            }
            exp_put(name, base + value);
        }
    }
}

#define BIND_MAX 256
static uint64_t g_bind_addr[BIND_MAX];
static RecompFn g_bind_fn[BIND_MAX];
static char g_bind_name[BIND_MAX][160];
static int g_bind_kind[BIND_MAX];
static uint8_t g_vk_logn[BIND_MAX];
static int g_bind_n;
static int g_tls_mod_n;
static char g_tls_mod[8][16];

static uint64_t tls_offset_for(const char *mod, uint64_t addend) {
    int i;
    for (i = 0; i < g_tls_mod_n; i++) {
        if (strcmp(g_tls_mod[i], mod) == 0) {
            return (uint64_t)i * 0x40000ull + addend;
        }
    }
    if (g_tls_mod_n < 8) {
        snprintf(g_tls_mod[g_tls_mod_n], sizeof g_tls_mod[0], "%s", mod ? mod : "?");
        i = g_tls_mod_n++;
    } else {
        i = 0;
    }
    return (uint64_t)i * 0x40000ull + addend;
}

static void tls_commit(void) {
    static int done;
    if (done) {
        return;
    }
    done = 1;
    if (guest_commit(TLS_STATIC_BASE, TLS_BYTES) != 0) {
        host_log_sync("guest", "tls commit failed");
        return;
    }
    guest_set_region(TLS_STATIC_BASE, TLS_BYTES, 1, 12, 1, 3, 0, 0);
    host_log_sync("guest", "tls static=0x%llx bytes=0x%llx tlr=0x%llx",
                  (unsigned long long)TLS_STATIC_BASE, (unsigned long long)TLS_BYTES,
                  (unsigned long long)TLS_TLR_BASE);
}

int guest_tls_attach(CPUState *ctx, uint64_t thread_id) {
    static uint32_t slot_next;
    uint32_t slot;
    uint64_t tlr;
    uint64_t tp = TLS_STATIC_BASE;
    void *page;
    const char *mapped = "fail";
    if (!ctx) {
        return -1;
    }
    tls_commit();
    slot = __atomic_fetch_add(&slot_next, 1, __ATOMIC_RELAXED);
    rt_trace_thread(slot, thread_id);
    if (slot >= TLS_TLR_SLOTS) {
        slot %= TLS_TLR_SLOTS;
    }
    tlr = TLS_TLR_BASE + (uint64_t)slot * TLS_TLR_STRIDE;
    /* The static TLS range is already committed. Recommitting this 4 KiB
     * slice rounds up to the shared 64 KiB granule and zeroes the other
     * thread's page. Touch only this thread's 0x200-byte record. */
    page = guest_ptr(tlr);
    if (page) {
        memset(page, 0, 0x200);
        memcpy((uint8_t *)page + 0x1F8, &tp, 8);
        mapped = "ok";
    }
    ctx->tpidrro_el0 = tlr;
    ctx->tpidr_el0 = tp;
    host_log_sync("tls", "thread=%llu tpidrro=0x%llx tpidr=0x%llx mapped=%s",
                  (unsigned long long)thread_id, (unsigned long long)tlr, (unsigned long long)tp, mapped);
    return page ? 0 : -1;
}

static void tlsdesc_call(CPUState *ctx) {
    uint64_t off = 0;
    void *desc = ctx ? guest_ptr(ctx->x[0]) : NULL;
    if (desc) {
        memcpy(&off, (uint8_t *)desc + 8, 8);
    }
    if (ctx) {
        if (!ctx->tpidr_el0) {
            ctx->tpidr_el0 = TLS_STATIC_BASE;
        }
        ctx->x[0] = ctx->tpidr_el0 + off;
    }
}

static void import_thunk(CPUState *ctx);

static int import_find(const char *name) {
    int i;
    if (!name) {
        return -1;
    }
    for (i = 0; i < g_bind_n; i++) {
        if (strcmp(g_bind_name[i], name) == 0) {
            return i;
        }
    }
    return -1;
}

static uint64_t import_note(const char *name, uint64_t addr) {
    int kind = 0;
    if (!name || !name[0] || import_find(name) >= 0) {
        int have = import_find(name);
        return have >= 0 ? g_bind_addr[have] : addr;
    }
    if (strncmp(name, "_ZTH", 4) == 0) {
        kind = 2;
    } else if (strncmp(name, "vk", 2) == 0) {
        kind = 1;
    } else {
        return addr;
    }
    if (g_bind_n >= BIND_MAX) {
        host_log_sync("guest", "import table full, %s unbound", name);
        return addr;
    }
    snprintf(g_bind_name[g_bind_n], sizeof g_bind_name[0], "%s", name);
    g_bind_addr[g_bind_n] = addr;
    g_bind_fn[g_bind_n] = import_thunk;
    g_bind_kind[g_bind_n] = kind;
    g_bind_n++;
    host_log_sync("guest", "import %s %s -> 0x%llx", kind == 1 ? "vk" : "tls", name,
                  (unsigned long long)addr);
    return addr;
}

static uint64_t import_ensure(const char *name) {
    int have = import_find(name);
    uint64_t addr;
    if (have >= 0) {
        return g_bind_addr[have];
    }
    addr = NSO_IMPORT_BASE + g_thunk_n * NSO_IMPORT_STRIDE;
    g_thunk_n++;
    return import_note(name, addr);
}

static void import_thunk(CPUState *ctx) {
    int slot = -1;
    int i;
    const char *name = "?";
    if (!ctx) {
        return;
    }
    for (i = 0; i < g_bind_n; i++) {
        if (g_bind_addr[i] == ctx->pc) {
            slot = i;
            name = g_bind_name[i];
            break;
        }
    }
    if (slot >= 0 && g_bind_kind[slot] == 2) {
        ctx->x[0] = 0;
        return;
    }
    if (slot >= 0 && g_vk_logn[slot] < 8) {
        g_vk_logn[slot]++;
        host_log_sync("vk", "%s #%u x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx", name, g_vk_logn[slot],
                      (unsigned long long)ctx->x[0], (unsigned long long)ctx->x[1],
                      (unsigned long long)ctx->x[2], (unsigned long long)ctx->x[3]);
    }
    if (strcmp(name, "vkGetInstanceProcAddr") == 0 || strcmp(name, "vkGetDeviceProcAddr") == 0) {
        char want[128];
        void *str = guest_ptr(ctx->x[1]);
        size_t n = 0;
        uint64_t slot = 0;
        memset(want, 0, sizeof want);
        if (str) {
            while (n + 1 < sizeof want && ((const char *)str)[n]) {
                want[n] = ((const char *)str)[n];
                n++;
            }
        }
        if (want[0]) {
            slot = import_ensure(want);
        }
#if defined(PS5_TARGET) && !defined(SAR_PS5_NO_RADV)
        if (want[0]) {
            extern void *vk_icdGetInstanceProcAddr(void *instance, const char *pName);
            void *real = vk_icdGetInstanceProcAddr(NULL, want);
            host_log_sync("vk", "proc %s thunk=0x%llx radv=%s", want, (unsigned long long)slot,
                          real ? "yes" : "no");
        }
#else
        if (want[0]) {
            host_log_sync("vk", "proc %s thunk=0x%llx", want, (unsigned long long)slot);
        }
#endif
        ctx->x[0] = slot;
        return;
    }
#if defined(PS5_TARGET) && !defined(SAR_PS5_NO_RADV)
    if (strcmp(name, "vkEnumerateInstanceVersion") == 0) {
        typedef int (*EnumVer)(uint32_t *);
        extern void *vk_icdGetInstanceProcAddr(void *instance, const char *pName);
        EnumVer fn = (EnumVer)vk_icdGetInstanceProcAddr(NULL, "vkEnumerateInstanceVersion");
        uint32_t ver = 0;
        void *dst = guest_ptr(ctx->x[0]);
        if (fn) {
            fn(&ver);
        }
        if (dst) {
            memcpy(dst, &ver, 4);
        }
        host_log_sync("vk", "vkEnumerateInstanceVersion -> 0x%x", ver);
        ctx->x[0] = 0;
        return;
    }
#endif
    ctx->x[0] = 0;
}

static void import_publish(void) {
    uint64_t addr = TLS_RESOLVER;
    RecompFn fn = tlsdesc_call;
    rt_register_functions(&addr, &fn, 1);
    if (g_bind_n > 0) {
        rt_register_functions(g_bind_addr, g_bind_fn, (size_t)g_bind_n);
    }
    host_log_sync("guest", "imports bound vk/tls=%d tlsdesc=0x%llx", g_bind_n,
                  (unsigned long long)TLS_RESOLVER);
}

static void nso_apply_rela(uint8_t *img, size_t n, uint64_t base, uint64_t rela, uint64_t relasz, uint64_t symtab,
                           uint64_t syment, uint64_t strtab, uint64_t strsz, uint64_t nsym, const char *mod,
                           uint64_t *rel_n, uint64_t *glob_n, uint64_t *jump_n, uint64_t *abs_n, uint64_t *miss_n,
                           uint64_t *bad_n, uint64_t *tls_n) {
    uint64_t count = relasz / 24u;
    uint64_t i;
    for (i = 0; i < count; i++) {
        const uint8_t *ent;
        uint64_t off, info, addr;
        uint32_t typ, symi;
        int64_t add;
        const char *name = NULL;
        if (rela + (i + 1) * 24u > n) {
            break;
        }
        ent = img + rela + i * 24u;
        off = rd_u64(ent);
        info = rd_u64(ent + 8);
        add = (int64_t)rd_u64(ent + 16);
        typ = (uint32_t)info;
        symi = (uint32_t)(info >> 32);
        if (off + 8 > n) {
            (*bad_n)++;
            continue;
        }
        if (typ == R_AARCH64_TLSDESC) {
            uint64_t delta;
            if (off + 16 > n) {
                (*bad_n)++;
                continue;
            }
            tls_commit();
            delta = tls_offset_for(mod, (uint64_t)add);
            wr_u64(img + off, TLS_RESOLVER);
            wr_u64(img + off + 8, delta);
            (*tls_n)++;
            continue;
        }
        if (typ == R_AARCH64_RELATIVE) {
            wr_u64(img + off, base + (uint64_t)add);
            (*rel_n)++;
            continue;
        }
        if (typ != R_AARCH64_ABS64 && typ != R_AARCH64_GLOB_DAT && typ != R_AARCH64_JUMP_SLOT) {
            (*bad_n)++;
            if (*bad_n <= 4) {
                host_log_sync("guest", "reloc %s unknown type %u at 0x%llx", mod, typ, (unsigned long long)off);
            }
            continue;
        }
        addr = 0;
        if ((uint64_t)symi < nsym && symtab + ((uint64_t)symi + 1) * syment <= n) {
            const uint8_t *sym = img + symtab + (uint64_t)symi * syment;
            uint16_t shndx = (uint16_t)(sym[6] | (sym[7] << 8));
            uint64_t value = rd_u64(sym + 8);
            name = sym_name(img, n, strtab, strsz, rd_u32(sym));
            if (shndx != 0) {
                addr = base + value;
            } else if (!name || !exp_get(name, &addr)) {
                addr = NSO_IMPORT_BASE + g_thunk_n * NSO_IMPORT_STRIDE;
                g_thunk_n++;
                (*miss_n)++;
                if (name) {
                    exp_put(name, addr);
                    import_note(name, addr);
                }
                if (g_unresolved_logged < 8) {
                    host_log_sync("guest", "reloc %s unresolved %s thunk=0x%llx", mod, name ? name : "?",
                                  (unsigned long long)addr);
                    g_unresolved_logged++;
                }
            }
        } else {
            addr = NSO_IMPORT_BASE + g_thunk_n * NSO_IMPORT_STRIDE;
            g_thunk_n++;
            (*miss_n)++;
        }
        wr_u64(img + off, addr + (uint64_t)add);
        if (typ == R_AARCH64_ABS64) {
            (*abs_n)++;
        } else if (typ == R_AARCH64_GLOB_DAT) {
            (*glob_n)++;
        } else {
            (*jump_n)++;
        }
    }
}

static void nso_apply_relr(uint8_t *img, size_t n, uint64_t base, uint64_t relr, uint64_t relrsz, uint64_t *relr_n) {
    uint64_t count = relrsz / 8u;
    uint64_t i;
    uint64_t where = 0;
    for (i = 0; i < count; i++) {
        uint64_t entry;
        if (relr + (i + 1) * 8u > n) {
            break;
        }
        entry = rd_u64(img + relr + i * 8u);
        if ((entry & 1ull) == 0) {
            if (entry + 8 <= n) {
                wr_u64(img + entry, rd_u64(img + entry) + base);
                (*relr_n)++;
            }
            where = entry + 8;
        } else {
            uint64_t bits = entry >> 1;
            unsigned bit = 0;
            while (bits && bit < 63) {
                if (bits & 1ull) {
                    uint64_t at = where + (uint64_t)bit * 8u;
                    if (at + 8 <= n) {
                        wr_u64(img + at, rd_u64(img + at) + base);
                        (*relr_n)++;
                    }
                }
                bits >>= 1;
                bit++;
            }
            where += 63ull * 8ull;
        }
    }
}

static void nso_relocate_image(uint8_t *img, size_t n, uint64_t base, const char *name) {
    uint64_t dyn = 0, bss_lo = 0, bss_hi = 0;
    uint64_t strtab = 0, strsz = 0, symtab = 0, syment = 24, nsym = 0;
    uint64_t rela = 0, relasz = 0, jmprel = 0, pltrelsz = 0, relr = 0, relrsz = 0;
    uint64_t rel_n = 0, glob_n = 0, jump_n = 0, abs_n = 0, relr_n = 0, miss_n = 0, bad_n = 0, tls_n = 0;
    if (mod0_find(img, n, &dyn, &bss_lo, &bss_hi) != 0) {
        host_log_sync("guest", "reloc %s no MOD0", name);
        return;
    }
    if (bss_hi > bss_lo && bss_lo < n) {
        size_t z0 = (size_t)bss_lo;
        size_t z1 = (size_t)(bss_hi > n ? n : bss_hi);
        memset(img + z0, 0, z1 - z0);
        host_log_sync("guest", "reloc %s bss 0x%llx-0x%llx zeroed %zu", name, (unsigned long long)bss_lo,
                      (unsigned long long)bss_hi, z1 - z0);
    }
    dyn_find(img, n, dyn, DT_STRTAB, &strtab);
    dyn_find(img, n, dyn, DT_STRSZ, &strsz);
    dyn_find(img, n, dyn, DT_SYMTAB, &symtab);
    if (!dyn_find(img, n, dyn, DT_SYMENT, &syment) || syment < 24) {
        syment = 24;
    }
    if (strtab > symtab && syment) {
        nsym = (strtab - symtab) / syment;
        if (nsym > 2000000ull) {
            nsym = 2000000ull;
        }
    }
    if (dyn_find(img, n, dyn, DT_RELA, &rela)) {
        dyn_find(img, n, dyn, DT_RELASZ, &relasz);
        nso_apply_rela(img, n, base, rela, relasz, symtab, syment, strtab, strsz, nsym, name, &rel_n, &glob_n,
                       &jump_n, &abs_n, &miss_n, &bad_n, &tls_n);
    }
    if (dyn_find(img, n, dyn, DT_JMPREL, &jmprel)) {
        dyn_find(img, n, dyn, DT_PLTRELSZ, &pltrelsz);
        nso_apply_rela(img, n, base, jmprel, pltrelsz, symtab, syment, strtab, strsz, nsym, name, &rel_n, &glob_n,
                       &jump_n, &abs_n, &miss_n, &bad_n, &tls_n);
    }
    if (dyn_find(img, n, dyn, DT_RELR, &relr)) {
        dyn_find(img, n, dyn, DT_RELRSZ, &relrsz);
        nso_apply_relr(img, n, base, relr, relrsz, &relr_n);
    }
    host_log_sync("guest",
                  "reloc %s relative=%llu glob=%llu jump=%llu relr=%llu abs=%llu tls=%llu unresolved=%llu unknown=%llu",
                  name, (unsigned long long)rel_n, (unsigned long long)glob_n, (unsigned long long)jump_n,
                  (unsigned long long)relr_n, (unsigned long long)abs_n, (unsigned long long)tls_n,
                  (unsigned long long)miss_n, (unsigned long long)bad_n);
}

#define NSO_MAX 8
static struct {
    char name[16];
    uint64_t base;
    size_t size;
    uint64_t text_lo, text_hi, init_va, fini_va;
    uint64_t init_array, fini_array, data_lo, data_hi;
    uint32_t init_n, fini_n;
} g_nsos[NSO_MAX];
static uint64_t g_rtld_entry;
static int g_nso_n;

#ifdef SAR_GAME_GPU
uint64_t sar_main_text_address(uint64_t offset) {
    for (int i = 0; i < g_nso_n; ++i) {
        if (strcmp(g_nsos[i].name, "main") || offset >= g_nsos[i].size) continue;
        uint64_t address = g_nsos[i].base + offset;
        if (address >= g_nsos[i].text_lo && address < g_nsos[i].text_hi && rt_lookup(address)) return address;
    }
    return 0;
}
#endif


/* One process-wide slot, the way rtld fills each module's exported pointer
 * before any DT_INIT runs. The SDK stores LookupGlobalManual through it. */
#define LOADER_SLOT 0x7003100000ull

static void hle_lookup_auto(CPUState *ctx) {
    char name[80];
    void *p;
    memset(name, 0, sizeof name);
    p = ctx ? guest_ptr(ctx->x[0]) : NULL;
    if (p) {
        memcpy(name, p, sizeof name - 1);
    }
    host_log_sync("rtld", "LookupGlobalAuto '%s'", name);
    if (ctx) {
        ctx->x[0] = 0;
    }
}

static void rtld_write_export(uint8_t *img, size_t n, uint64_t base, const char *mod, const char *want,
                              uint64_t value) {
    uint64_t dyn = 0, bss_lo = 0, bss_hi = 0, strtab = 0, strsz = 0, symtab = 0, syment = 24, i, nsym;
    int wrote = 0;
    if (mod0_find(img, n, &dyn, &bss_lo, &bss_hi) != 0) {
        return;
    }
    if (!dyn_find(img, n, dyn, DT_SYMTAB, &symtab) || !dyn_find(img, n, dyn, DT_STRTAB, &strtab)) {
        return;
    }
    dyn_find(img, n, dyn, DT_STRSZ, &strsz);
    if (!dyn_find(img, n, dyn, DT_SYMENT, &syment) || syment < 24) {
        syment = 24;
    }
    if (strtab <= symtab) {
        return;
    }
    nsym = (strtab - symtab) / syment;
    for (i = 0; i < nsym; i++) {
        const uint8_t *ent;
        const char *name;
        uint16_t shndx;
        uint64_t symval;
        void *dst;
        if (symtab + (i + 1) * syment > n) {
            break;
        }
        ent = img + symtab + i * syment;
        shndx = (uint16_t)(ent[6] | (ent[7] << 8));
        if (shndx == 0) {
            continue;
        }
        name = sym_name(img, n, strtab, strsz, rd_u32(ent));
        if (!name || strcmp(name, want) != 0) {
            continue;
        }
        symval = rd_u64(ent + 8);
        dst = guest_ptr(base + symval);
        if (!dst) {
            host_log_sync("rtld", "slot %s %s+0x%llx unmapped", want, mod, (unsigned long long)symval);
            continue;
        }
        memcpy(dst, &value, 8);
        wrote = 1;
        host_log_sync("rtld", "slot %s %s+0x%llx = 0x%llx", want, mod, (unsigned long long)symval,
                      (unsigned long long)value);
    }
    (void)wrote;
}

static void rtld_publish_slots(void) {
    uint64_t fn = LOADER_SLOT + 0x800;
    RecompFn lookup = hle_lookup_auto;
    uint8_t *page;
    uint64_t list;
    int i;
    static const struct {
        const char *name;
        uint64_t value;
    } slots[] = {
        {"_ZN2nn2ro6detail36g_pLookupGlobalManualFunctionPointerE", LOADER_SLOT},
        {"_ZN2nn2ro6detail34g_pLookupGlobalAutoFunctionPointerE", LOADER_SLOT + 0x800},
        {"_ZN2nn2ro6detail15g_pAutoLoadListE", LOADER_SLOT + 0x10},
        {"_ZN2nn2ro6detail17g_pManualLoadListE", LOADER_SLOT + 0x20},
        {"_ZN2nn2ro6detail14g_pRoDebugFlagE", LOADER_SLOT + 0x30},
    };
    if (guest_commit(LOADER_SLOT, 0x1000) != 0) {
        host_log_sync("rtld", "lookup slot page commit failed");
        return;
    }
    guest_set_region(LOADER_SLOT, 0x1000, 1, 4, 1, 3, 0, 0);
    page = guest_ptr(LOADER_SLOT);
    if (!page) {
        return;
    }
    memset(page, 0, 0x1000);
    list = LOADER_SLOT + 0x10;
    memcpy(page + 0x10, &list, 8);
    memcpy(page + 0x18, &list, 8);
    list = LOADER_SLOT + 0x20;
    memcpy(page + 0x20, &list, 8);
    memcpy(page + 0x28, &list, 8);
    if (!rt_lookup(fn)) {
        rt_register_functions(&fn, &lookup, 1);
    }
    for (i = 0; i < g_nso_n; i++) {
        uint8_t *img = guest_ptr(g_nsos[i].base);
        size_t s;
        if (!img) {
            continue;
        }
        for (s = 0; s < sizeof slots / sizeof slots[0]; s++) {
            rtld_write_export(img, g_nsos[i].size, g_nsos[i].base, g_nsos[i].name, slots[s].name, slots[s].value);
        }
    }
    host_log_sync("rtld", "lookup slots at 0x%llx manual=0x%llx auto=%p", (unsigned long long)LOADER_SLOT,
                  (unsigned long long)LOADER_SLOT, (void *)lookup);
}

static uint64_t nso_finish_relocs(int apply) {
    static const char start_name[] = "_ZN2nn4init5StartEmmPFvvES2_S2_";
    uint64_t start = 0;
    int i;
    exp_reset();
    host_log_sync("guest", "reloc pass modules=%d", g_nso_n);
    for (i = 0; i < g_nso_n; i++) {
        uint8_t *img = guest_ptr(g_nsos[i].base);
        if (!img) {
            host_log_sync("guest", "reloc %s image missing", g_nsos[i].name);
            continue;
        }
        nso_collect_exports(img, g_nsos[i].size, g_nsos[i].base);
    }
    if (!exp_get(start_name, &start) && g_nso_n) {
        host_log_sync("guest", "nn::init::Start missing from dynsym");
    }
    if (apply) {
        for (i = 0; i < g_nso_n; i++) {
            uint8_t *img = guest_ptr(g_nsos[i].base);
            if (!img) {
                continue;
            }
            nso_relocate_image(img, g_nsos[i].size, g_nsos[i].base, g_nsos[i].name);
        }
        rtld_publish_slots();
    } else {
        host_log_sync("guest", "nso reloc skipped; rtld applies each image once");
    }
    if (start) {
        host_log_sync("guest", "nn::init::Start guest=0x%llx", (unsigned long long)start);
    }
    import_publish();
    return start;
}

static int nso_load_one(const char *path, const char *name, uint64_t base) {
    FILE *fp;
    long sz;
    uint8_t *file = NULL;
    uint8_t *img = NULL;
    uint32_t flags;
    uint32_t mem_off[3];
    uint32_t size[3];
    uint32_t extra[3];
    uint32_t file_off[3];
    uint32_t csize[3];
    size_t img_n;
    int i;
    int rc = -1;
    fp = fopen(path, "rb");
    if (!fp) {
        host_log_sync("guest", "nso missing %s", path);
        return -1;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return -1;
    }
    sz = ftell(fp);
    rewind(fp);
    if (sz < 0x100 || sz > (256L << 20)) {
        host_log_sync("guest", "nso %s size %ld skipped", path, sz);
        fclose(fp);
        return -1;
    }
    file = malloc((size_t)sz);
    if (!file || fread(file, 1, (size_t)sz, fp) != (size_t)sz || memcmp(file, "NSO0", 4) != 0) {
        host_log_sync("guest", "nso %s unreadable", path);
        free(file);
        fclose(fp);
        return -1;
    }
    fclose(fp);
    flags = (uint32_t)file[0x0c] | ((uint32_t)file[0x0d] << 8) | ((uint32_t)file[0x0e] << 16) |
            ((uint32_t)file[0x0f] << 24);
    for (i = 0; i < 3; i++) {
        const uint8_t *p = file + 0x10 + i * 0x10;
        file_off[i] = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        mem_off[i] = (uint32_t)p[4] | ((uint32_t)p[5] << 8) | ((uint32_t)p[6] << 16) | ((uint32_t)p[7] << 24);
        size[i] = (uint32_t)p[8] | ((uint32_t)p[9] << 8) | ((uint32_t)p[10] << 16) | ((uint32_t)p[11] << 24);
        extra[i] = (uint32_t)p[12] | ((uint32_t)p[13] << 8) | ((uint32_t)p[14] << 16) | ((uint32_t)p[15] << 24);
        p = file + 0x60 + i * 4;
        csize[i] = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }
    img_n = (size_t)mem_off[2] + size[2] + extra[2];
    img = calloc(1, img_n ? img_n : 1);
    if (!img) {
        free(file);
        return -1;
    }
    for (i = 0; i < 3; i++) {
        int compressed = (flags >> i) & 1;
        if ((uint64_t)file_off[i] + (compressed ? csize[i] : size[i]) > (uint64_t)sz) {
            host_log_sync("guest", "nso %s segment %d truncated", path, i);
            goto done;
        }
        if ((uint64_t)mem_off[i] + size[i] > img_n) {
            goto done;
        }
        if (compressed) {
            if (brps64_lz4_block(file + file_off[i], csize[i], img + mem_off[i], size[i]) != 0) {
                host_log_sync("guest", "nso %s segment %d lz4 failed", path, i);
                goto done;
            }
        } else if (size[i]) {
            memcpy(img + mem_off[i], file + file_off[i], size[i]);
        }
    }
    if (guest_commit(base, img_n) != 0 || !guest_ptr(base)) {
        host_log_sync("guest", "nso %s commit %zu failed", path, img_n);
        goto done;
    }
    memcpy(guest_ptr(base), img, img_n);
    host_log_sync("guest", "nso %s base=0x%llx bytes=%zu", path, (unsigned long long)base, img_n);
    {
        uint64_t text_lo = base + mem_off[0];
        uint64_t text_hi = base + (mem_off[1] > mem_off[0] ? mem_off[1] : mem_off[0] + size[0]);
        uint64_t ro_lo = base + mem_off[1];
        uint64_t ro_hi = base + mem_off[2];
        uint64_t data_lo = base + mem_off[2];
        uint64_t data_hi = base + (uint64_t)img_n;
        const char *mod = name ? name : "?";
        char label[24];
        if (text_hi < text_lo) {
            text_hi = text_lo;
        }
        if (ro_hi < ro_lo) {
            ro_hi = ro_lo;
        }
        if (data_hi < data_lo) {
            data_hi = data_lo;
        }
        if (text_hi > text_lo) {
            snprintf(label, sizeof label, "%s.text", mod);
            guest_set_region(text_lo, text_hi - text_lo, 1, 3, 1, 5, 0, 0);
            guest_label_region(text_lo, text_hi - text_lo, label);
            host_log_sync("guest", "seg %s text 0x%llx-0x%llx state=3 perm=5", mod,
                          (unsigned long long)text_lo, (unsigned long long)text_hi);
        }
        if (ro_hi > ro_lo) {
            snprintf(label, sizeof label, "%s.ro", mod);
            guest_set_region(ro_lo, ro_hi - ro_lo, 1, 3, 1, 1, 0, 0);
            guest_label_region(ro_lo, ro_hi - ro_lo, label);
            host_log_sync("guest", "seg %s ro 0x%llx-0x%llx state=3 perm=1", mod,
                          (unsigned long long)ro_lo, (unsigned long long)ro_hi);
        }
        if (data_hi > data_lo) {
            snprintf(label, sizeof label, "%s.data", mod);
            guest_set_region(data_lo, data_hi - data_lo, 1, 4, 1, 3, 0, 0);
            guest_label_region(data_lo, data_hi - data_lo, label);
            host_log_sync("guest", "seg %s data 0x%llx-0x%llx state=4 perm=3", mod,
                          (unsigned long long)data_lo, (unsigned long long)data_hi);
        }
    }
    if (g_nso_n < NSO_MAX) {
        uint64_t dyn = 0, bss_lo = 0, bss_hi = 0, init_off = 0, fini_off = 0;
        snprintf(g_nsos[g_nso_n].name, sizeof g_nsos[g_nso_n].name, "%s", name ? name : "?");
        g_nsos[g_nso_n].base = base;
        g_nsos[g_nso_n].size = img_n;
        g_nsos[g_nso_n].text_lo = base + mem_off[0];
        g_nsos[g_nso_n].text_hi = base + mem_off[0] + size[0];
        g_nsos[g_nso_n].data_lo = base + mem_off[2];
        g_nsos[g_nso_n].data_hi = base + (uint64_t)img_n;
        g_nsos[g_nso_n].init_va = 0;
        g_nsos[g_nso_n].fini_va = 0;
        g_nsos[g_nso_n].init_array = 0;
        g_nsos[g_nso_n].fini_array = 0;
        g_nsos[g_nso_n].init_n = 0;
        g_nsos[g_nso_n].fini_n = 0;
        if (mod0_find(img, img_n, &dyn, &bss_lo, &bss_hi) == 0) {
            uint64_t arr = 0, arrsz = 0;
            if (dyn_find(img, img_n, dyn, DT_INIT, &init_off) && init_off && init_off < img_n) {
                g_nsos[g_nso_n].init_va = base + init_off;
            }
            if (dyn_find(img, img_n, dyn, DT_FINI, &fini_off) && fini_off && fini_off < img_n) {
                g_nsos[g_nso_n].fini_va = base + fini_off;
            }
            if (dyn_find(img, img_n, dyn, DT_INIT_ARRAY, &arr) && arr < img_n &&
                dyn_find(img, img_n, dyn, DT_INIT_ARRAYSZ, &arrsz) && arrsz >= 8 && arrsz / 8 <= 4096) {
                g_nsos[g_nso_n].init_array = base + arr;
                g_nsos[g_nso_n].init_n = (uint32_t)(arrsz / 8);
            }
            if (dyn_find(img, img_n, dyn, DT_FINI_ARRAY, &arr) && arr < img_n &&
                dyn_find(img, img_n, dyn, DT_FINI_ARRAYSZ, &arrsz) && arrsz >= 8 && arrsz / 8 <= 4096) {
                g_nsos[g_nso_n].fini_array = base + arr;
                g_nsos[g_nso_n].fini_n = (uint32_t)(arrsz / 8);
            }
        }
        if (name && strcmp(name, "rtld") == 0) {
            g_rtld_entry = g_nsos[g_nso_n].text_lo;
        }
        host_log_sync("guest", "mod %s text=0x%llx init=0x%llx init_n=%u fini=0x%llx fini_n=%u",
                      g_nsos[g_nso_n].name, (unsigned long long)g_nsos[g_nso_n].text_lo,
                      (unsigned long long)g_nsos[g_nso_n].init_va, g_nsos[g_nso_n].init_n,
                      (unsigned long long)g_nsos[g_nso_n].fini_va, g_nsos[g_nso_n].fini_n);
        g_nso_n++;
    }
    rc = 0;
done:
    free(img);
    free(file);
    return rc;
}

static int g_entry_is_start;

#define RTLD_BASE 0x7100000000ull
#define START_X1 0x7100020000ull
#define START_X2 (RTLD_BASE + 0x1c64ull)
#define START_X3 (RTLD_BASE + 0x1460ull)
#define START_X4 (RTLD_BASE + 0x14e0ull)
#define RTLD_FLAG 0x7100010000ull

static int rtld_insn(uint64_t pc, uint32_t *w) {
    void *p = guest_ptr(pc);
    if (!p || !w) {
        return 0;
    }
    memcpy(w, p, 4);
    return 1;
}

static void rtld_fmt(uint64_t pc, uint32_t w, char *op, size_t cap) {
    if ((w & 0xfffffc1fu) == 0xd65f0000u) {
        snprintf(op, cap, "ret");
    } else if ((w & 0x9f000000u) == 0x10000000u) {
        unsigned rd = w & 31u;
        int64_t imm = (int64_t)((((w >> 5) & 0x7ffffu) << 2) | ((w >> 29) & 3u));
        imm = (imm << 43) >> 43;
        snprintf(op, cap, "adr x%u, 0x%llx", rd, (unsigned long long)(pc + (uint64_t)imm));
    } else if ((w & 0x9f000000u) == 0x90000000u) {
        unsigned rd = w & 31u;
        int64_t imm = (int64_t)((((w >> 5) & 0x7ffffu) << 2) | ((w >> 29) & 3u));
        imm = (imm << 43) >> 43;
        snprintf(op, cap, "adrp x%u, 0x%llx", rd,
                 (unsigned long long)((pc & ~0xfffull) + ((uint64_t)imm << 12)));
    } else if ((w & 0xff800000u) == 0x91000000u) {
        unsigned imm = (w >> 10) & 0xfffu;
        if (((w >> 22) & 3u) == 1u) {
            imm <<= 12;
        }
        snprintf(op, cap, "add x%u, x%u, #%u", w & 31u, (w >> 5) & 31u, imm);
    } else if ((w & 0xff800000u) == 0x52800000u || (w & 0xff800000u) == 0xd2800000u) {
        unsigned hw = (w >> 21) & 3u;
        unsigned long long imm = (unsigned long long)((w >> 5) & 0xffffu) << (hw * 16u);
        snprintf(op, cap, "mov %s%u, #%llu", (w & 0x80000000u) ? "x" : "w", w & 31u, imm);
    } else if ((w & 0xffc00000u) == 0x39000000u || (w & 0xffc00000u) == 0x79000000u ||
               (w & 0xffc00000u) == 0xb9000000u || (w & 0xffc00000u) == 0xf9000000u) {
        unsigned imm = (w >> 10) & 0xfffu;
        const char *mn = "strb";
        if ((w & 0xffc00000u) == 0x79000000u) {
            imm <<= 1;
            mn = "strh";
        } else if ((w & 0xffc00000u) == 0xb9000000u) {
            imm <<= 2;
            mn = "str";
        } else if ((w & 0xffc00000u) == 0xf9000000u) {
            imm <<= 3;
            mn = "str";
        }
        snprintf(op, cap, "%s %s%u, [x%u, #%u]", mn, (w & 0xffc00000u) == 0xf9000000u ? "x" : "w", w & 31u,
                 (w >> 5) & 31u, imm);
    } else if ((w >> 26) == 0x25u) {
        int32_t imm = (int32_t)(w << 6) >> 6;
        snprintf(op, cap, "bl 0x%llx", (unsigned long long)(pc + ((int64_t)imm << 2)));
    } else if ((w >> 26) == 0x05u) {
        int32_t imm = (int32_t)(w << 6) >> 6;
        snprintf(op, cap, "b 0x%llx", (unsigned long long)(pc + ((int64_t)imm << 2)));
    } else if ((w & 0xfffffc1fu) == 0xd63f0000u) {
        snprintf(op, cap, "blr x%u", (w >> 5) & 31u);
    } else {
        snprintf(op, cap, ".word 0x%08x", w);
    }
}

/* Logged cross-check only. +0x1c64 is ADR (byte offset from PC), not ADRP. */
static int rtld_find_flag(uint64_t pc, uint64_t *addr, int *sz, int depth) {
    uint64_t reg[32];
    uint8_t known[32];
    uint8_t is_one[32];
    uint64_t fallback = 0;
    int fallback_sz = 1;
    int saw = 0;
    int i;
    memset(known, 0, sizeof known);
    memset(is_one, 0, sizeof is_one);
    for (i = 0; i < 32; i++) {
        uint32_t w = 0;
        unsigned rd, rn, imm;
        if (!rtld_insn(pc, &w)) {
            break;
        }
        if ((w & 0xfffffc1fu) == 0xd65f0000u) {
            break;
        }
        if ((w & 0x9f000000u) == 0x10000000u) {
            int64_t imm = (int64_t)((((w >> 5) & 0x7ffffu) << 2) | ((w >> 29) & 3u));
            rd = w & 31u;
            imm = (imm << 43) >> 43;
            reg[rd] = pc + (uint64_t)imm;
            known[rd] = 1;
            is_one[rd] = 0;
        } else if ((w & 0x9f000000u) == 0x90000000u) {
            int64_t page = (int64_t)((((w >> 5) & 0x7ffffu) << 2) | ((w >> 29) & 3u));
            rd = w & 31u;
            page = (page << 43) >> 43;
            reg[rd] = (pc & ~0xfffull) + ((uint64_t)page << 12);
            known[rd] = 1;
            is_one[rd] = 0;
        } else if ((w & 0xff800000u) == 0x91000000u) {
            rd = w & 31u;
            rn = (w >> 5) & 31u;
            imm = (w >> 10) & 0xfffu;
            if (((w >> 22) & 3u) == 1u) {
                imm <<= 12;
            }
            if (known[rn]) {
                reg[rd] = reg[rn] + imm;
                known[rd] = 1;
                is_one[rd] = 0;
            }
        } else if ((w & 0xff800000u) == 0x52800000u || (w & 0xff800000u) == 0xd2800000u) {
            unsigned hw = (w >> 21) & 3u;
            rd = w & 31u;
            reg[rd] = (uint64_t)((w >> 5) & 0xffffu) << (hw * 16u);
            known[rd] = 1;
            is_one[rd] = reg[rd] == 1;
        } else if ((w & 0xffc00000u) == 0x39000000u || (w & 0xffc00000u) == 0x79000000u ||
                   (w & 0xffc00000u) == 0xb9000000u || (w & 0xffc00000u) == 0xf9000000u ||
                   (w & 0xffe00c00u) == 0x38000000u || (w & 0xffe00c00u) == 0x78000000u ||
                   (w & 0xffe00c00u) == 0xb8000000u || (w & 0xffe00c00u) == 0xf8000000u) {
            int bytes = 1;
            uint64_t at;
            int unscaled = (w & 0xffc00000u) != 0x39000000u && (w & 0xffc00000u) != 0x79000000u &&
                           (w & 0xffc00000u) != 0xb9000000u && (w & 0xffc00000u) != 0xf9000000u;
            rn = (w >> 5) & 31u;
            if (!known[rn]) {
                pc += 4;
                continue;
            }
            if (unscaled) {
                int32_t imm9 = (int32_t)((w >> 12) & 0x1ffu);
                imm9 = (imm9 << 23) >> 23;
                at = reg[rn] + (int64_t)imm9;
                if ((w & 0xffe00c00u) == 0x78000000u) {
                    bytes = 2;
                } else if ((w & 0xffe00c00u) == 0xb8000000u) {
                    bytes = 4;
                } else if ((w & 0xffe00c00u) == 0xf8000000u) {
                    bytes = 8;
                }
            } else {
                imm = (w >> 10) & 0xfffu;
                at = reg[rn] + imm;
                if ((w & 0xffc00000u) == 0x79000000u) {
                    at = reg[rn] + ((uint64_t)imm << 1);
                    bytes = 2;
                } else if ((w & 0xffc00000u) == 0xb9000000u) {
                    at = reg[rn] + ((uint64_t)imm << 2);
                    bytes = 4;
                } else if ((w & 0xffc00000u) == 0xf9000000u) {
                    at = reg[rn] + ((uint64_t)imm << 3);
                    bytes = 8;
                }
            }
            if ((w & 31u) != 31u && is_one[w & 31u]) {
                *addr = at;
                *sz = bytes;
                return 1;
            }
            if (!saw) {
                fallback = at;
                fallback_sz = bytes;
                saw = 1;
            }
        } else if (depth == 0 && (w >> 26) == 0x25u) {
            int32_t imm26 = (int32_t)(w << 6) >> 6;
            uint64_t dest = pc + ((uint64_t)(int64_t)imm26 << 2);
            if (dest >= RTLD_BASE && dest < START_X1 && rtld_find_flag(dest, addr, sz, 1)) {
                return 1;
            }
        }
        pc += 4;
    }
    if (saw) {
        *addr = fallback;
        *sz = fallback_sz;
        return 1;
    }
    return 0;
}

static void rtld_write_flag(uint64_t addr, int sz) {
    uint64_t page = addr & ~0xfffull;
    uint64_t qa = 0, qs = 0;
    uint32_t st = 0, perm = 0, attr = 0;
    void *p;
    if (guest_query(addr, &qa, &qs, &st, &perm, &attr) != 0 || st == 0) {
        if (guest_commit(addr, 4) != 0) {
            host_log_sync("rtld", "cb1 flag page commit failed");
            return;
        }
        perm = 0;
    }
    if ((perm & 2u) == 0 && guest_set_region(page, 0x1000, 1, 4, 1, 3, 0, 0) != 0) {
        host_log_sync("rtld", "cb1 flag page 0x%llx not split to RW", (unsigned long long)page);
    }
    p = guest_ptr(addr);
    if (!p) {
        host_log_sync("rtld", "cb1 flag 0x%llx unmapped", (unsigned long long)addr);
        return;
    }
    if (sz >= 8) {
        uint64_t one = 1;
        memcpy(p, &one, 8);
    } else if (sz == 4) {
        uint32_t one = 1;
        memcpy(p, &one, 4);
    } else if (sz == 2) {
        uint16_t one = 1;
        memcpy(p, &one, 2);
    } else {
        uint8_t one = 1;
        memcpy(p, &one, 1);
    }
    host_log_sync("rtld", "cb1 flag set addr=0x%llx size=%d", (unsigned long long)addr, sz);
}

static void rtld_call_hook(CPUState *ctx, const char *which, const char *name, uint64_t va) {
    host_log_sync("rtld", "%s %s 0x%llx", which, name, (unsigned long long)va);
    if (!rt_lookup(va)) {
        host_log_sync("rtld", "%s %s 0x%llx not lifted", which, name, (unsigned long long)va);
        return;
    }
    rt_call(ctx, va);
}

static void rtld_walk_list(CPUState *ctx, int fini) {
    int i;
    const char *which = fini ? "cb3 fini" : "cb2 init";
    /* rtld inserts each module at the front, so init is sdk, subsdk3..0, main.
     * Fini walks that backwards: main first, sdk last. DT_INIT is called once. */
    for (i = fini ? 0 : g_nso_n - 1; fini ? i < g_nso_n : i >= 0; i += fini ? 1 : -1) {
        uint64_t va = fini ? g_nsos[i].fini_va : g_nsos[i].init_va;
        if (!va || strcmp(g_nsos[i].name, "rtld") == 0) {
            continue;
        }
        rtld_call_hook(ctx, which, g_nsos[i].name, va);
    }
}

/* HLE of the three rtld callbacks. rtld itself was not lifted. nnMain is Start's next instruction. */
static void hle_rtld_1c64(CPUState *ctx) {
    uint64_t decoded = 0;
    int sz = 0;
    (void)ctx;
    if (rtld_find_flag(START_X2, &decoded, &sz, 0)) {
        host_log_sync("rtld", "flag cross-check 0x%llx size=%d %s", (unsigned long long)decoded, sz,
                      (decoded == RTLD_FLAG && sz == 4) ? "ok" : "mismatch");
    } else {
        host_log_sync("rtld", "flag cross-check not decoded");
    }
    rtld_write_flag(RTLD_FLAG, 4);
}

static void hle_rtld_1460(CPUState *ctx) {
    rtld_walk_list(ctx, 0);
    host_log_sync("rtld", "cb2 done");
}

static void hle_rtld_14e0(CPUState *ctx) {
    rtld_walk_list(ctx, 1);
    host_log_sync("rtld", "cb3 done");
}

static void rtld_disasm(uint64_t start) {
    uint64_t pc = start;
    int i;
    host_log_sync("rtld", "disasm +0x%llx", (unsigned long long)(start - RTLD_BASE));
    for (i = 0; i < 16; i++) {
        uint32_t w = 0;
        char op[80];
        if (!rtld_insn(pc, &w)) {
            host_log_sync("rtld", "  unmapped");
            return;
        }
        rtld_fmt(pc, w, op, sizeof op);
        host_log_sync("rtld", "  +0x%x %s", i * 4, op);
        if ((w & 0xfffffc1fu) == 0xd65f0000u) {
            break;
        }
        pc += 4;
    }
    if (start == START_X2) {
        uint64_t flag = 0;
        int flag_sz = 0;
        if (rtld_find_flag(start, &flag, &flag_sz, 0)) {
            host_log_sync("rtld", "flag cross-check 0x%llx size=%d %s", (unsigned long long)flag, flag_sz,
                          (flag == RTLD_FLAG && flag_sz == 4) ? "ok" : "mismatch");
        } else {
            host_log_sync("rtld", "flag cross-check not decoded");
        }
    }
}

static void *guest_thread(void *arg) {
    static const struct {
        const char *name;
        uint64_t base;
    } mods[] = {
        {"rtld", 0x7100000000ull},
        {"main", 0x7104000000ull},
        {"subsdk0", 0x7120000000ull},
        {"subsdk1", 0x7122000000ull},
        {"subsdk2", 0x7126000000ull},
        {"subsdk3", 0x7130000000ull},
        {"sdk", 0x7140000000ull},
    };
    CPUState ctx;
    RecompFn fn;
    char path[576];
    const char *root = host_build_root();
    size_t i;
    uint64_t start = 0;
    (void)arg;
    host_log_sync("guest", "thread start registered=%zu", rt_registered_count());
    g_nso_n = 0;
    const size_t module_count=sizeof mods / sizeof mods[0];
    sar_boot_progress(SAR_BOOT_MODULES,0,module_count);
    for (i = 0; i < module_count; i++) {
        snprintf(path, sizeof path, "%s/game/exefs/%s", root ? root : "", mods[i].name);
        nso_load_one(path, mods[i].name, mods[i].base);
        sar_boot_progress(SAR_BOOT_MODULES,i+1,module_count);
    }
    sar_boot_progress(SAR_BOOT_BIND,0,0);
    start = nso_finish_relocs(1);
    /* Renderer bindings resolve names from this module pass before it is released. */
    int exports_ready = 1;
#ifdef SAR_GAME_GPU
    if (guest_memory_fixed()) {
        exports_ready = sar_graphics_install();
        if (exports_ready) hid_install_controller_services();
    }
#endif
    exp_free();
    if (!exports_ready) { sar_boot_progress(SAR_BOOT_ERROR,0,0);return NULL; }
    sar_boot_progress(SAR_BOOT_ENGINE,0,0);
    if (start) {
        g_entry_is_start = 1;
    }
    if (!start) {
        if (rt_lookup(0x7100000000ull)) {
            start = 0x7100000000ull;
        } else if (rt_lookup(0x7104000000ull)) {
            start = 0x7104000000ull;
        }
        host_log_sync("guest", "entry fallback 0x%llx", (unsigned long long)start);
    }
    if (!start) {
        host_log_sync("guest", "no entry; dispatch has %zu functions", rt_registered_count());
        return NULL;
    }
    memset(&ctx, 0, sizeof ctx);
    if (guest_commit(GUEST_STACK_REGION_BASE, GUEST_THREAD_STACK_SIZE) != 0) {
        host_log_sync("guest", "stack commit failed");
        return NULL;
    }
    ctx.sp = GUEST_STACK_REGION_BASE + GUEST_THREAD_STACK_SIZE - 16ull;
    guest_set_region(GUEST_STACK_REGION_BASE, GUEST_THREAD_STACK_SIZE, 1, 11, 1, 3, 0, 0);
    host_log_sync("guest", "stack region 0x%llx size 0x%llx committed 0x%llx-0x%llx",
                  (unsigned long long)GUEST_STACK_REGION_BASE, (unsigned long long)GUEST_STACK_REGION_SIZE,
                  (unsigned long long)GUEST_STACK_REGION_BASE,
                  (unsigned long long)(GUEST_STACK_REGION_BASE + GUEST_THREAD_STACK_SIZE));
    if (guest_commit(GUEST_USER_EXC_CTX, 0x1000) == 0) {
        guest_set_region(GUEST_USER_EXC_CTX, 0x1000, 1, 12, 1, 3, 0, 0);
    }
    tls_commit();
    guest_tls_attach(&ctx, 1);
    ctx.x[0] = svc_create_main_thread();
    /* rtld+0x88 calls Start(x0=handle, x1=just past rtld, x2=+0x1c64, x3=+0x1460, x4=+0x14e0).
     * Those three functions were never lifted, so the shell supplies HLE at the same addresses. */
    {
        static const uint64_t cb_at[] = {START_X2, START_X3, START_X4};
        static const RecompFn cb_fn[] = {hle_rtld_1c64, hle_rtld_1460, hle_rtld_14e0};
        uint64_t missing_at[3];
        RecompFn missing_fn[3];
        size_t n = 0;
        size_t i;
        for (i = 0; i < 3; i++) {
            if (rt_lookup(cb_at[i])) {
                continue;
            }
            missing_at[n] = cb_at[i];
            missing_fn[n] = cb_fn[i];
            n++;
        }
        if (n) {
            rt_register_functions(missing_at, missing_fn, n);
        }
    }
    ctx.x[1] = START_X1;
    ctx.x[2] = START_X2;
    ctx.x[3] = START_X3;
    ctx.x[4] = START_X4;
    rtld_disasm(START_X2);
    rtld_disasm(START_X3);
    rtld_disasm(START_X4);
    fn = rt_lookup(start);
    if (g_rtld_entry && !rt_lookup(g_rtld_entry)) {
        host_log_sync("guest", "rtld entry 0x%llx is not in guest.elf; callbacks are HLE",
                      (unsigned long long)g_rtld_entry);
    }
    host_log_sync("guest", "Start ptr x2=%p x3=%p x4=%p nnMain=0x%llx", (void *)rt_lookup(ctx.x[2]),
                  (void *)rt_lookup(ctx.x[3]), (void *)rt_lookup(ctx.x[4]), (unsigned long long)g_nnmain);
    cpu_state_require(&ctx);
    host_log_sync("guest",
                  "entry call 0x%llx x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx x4=0x%llx fn=%p sp=0x%llx state=%p start=%d",
                  (unsigned long long)start, (unsigned long long)ctx.x[0], (unsigned long long)ctx.x[1],
                  (unsigned long long)ctx.x[2], (unsigned long long)ctx.x[3], (unsigned long long)ctx.x[4],
                  (void *)fn, (unsigned long long)ctx.sp, (void *)&ctx, g_entry_is_start);
    if (!fn) {
        return NULL;
    }
    rt_dispatch_finalize();
    fn(&ctx);
    host_log_sync("guest", "entry returned x0=0x%llx", (unsigned long long)ctx.x[0]);
    return NULL;
}

void guest_start(void) {
    pthread_t thread;
    pthread_attr_t attr;
    if (!g_blob_ok) {
        host_log_sync("guest", "start skipped (no blob)");
        return;
    }
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u << 20);
    if (pthread_create(&thread, &attr, guest_thread, NULL) != 0) {
        host_log_sync("guest", "thread create failed");
        pthread_attr_destroy(&attr);
        return;
    }
    pthread_detach(thread);
    pthread_attr_destroy(&attr);
    host_log_sync("guest", "thread launched");
}

int nso_reloc_selftest(void) {
    uint8_t img[0x1E0];
    const uint64_t base = 0x7100000000ull;
    uint64_t foo = 0;
    memset(img, 0, sizeof img);
    wr_u64(img + 4, 0x10);
    memcpy(img + 0x10, "MOD0", 4);
    wr_u64(img + 0x14, 0x20);
    wr_u64(img + 0x18, 0x1B0);
    wr_u64(img + 0x1C, 0x1C0);
    wr_u64(img + 0x30, DT_STRTAB);
    wr_u64(img + 0x38, 0x108);
    wr_u64(img + 0x40, DT_STRSZ);
    wr_u64(img + 0x48, 32);
    wr_u64(img + 0x50, DT_SYMTAB);
    wr_u64(img + 0x58, 0xC0);
    wr_u64(img + 0x60, DT_SYMENT);
    wr_u64(img + 0x68, 24);
    wr_u64(img + 0x70, DT_RELA);
    wr_u64(img + 0x78, 0x120);
    wr_u64(img + 0x80, DT_RELASZ);
    wr_u64(img + 0x88, 96);
    wr_u64(img + 0x90, DT_RELR);
    wr_u64(img + 0x98, 0x180);
    wr_u64(img + 0xA0, DT_RELRSZ);
    wr_u64(img + 0xA8, 16);
    wr_u64(img + 0xC0, 1);
    img[0xC4] = 0x12;
    img[0xC6] = 1;
    wr_u64(img + 0xC8, 0x20);
    wr_u64(img + 0xD8, 5);
    img[0xDC] = 0x10;
    wr_u64(img + 0xF0, 9);
    img[0xF4] = 0x10;
    memcpy(img + 0x109, "foo", 3);
    memcpy(img + 0x10D, "bar", 3);
    memcpy(img + 0x111, "missing", 7);
    wr_u64(img + 0x120, 0x190);
    wr_u64(img + 0x128, R_AARCH64_RELATIVE);
    wr_u64(img + 0x130, 0x111);
    wr_u64(img + 0x138, 0x198);
    wr_u64(img + 0x140, R_AARCH64_GLOB_DAT);
    wr_u64(img + 0x148, 4);
    wr_u64(img + 0x150, 0x1A0);
    wr_u64(img + 0x158, R_AARCH64_JUMP_SLOT | (1ull << 32));
    wr_u64(img + 0x168, 0x1A8);
    wr_u64(img + 0x170, R_AARCH64_JUMP_SLOT | (2ull << 32));
    wr_u64(img + 0x180, 0x1B0);
    wr_u64(img + 0x188, 3);
    wr_u64(img + 0x1B0, 5);
    wr_u64(img + 0x1B8, 7);
    memset(img + 0x1C0, 0xAB, 16);
    exp_reset();
    nso_collect_exports(img, sizeof img, base);
    if (!exp_get("foo", &foo) || foo != base + 0x20) {
        exp_reset();
        return 1;
    }
    exp_put("bar", 0x7140001000ull);
    nso_relocate_image(img, sizeof img, base, "selftest");
    if (rd_u64(img + 0x190) != base + 0x111 || rd_u64(img + 0x198) != base + 0x24 ||
        rd_u64(img + 0x1A0) != 0x7140001000ull || rd_u64(img + 0x1A8) != NSO_IMPORT_BASE ||
        rd_u64(img + 0x1B0) != base + 5 || rd_u64(img + 0x1B8) != base + 7 || img[0x1C0] != 0 ||
        img[0x1CF] != 0) {
        exp_reset();
        return 2;
    }
    exp_reset();
    return 0;
}
