#ifdef HOST_BUILD
#define _GNU_SOURCE
#endif
#include "ps5host_internal.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define SYM_MAX 20000
#define SYM_NAME 96
/* A PC more than this far below the previous symbol is a hole, not that function. */
#define SYM_MAX_DELTA 0x40000ull

struct sym {
    uint64_t addr;
    char name[SYM_NAME];
};

static struct sym g_syms[SYM_MAX];
static int g_sym_n;
static uint64_t g_bias;
static stack_t g_alt;
static unsigned char g_alt_mem[64 * 1024];
static volatile sig_atomic_t g_crashing;
static __thread sigjmp_buf t_jmp;
static __thread int t_jmp_ready;
void (*host_rip_describe)(uint64_t rip, char *out, size_t cap);
void (*host_fault_describe)(uint64_t addr, char *out, size_t cap);

struct regs {
    uint64_t rip, rsp, rbp, rflags;
    uint64_t rax, rbx, rcx, rdx, rsi, rdi;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
};

static void load_symbols(void) {
    char path[576];
    FILE *fp;
    char line[256];
    const char *root = host_data_root();
    g_sym_n = 0;
    if (!root || !root[0]) {
        return;
    }
    snprintf(path, sizeof path, "%s/symbols.txt", root);
    fp = fopen(path, "r");
    if (!fp) {
        snprintf(path, sizeof path, "/app0/symbols.txt");
        fp = fopen(path, "r");
    }
    if (!fp) {
        return;
    }
    while (g_sym_n < SYM_MAX && fgets(line, sizeof line, fp)) {
        unsigned long long addr = 0;
        char name[SYM_NAME];
        if (sscanf(line, "%llx %95s", &addr, name) == 2 && addr != 0) {
            g_syms[g_sym_n].addr = (uint64_t)addr;
            snprintf(g_syms[g_sym_n].name, SYM_NAME, "%s", name);
            g_sym_n++;
        }
    }
    fclose(fp);
}

/* symbols.txt holds llvm-nm addresses from the PIE image. The PS5 loader
 * slides that image, so a raw RIP lands inside an unrelated RADV function
 * (the first console crash labeled runtime_boot as vk_video_encode_h265_vps).
 * sar_sym_anchor measures the slide. Lookup uses the unslid address only. */
void sar_sym_anchor(void) {}

static int sym_at(uint64_t addr, const char **name, uint64_t *delta) {
    int lo = 0;
    int hi = g_sym_n;
    int best = -1;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (g_syms[mid].addr <= addr) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (best < 0) {
        return 0;
    }
    if (addr - g_syms[best].addr > SYM_MAX_DELTA) {
        return 0;
    }
    *name = g_syms[best].name;
    *delta = addr - g_syms[best].addr;
    return 1;
}

static void sym_format(uint64_t addr, char *out, size_t cap) {
    const char *name = NULL;
    uint64_t delta = 0;
    uint64_t file_addr = addr;
    if (g_bias && addr >= g_bias) {
        file_addr = addr - g_bias;
    }
    if (!sym_at(file_addr, &name, &delta)) {
        out[0] = '\0';
        return;
    }
    snprintf(out, cap, "%s+0x%llx", name, (unsigned long long)delta);
}

static void calibrate_bias(void) {
    uint64_t dl = g_bias;
    int i;
    for (i = 0; i < g_sym_n; i++) {
        if (strcmp(g_syms[i].name, "sar_sym_anchor") == 0) {
            uint64_t runtime = (uint64_t)(uintptr_t)&sar_sym_anchor;
            g_bias = runtime >= g_syms[i].addr ? runtime - g_syms[i].addr : 0;
            host_log("sym", "anchor file=0x%llx runtime=0x%llx bias=0x%llx dladdr=0x%llx count=%d",
                     (unsigned long long)g_syms[i].addr, (unsigned long long)runtime,
                     (unsigned long long)g_bias, (unsigned long long)dl, g_sym_n);
            return;
        }
    }
    host_log("sym", "anchor missing from symbols.txt bias=0x%llx count=%d",
             (unsigned long long)g_bias, g_sym_n);
}

static void fill_regs(struct regs *r, ucontext_t *uc) {
    memset(r, 0, sizeof *r);
#ifdef HOST_BUILD
    r->rip = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
    r->rsp = (uint64_t)uc->uc_mcontext.gregs[REG_RSP];
    r->rbp = (uint64_t)uc->uc_mcontext.gregs[REG_RBP];
    r->rflags = (uint64_t)uc->uc_mcontext.gregs[REG_EFL];
    r->rax = (uint64_t)uc->uc_mcontext.gregs[REG_RAX];
    r->rbx = (uint64_t)uc->uc_mcontext.gregs[REG_RBX];
    r->rcx = (uint64_t)uc->uc_mcontext.gregs[REG_RCX];
    r->rdx = (uint64_t)uc->uc_mcontext.gregs[REG_RDX];
    r->rsi = (uint64_t)uc->uc_mcontext.gregs[REG_RSI];
    r->rdi = (uint64_t)uc->uc_mcontext.gregs[REG_RDI];
    r->r8 = (uint64_t)uc->uc_mcontext.gregs[REG_R8];
    r->r9 = (uint64_t)uc->uc_mcontext.gregs[REG_R9];
    r->r10 = (uint64_t)uc->uc_mcontext.gregs[REG_R10];
    r->r11 = (uint64_t)uc->uc_mcontext.gregs[REG_R11];
    r->r12 = (uint64_t)uc->uc_mcontext.gregs[REG_R12];
    r->r13 = (uint64_t)uc->uc_mcontext.gregs[REG_R13];
    r->r14 = (uint64_t)uc->uc_mcontext.gregs[REG_R14];
    r->r15 = (uint64_t)uc->uc_mcontext.gregs[REG_R15];
#else
    mcontext_t *mc = &uc->uc_mcontext;
    r->rip = (uint64_t)mc->mc_rip;
    r->rsp = (uint64_t)mc->mc_rsp;
    r->rbp = (uint64_t)mc->mc_rbp;
    r->rflags = (uint64_t)mc->mc_rflags;
    r->rax = (uint64_t)mc->mc_rax;
    r->rbx = (uint64_t)mc->mc_rbx;
    r->rcx = (uint64_t)mc->mc_rcx;
    r->rdx = (uint64_t)mc->mc_rdx;
    r->rsi = (uint64_t)mc->mc_rsi;
    r->rdi = (uint64_t)mc->mc_rdi;
    r->r8 = (uint64_t)mc->mc_r8;
    r->r9 = (uint64_t)mc->mc_r9;
    r->r10 = (uint64_t)mc->mc_r10;
    r->r11 = (uint64_t)mc->mc_r11;
    r->r12 = (uint64_t)mc->mc_r12;
    r->r13 = (uint64_t)mc->mc_r13;
    r->r14 = (uint64_t)mc->mc_r14;
    r->r15 = (uint64_t)mc->mc_r15;
#endif
}

struct out {
    int fd;
    char buf[1024];
    size_t n;
};

static void out_flush(struct out *o) {
    if (o->fd >= 0 && o->n) {
        if (write(o->fd, o->buf, o->n) < 0) {
            /* The dump is best-effort once we are inside the handler. */
        }
        o->n = 0;
    }
}

static void out_add(struct out *o, const char *s) {
    size_t n = strlen(s);
    if (o->n + n >= sizeof o->buf) {
        out_flush(o);
    }
    if (n >= sizeof o->buf) {
        if (write(o->fd, s, n) < 0) {
            return;
        }
        return;
    }
    memcpy(o->buf + o->n, s, n);
    o->n += n;
}

static void out_hex(struct out *o, const char *label, uint64_t v) {
    char line[96];
    snprintf(line, sizeof line, "%s0x%llx\n", label, (unsigned long long)v);
    out_add(o, line);
}

static int stack_ptr_ok(uint64_t rsp, uint64_t p) {
    if (p < rsp || (p & 7u)) {
        return 0;
    }
    if (p - rsp > (8u << 20)) {
        return 0;
    }
    return 1;
}

static void on_signal(int sig, siginfo_t *info, void *uctx) {
    ucontext_t *uc = (ucontext_t *)uctx;
    struct regs regs;
    struct out o;
    char path[576];
    const char *root;
    uint32_t end;
    uint32_t begin;
    uint32_t i;
    int fd;
    if (t_jmp_ready) {
        t_jmp_ready = 0;
        siglongjmp(t_jmp, 1);
    }
    if (g_crashing) {
        _exit(127);
    }
    g_crashing = 1;
    root = host_data_root();
    if (!root || !root[0]) {
        root = SAR_DATA_DEFAULT;
    }
    snprintf(path, sizeof path, "%s/logs/crash-%d.log", root, (int)getpid());
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    memset(&o, 0, sizeof o);
    o.fd = fd;
    out_add(&o, "sar-ps5 crash\n");
    out_hex(&o, "sym_bias=", g_bias);
    {
        char line[128];
        snprintf(line, sizeof line, "signal=%d code=%d\n", sig, info ? info->si_code : 0);
        out_add(&o, line);
    }
    if (info && info->si_code > 0 && info->si_addr) {
        uint64_t fault = (uint64_t)(uintptr_t)info->si_addr;
        out_hex(&o, "fault_addr=", fault);
        if (host_fault_describe) {
            char where[160];
            where[0] = '\0';
            host_fault_describe(fault, where, sizeof where);
            if (where[0]) {
                out_add(&o, "fault_region=");
                out_add(&o, where);
                out_add(&o, "\n");
            }
        }
    }
    if (uc) {
        char symbuf[SYM_NAME + 32];
        fill_regs(&regs, uc);
        out_hex(&o, "rip=", regs.rip);
        sym_format(regs.rip, symbuf, sizeof symbuf);
        if (symbuf[0]) {
            out_add(&o, "rip_sym=");
            out_add(&o, symbuf);
            out_add(&o, "\n");
        }
        out_hex(&o, "rsp=", regs.rsp);
        out_hex(&o, "rbp=", regs.rbp);
        out_hex(&o, "rflags=", regs.rflags);
        out_hex(&o, "rax=", regs.rax);
        out_hex(&o, "rbx=", regs.rbx);
        out_hex(&o, "rcx=", regs.rcx);
        out_hex(&o, "rdx=", regs.rdx);
        out_hex(&o, "rsi=", regs.rsi);
        out_hex(&o, "rdi=", regs.rdi);
        out_hex(&o, "r8=", regs.r8);
        out_hex(&o, "r9=", regs.r9);
        out_hex(&o, "r10=", regs.r10);
        out_hex(&o, "r11=", regs.r11);
        out_hex(&o, "r12=", regs.r12);
        out_hex(&o, "r13=", regs.r13);
        out_hex(&o, "r14=", regs.r14);
        out_hex(&o, "r15=", regs.r15);
        out_hex(&o, "guest_pc=", host_guest_pc());
        if (host_rip_describe) {
            char where[192];
            where[0] = '\0';
            host_rip_describe(regs.rip, where, sizeof where);
            if (where[0]) {
                out_add(&o, "rip_guest=");
                out_add(&o, where);
                out_add(&o, "\n");
            }
        }
        out_add(&o, "backtrace:\n");
        out_flush(&o);
        {
            char line[192];
            char symbuf[SYM_NAME + 32];
            sym_format(regs.rip, symbuf, sizeof symbuf);
            snprintf(line, sizeof line, "  #0 host=0x%llx guest=0x%llx %s\n",
                     (unsigned long long)regs.rip,
                     (unsigned long long)host_guest_pc(),
                     symbuf);
            if (write(fd, line, strlen(line)) < 0) {
                /* continue to the log tail */
            }
        }
        {
            uint64_t rbp = regs.rbp;
            uint64_t rsp = regs.rsp;
            int frame;
            for (frame = 1; frame < 48; frame++) {
                uint64_t next;
                uint64_t ret;
                char line[192];
                char symbuf[SYM_NAME + 32];
                if (!stack_ptr_ok(rsp, rbp) || !stack_ptr_ok(rsp, rbp + 8)) {
                    break;
                }
                next = *(uint64_t *)(uintptr_t)rbp;
                ret = *(uint64_t *)(uintptr_t)(rbp + 8);
                if (ret == 0) {
                    break;
                }
                sym_format(ret, symbuf, sizeof symbuf);
                {
                    char where[160];
                    where[0] = '\0';
                    if (host_rip_describe) {
                        host_rip_describe(ret, where, sizeof where);
                    }
                    snprintf(line, sizeof line, "  #%d host=0x%llx %s %s\n", frame,
                             (unsigned long long)ret, symbuf, where);
                }
                if (write(fd, line, strlen(line)) < 0) {
                    break;
                }
                if (next <= rbp) {
                    break;
                }
                rbp = next;
            }
        }
    } else {
        out_hex(&o, "guest_pc=", host_guest_pc());
    }
    out_add(&o, "recent_log:\n");
    end = host_log_seq();
    begin = end > 48 ? end - 48 : 0;
    for (i = begin; i < end; i++) {
        char line[240];
        if (!host_log_read(i, line, sizeof line)) {
            continue;
        }
        out_add(&o, line);
        out_add(&o, "\n");
    }
    out_flush(&o);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
    _exit(128 + sig);
}

int host_guarded_memcpy(void *dst, const void *src, uint32_t len) {
    if (sigsetjmp(t_jmp, 1) != 0) {
        t_jmp_ready = 0;
        return -1;
    }
    t_jmp_ready = 1;
    memcpy(dst, src, len);
    t_jmp_ready = 0;
    return 0;
}

int host_guarded_load(const void *src, unsigned char *byte) {
    const volatile unsigned char *p = src;
    if (!byte) {
        return -1;
    }
    if (sigsetjmp(t_jmp, 1) != 0) {
        t_jmp_ready = 0;
        return -1;
    }
    t_jmp_ready = 1;
    *byte = *p;
    t_jmp_ready = 0;
    return 0;
}

int host_guarded_call(void (*fn)(void)) {
    if (!fn) {
        return -1;
    }
    if (sigsetjmp(t_jmp, 1) != 0) {
        t_jmp_ready = 0;
        return -1;
    }
    t_jmp_ready = 1;
    fn();
    t_jmp_ready = 0;
    return 0;
}

void host_crash_install(void) {
    struct sigaction sa;
    int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP};
    size_t i;
    load_symbols();
    {
        Dl_info info;
        if (dladdr((void *)&host_crash_install, &info) && info.dli_fbase) {
            g_bias = (uint64_t)(uintptr_t)info.dli_fbase;
        }
    }
    calibrate_bias();
    memset(&g_alt, 0, sizeof g_alt);
    g_alt.ss_sp = g_alt_mem;
    g_alt.ss_size = sizeof g_alt_mem;
    g_alt.ss_flags = 0;
    sigaltstack(&g_alt, NULL);
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (i = 0; i < sizeof sigs / sizeof sigs[0]; i++) {
        sigaction(sigs[i], &sa, NULL);
    }
}
