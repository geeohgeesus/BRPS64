#include "ps5host_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef PS5_TARGET
extern int sceKernelDebugOutText(int channel, const char *text);
#endif

#define LOG_SLOTS 64
#define LOG_LINE 240

struct log_slot {
    atomic_uint seq;
    atomic_uint gen;
    atomic_uchar text[LOG_LINE];
};

static struct log_slot g_slots[LOG_SLOTS];
static atomic_uint g_seq;
static atomic_int g_fd = -1;
static pthread_mutex_t g_queue = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_disk_cursor;
static size_t g_partial;
static atomic_uint_fast64_t g_t0;
static atomic_int g_t0_set;
static atomic_int g_t0_ready;

static void stamp(char *dst, size_t cap, const char *tag, const char *body) {
    struct timespec ts;
    uint64_t now;
    uint64_t base;
    uint64_t rel;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    now = (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
    if (atomic_exchange(&g_t0_set, 1) == 0) {
        atomic_store(&g_t0, now);
        atomic_store(&g_t0_ready, 1);
    } else {
        while (atomic_load(&g_t0_ready) == 0) {
        }
    }
    base = atomic_load(&g_t0);
    rel = now >= base ? now - base : 0;
    snprintf(dst, cap, "%u.%03u [%s] %s",
             (unsigned)(rel / 1000ull), (unsigned)(rel % 1000ull), tag, body);
}

// The queue mutex orders publishers and disk writes. The recent-log reader
// remains lock-free so the crash reporter can run on an interrupted writer.
static void flush_pending_locked(void) {
    int fd = host_log_fd();
    if (fd < 0) return;
    uint32_t end = host_log_seq();
    if (end - g_disk_cursor > LOG_SLOTS) {
        g_disk_cursor = end - LOG_SLOTS;
        g_partial = 0;
    }
    while (g_disk_cursor != end) {
        char line[LOG_LINE + 1];
        if (!host_log_read(g_disk_cursor, line, LOG_LINE)) return;
        size_t len = strlen(line);
        line[len++] = '\n';
        while (g_partial < len) {
            ssize_t n = write(fd, line + g_partial, len - g_partial);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return;
            g_partial += (size_t)n;
        }
        g_partial = 0;
        ++g_disk_cursor;
    }
}

static void emit(const char *tag, const char *fmt, va_list ap, int sync) {
    char body[200], line[LOG_LINE];
    vsnprintf(body, sizeof body, fmt, ap);
    stamp(line, sizeof line, tag, body);
    pthread_mutex_lock(&g_queue);
    uint32_t n = host_log_seq();
    if (n - g_disk_cursor >= LOG_SLOTS) flush_pending_locked();
    struct log_slot *s = &g_slots[n % LOG_SLOTS];
    atomic_store(&s->seq, 1u);
    for (size_t i = 0; ; ++i) {
        atomic_store_explicit(&s->text[i], (unsigned char)line[i], memory_order_relaxed);
        if (!line[i]) break;
    }
    atomic_store(&s->gen, n);
    atomic_store(&s->seq, 2u);
    atomic_store_explicit(&g_seq, n + 1, memory_order_release);
    if (sync) flush_pending_locked();
    int fd = host_log_fd();
    pthread_mutex_unlock(&g_queue);
    if (sync) {
#ifdef PS5_TARGET
        sceKernelDebugOutText(0, line);
#endif
        if (fd >= 0) {
            while (fsync(fd) < 0 && errno == EINTR) {}
        }
    }
}

void host_log(const char *tag, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    emit(tag, fmt, ap, 0);
    va_end(ap);
}

void host_log_sync(const char *tag, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    emit(tag, fmt, ap, 1);
    va_end(ap);
}

void host_log_set_fd(int fd) {
    atomic_store_explicit(&g_fd, fd, memory_order_release);
}

int host_log_fd(void) {
    return atomic_load_explicit(&g_fd, memory_order_acquire);
}

uint32_t host_log_seq(void) {
    return atomic_load_explicit(&g_seq, memory_order_acquire);
}

/* Copies a stable line. Returns 0 if the slot was being written. */
int host_log_read(uint32_t index, char *dst, size_t cap) {
    if (cap == 0) {
        return 0;
    }
    struct log_slot *s = &g_slots[index % LOG_SLOTS];
    uint32_t a = atomic_load_explicit(&s->seq, memory_order_acquire);
    if (a != 2u || s->gen != index) {
        dst[0] = '\0';
        return 0;
    }
    size_t i = 0;
    while (i + 1 < cap && i < LOG_LINE - 1) {
        dst[i] = (char)atomic_load_explicit(&s->text[i], memory_order_relaxed);
        if (!dst[i]) break;
        ++i;
    }
    dst[i] = '\0';
    uint32_t b = atomic_load_explicit(&s->seq, memory_order_acquire);
    if (b != a || s->gen != index) {
        dst[0] = '\0';
        return 0;
    }
    return 1;
}

void host_log_prime(void) {
    char path[576];
    const char *root = host_data_root();
    const char *line = "0.000 [boot] logger open\n";
    snprintf(path, sizeof path, "%s/logs/boot.log", root && root[0] ? root : "/tmp");
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) {
        return;
    }
    host_log_set_fd(fd);
    if (write(fd, line, strlen(line)) >= 0) {
        fsync(fd);
    }
}

static void *logger_main(void *arg) {
    char path[576];
    const char *root = host_data_root();
    (void)arg;
    int fd = host_log_fd();
    if (fd < 0) {
        snprintf(path, sizeof path, "%s/logs/boot.log", root && root[0] ? root : "/tmp");
        fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
        if (fd >= 0) {
            host_log_set_fd(fd);
        }
    }
    for (;;) {
        pthread_mutex_lock(&g_queue);
        flush_pending_locked();
        pthread_mutex_unlock(&g_queue);
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = 50L * 1000L * 1000L;
        nanosleep(&ts, NULL);
    }
    return NULL;
}

void host_log_thread_start(void) {
    pthread_t thread;
    int spins = 0;
    if (pthread_create(&thread, NULL, logger_main, NULL) != 0) {
        return;
    }
    while (host_log_fd() < 0 && spins < 200) {
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = 10L * 1000L * 1000L;
        nanosleep(&ts, NULL);
        spins++;
    }
}

void host_klog(const char *line) {
#ifdef PS5_TARGET
    if (line) {
        sceKernelDebugOutText(0, line);
    }
#else
    (void)line;
#endif
}

void host_log_write_line(const char *line) {
    int fd = host_log_fd();
    if (fd < 0 || !line) {
        return;
    }
    size_t n = strlen(line);
    char nl = '\n';
    pthread_mutex_lock(&g_queue);
    if (write(fd, line, n) < 0 || write(fd, &nl, 1) < 0) {
        /* ignored */
    }
    pthread_mutex_unlock(&g_queue);
}
