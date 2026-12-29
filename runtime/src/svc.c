#include "runtime.h"
#include "br_frame_clock.h"
#include "ps5host.h"

#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void ipc_svc_resource_change(const char *name, int change);
void ipc_domain_destroy(uint32_t group);
uint32_t ipc_connect_named_port(const char *name);
uint32_t ipc_send_sync_request(CPUState *ctx, uint32_t handle, uint64_t buf, uint64_t size);
void ipc_dump_recent(void);

#define KR(desc) (1u | ((uint32_t)(desc) << 9))
#define KR_NOT_IMPL KR(33)
#define KR_BAD_SIZE KR(101)
#define KR_BAD_ADDR KR(102)
#define KR_OOM KR(104)
#define KR_BAD_HANDLE KR(114)
#define KR_TIMED_OUT KR(117)
#define KR_CANCELLED KR(118)
#define KR_BAD_ENUM KR(120)
#define KR_NOT_FOUND KR(121)
#define KR_BAD_STATE KR(125)
#define HAS_WAITERS 0x40000000u
#define HEAP_BASE 0x7200000000ull
#define H_CUR_THREAD 0xFFFF8000u
#define H_CUR_PROCESS 0xFFFF8001u
#define MAX_OBJ 256
#define LOG_N 8

enum { KIND_NONE = 0, KIND_THREAD, KIND_EVENT, KIND_SESSION, KIND_TMEM, KIND_SHMEM };

typedef struct Sig {
    int signaled;
    int refs;
} Sig;

typedef struct Obj {
    int kind;
    uint32_t handle;
    int prio;
    int core;
    uint64_t affinity;
    uint64_t id;
    uint64_t entry;
    uint64_t arg;
    uint64_t sp;
    pthread_t host;
    int started;
    int exited;
    int woken;
    int cancel;
    uint32_t wait_tag;
    uint64_t condition_mutex;
    struct {
        uint64_t order, expected, caller, fp, sp;
        unsigned mode;
    } address_wait;
    Sig *sig;
    Sig *display_note, *resolution_event;
    void **event_capture;
    uint32_t display_refs;
    uint32_t display_notes[32];
    char name[48];
    uint64_t map_addr;
    uint64_t map_size;
    uint32_t perm;
    uint8_t *backing;
    size_t backing_n;
    int is_hid;
    int ipc_domain;
    uint32_t ipc_group;
    uint16_t ipc_ptr;
} Obj;

/* A reset clears the event for future waits. A thread already woken by
 * that event keeps the index it was given, even if it runs much later. */
typedef struct EventWait {
    struct EventWait *next;
    Obj *thread;
    Sig **events;
    Obj **join_threads;
    int count;
    int delivered;
} EventWait;

static EventWait *g_event_waits;
static unsigned g_resumed_after_reset;

static void mark_event_locked(Sig *signal) {
    signal->signaled = 1;
    for (EventWait *wait = g_event_waits; wait; wait = wait->next) {
        if (wait->delivered >= 0 || wait->thread->cancel) continue;
        for (int i = 0; i < wait->count; ++i) {
            if (wait->events[i] == signal && (!wait->join_threads[i] || wait->join_threads[i]->exited)) {
                wait->delivered = i;
                break;
            }
        }
    }
}

static Obj g_obj[MAX_OBJ];
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_physical_mu = PTHREAD_MUTEX_INITIALIZER;
extern uint64_t sar_gpu_discard_physical(uint64_t, uint64_t) __attribute__((weak));
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
/* Mutex, condition-key and address waits all belong to one worker. Event
 * sets and joins still use g_cv and latch delivered events independently. */
static pthread_cond_t g_address_cv[MAX_OBJ];
static unsigned char g_address_cv_ready[MAX_OBJ];

static pthread_cond_t *address_condition(Obj *thread) {
    size_t slot = (size_t)(thread - g_obj);
    if (!g_address_cv_ready[slot]) {
        if (pthread_cond_init(&g_address_cv[slot], NULL) != 0) return &g_cv;
        g_address_cv_ready[slot] = 1;
    }
    return &g_address_cv[slot];
}

typedef struct {
    _Alignas(64) unsigned ready;
    unsigned polling, misses, cooldown;
    uint64_t signalled_ns;
} Handoff;
static Handoff handoffs[MAX_OBJ];
static struct WorkerStats {
    uint64_t ns, peak;
    unsigned waits, fast, slept, ready;
} handoff_stats;

static uint64_t handoff_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// Only the worker's own ready word is read without g_mu. Selection and
// ownership transfer are complete before the worker is notified.
static void wake_worker(Obj *thread) {
    size_t slot = (size_t)(thread - g_obj);
    Handoff *h = &handoffs[slot];
    h->signalled_ns = handoff_now();
    if (h->polling) {
        __atomic_store_n(&h->ready, 1u, __ATOMIC_RELEASE);
        return;
    }
    if (g_address_cv_ready[slot]) pthread_cond_signal(&g_address_cv[slot]);
    else pthread_cond_broadcast(&g_cv);
}

static pthread_key_t g_key;
static int g_key_ok;
static uint64_t g_program_id;
static uint64_t g_next_tid = 2;
static uint64_t g_address_order, g_address_signals[3], g_address_reordered;
static uint16_t g_logn[256];
static uint8_t g_unimpl[256];
void runtime_set_program_id(uint64_t id) { g_program_id = id; }

static Obj *alloc_obj(int kind);
static Obj *resolve(uint32_t h);

int ipc_sess_get(uint32_t handle, char *name, size_t name_n, int *domain, uint32_t *group, uint16_t *ptr) {
    Obj *o;
    pthread_mutex_lock(&g_mu);
    o = resolve(handle);
    if (!o || o->kind != KIND_SESSION) {
        pthread_mutex_unlock(&g_mu);
        return 0;
    }
    if (name && name_n) {
        snprintf(name, name_n, "%s", o->name);
    }
    if (domain) {
        *domain = o->ipc_domain;
    }
    if (group) {
        *group = o->ipc_group;
    }
    if (ptr) {
        *ptr = o->ipc_ptr ? o->ipc_ptr : 0x8000;
    }
    pthread_mutex_unlock(&g_mu);
    return 1;
}

uint32_t ipc_sess_open(const char *name) {
    Obj *s;
    pthread_mutex_lock(&g_mu);
    s = alloc_obj(KIND_SESSION);
    if (!s) {
        pthread_mutex_unlock(&g_mu);
        return 0;
    }
    snprintf(s->name, sizeof s->name, "%s", name ? name : "?");
    s->ipc_ptr = 0x8000;
    ipc_svc_resource_change(s->name, 1);
    pthread_mutex_unlock(&g_mu);
    return s->handle;
}

void ipc_sess_set(uint32_t handle, int domain, uint32_t group) {
    Obj *o;
    pthread_mutex_lock(&g_mu);
    o = resolve(handle);
    if (o && o->kind == KIND_SESSION) {
        o->ipc_domain = domain;
        o->ipc_group = group;
    }
    pthread_mutex_unlock(&g_mu);
}

uint32_t ipc_event_new(int signaled) {
    Sig *sig = calloc(1, sizeof *sig);
    Obj *ev;
    if (!sig) {
        return 0;
    }
    sig->refs = 1;
    sig->signaled = signaled ? 1 : 0;
    pthread_mutex_lock(&g_mu);
    ev = alloc_obj(KIND_EVENT);
    if (!ev) {
        pthread_mutex_unlock(&g_mu);
        free(sig);
        return 0;
    }
    ev->sig = sig;
    pthread_mutex_unlock(&g_mu);
    return ev->handle;
}

int ipc_tmem_query(uint32_t handle, uint64_t *addr, uint64_t *size) {
    Obj *o;
    pthread_mutex_lock(&g_mu);
    o = resolve(handle);
    if (!o || o->kind != KIND_TMEM || !o->map_addr || !o->map_size) {
        pthread_mutex_unlock(&g_mu);
        return 0;
    }
    if (addr) {
        *addr = o->map_addr;
    }
    if (size) {
        *size = o->map_size;
    }
    pthread_mutex_unlock(&g_mu);
    return 1;
}

/* Virtual display event handles share their signal state with the service. */
static Sig *g_vblank[2];
static uint64_t g_vblank_next, g_vblank_period;
static int g_vblank_requested;
uint32_t ipc_display_event(uint32_t session_handle, unsigned slot) {
    uint32_t handle = 0;
    if (slot > 3 || session_handle >= MAX_OBJ) return 0;
    pthread_mutex_lock(&g_mu);
    Obj *session = resolve(session_handle);
    if (session && session->kind == KIND_SESSION) {
        Sig **p = slot == 0 ? &session->display_note :
                  slot == 3 ? &session->resolution_event : &g_vblank[slot - 1];
        if (!*p) {
            *p = calloc(1, sizeof(**p));
            if (*p) (*p)->refs = 1;
        }
        if (*p) {
            Obj *e = alloc_obj(KIND_EVENT);
            if (e) {
                if (!slot) {
                    for (unsigned i = 0; i < 32; ++i) {
                        if (session->display_notes[i] && !(*p)->signaled) mark_event_locked(*p);
                    }
                }
                if (slot == 1 || slot == 2) __atomic_store_n(&g_vblank_requested, 1, __ATOMIC_RELEASE);
                e->sig = *p;
                ++e->sig->refs;
                handle = e->handle;
            }
        }
    }
    pthread_mutex_unlock(&g_mu);
    return handle;
}

void ipc_display_resolution_changed(void) {
    int changed = 0;
    pthread_mutex_lock(&g_mu);
    for (unsigned i = 1; i < MAX_OBJ; ++i) {
        Sig *event = g_obj[i].resolution_event;
        if (event && !event->signaled) { mark_event_locked(event); changed = 1; }
    }
    if (changed) pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

int ipc_display_default_ref(uint32_t handle, int open) {
    int ok = 0;
    pthread_mutex_lock(&g_mu);
    Obj *s = resolve(handle);
    if (s && s->kind == KIND_SESSION) {
        if (open) {
            if (s->display_refs < UINT32_MAX) {
                ++s->display_refs;
                ok = 1;
            }
        } else {
            if (s->display_refs && --s->display_refs == 0) {
                s->display_notes[0] |= 1u << 1;
                if (s->display_note) {
                    mark_event_locked(s->display_note);
                    pthread_cond_broadcast(&g_cv);
                }
            }
            ok = 1;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return ok;
}

int ipc_display_take_notes(uint32_t handle, uint32_t out[32]) {
    int ok = 0;
    pthread_mutex_lock(&g_mu);
    Obj *s = resolve(handle);
    if (s && s->kind == KIND_SESSION) {
        memcpy(out, s->display_notes, sizeof(s->display_notes));
        memset(s->display_notes, 0, sizeof(s->display_notes));
        if (s->display_note) s->display_note->signaled = 0;
        ok = 1;
    }
    pthread_mutex_unlock(&g_mu);
    return ok;
}

void ipc_display_vblank(void) {
    if (!__atomic_load_n(&g_vblank_requested, __ATOMIC_ACQUIRE)) return;
    extern int barrel_active_fps(void) __attribute__((weak));
    const int fps = barrel_active_fps ? barrel_active_fps() : 60;
    const uint64_t period = rt_cntfrq() / (fps > 0 ? (uint32_t)fps : 60u);
    const uint64_t now = rt_cntvct();
    pthread_mutex_lock(&g_mu);
    if (period != g_vblank_period) {
        g_vblank_period = period;
        g_vblank_next = now;
    }
    if (now >= g_vblank_next && (g_vblank[0] || g_vblank[1])) {
        g_vblank_next = br_next_refresh(now, period);
        int changed = 0;
        for (int i = 0; i < 2; ++i) {
            if (g_vblank[i] && !g_vblank[i]->signaled) {
                mark_event_locked(g_vblank[i]);
                changed = 1;
            }
        }
        if (changed) pthread_cond_broadcast(&g_cv);
    }
    pthread_mutex_unlock(&g_mu);
}

static void signal_locked(Sig *event) {
    mark_event_locked(event);
    pthread_cond_broadcast(&g_cv);
}

void sar_event_signal(void *reference) {
    if (!reference) return;
    pthread_mutex_lock(&g_mu);
    signal_locked((Sig *)reference);
    pthread_mutex_unlock(&g_mu);
}

void sar_event_release(void *reference) {
    Sig *event = reference;
    if (!event) return;
    pthread_mutex_lock(&g_mu);
    if (--event->refs == 0) free(event);
    pthread_mutex_unlock(&g_mu);
}

void ipc_event_signal(uint32_t handle) {
    Obj *e;
    pthread_mutex_lock(&g_mu);
    e = resolve(handle);
    if (e && e->sig) {
        signal_locked(e->sig);
    }
    pthread_mutex_unlock(&g_mu);
}

void ipc_event_clear(uint32_t handle) {
    Obj *e;
    pthread_mutex_lock(&g_mu);
    e = resolve(handle);
    if (e && e->sig) {
        e->sig->signaled = 0;
    }
    pthread_mutex_unlock(&g_mu);
}

static uint32_t new_shared_memory(const void *bytes, size_t n, int is_hid) {
    Obj *sm;
    pthread_mutex_lock(&g_mu);
    sm = alloc_obj(KIND_SHMEM);
    if (!sm) {
        pthread_mutex_unlock(&g_mu);
        return 0;
    }
    sm->is_hid = is_hid;
    sm->backing_n = n;
    sm->backing = n && !is_hid ? calloc(1, n) : NULL;
    if (!is_hid && n && !sm->backing) {
        memset(sm, 0, sizeof *sm);
        pthread_mutex_unlock(&g_mu);
        return 0;
    }
    if (bytes && sm->backing && n) {
        memcpy(sm->backing, bytes, n);
    }
    pthread_mutex_unlock(&g_mu);
    return sm->handle;
}

uint32_t ipc_shmem_new(const void *bytes, size_t n) { return new_shared_memory(bytes, n, 0); }
uint32_t ipc_hid_shmem_new(void) { return new_shared_memory(NULL, hid_shared_size(), 1); }

uint32_t ipc_sess_clone(uint32_t handle) {
    Obj *o;
    Obj *n;
    pthread_mutex_lock(&g_mu);
    o = resolve(handle);
    if (!o || o->kind != KIND_SESSION) {
        pthread_mutex_unlock(&g_mu);
        return 0;
    }
    n = alloc_obj(KIND_SESSION);
    if (!n) {
        pthread_mutex_unlock(&g_mu);
        return 0;
    }
    memcpy(n->name, o->name, sizeof n->name);
    n->ipc_domain = o->ipc_domain;
    n->ipc_group = o->ipc_group;
    n->ipc_ptr = o->ipc_ptr ? o->ipc_ptr : 0x8000;
    ipc_svc_resource_change(n->name, 1);
    pthread_mutex_unlock(&g_mu);
    return n->handle;
}

static void ensure_key(void) {
    if (!g_key_ok) {
        pthread_key_create(&g_key, NULL);
        g_key_ok = 1;
    }
}

static Obj *alloc_obj(int kind) {
    uint32_t i;
    for (i = 1; i < MAX_OBJ; i++) {
        if (g_obj[i].kind == KIND_NONE) {
            memset(&g_obj[i], 0, sizeof g_obj[i]);
            g_obj[i].kind = kind;
            g_obj[i].handle = i;
            g_obj[i].prio = 44;
            g_obj[i].affinity = 0xFull;
            return &g_obj[i];
        }
    }
    return NULL;
}

static Obj *current_thread(void) {
    Obj *t;
    ensure_key();
    t = pthread_getspecific(g_key);
    if (t && t->kind == KIND_THREAD) {
        return t;
    }
    pthread_mutex_lock(&g_mu);
    t = alloc_obj(KIND_THREAD);
    if (t) {
        t->id = 1;
        t->started = 1;
        t->core = 0;
        pthread_setspecific(g_key, t);
    }
    pthread_mutex_unlock(&g_mu);
    return t;
}

/* Only this host worker can create an event during the synchronous SDK call.
 * Retain the event itself so later guest handle reuse cannot redirect audio. */
void **sar_capture_created_event(void **destination) {
    Obj *thread = current_thread();
    if (!thread) return NULL;
    void **previous = thread->event_capture;
    thread->event_capture = destination;
    return previous;
}


#ifdef SAR_GAME_GPU
uint64_t sar_guest_thread_id(void) {
    ensure_key();
    Obj *t = pthread_getspecific(g_key);
    return t && t->kind == KIND_THREAD ? (t->id ? t->id : t->handle) : 0;
}
#endif

uint32_t svc_create_main_thread(void) {
    Obj *t = current_thread();
    return t ? t->handle : H_CUR_THREAD;
}

static Obj *resolve(uint32_t h) {
    if (h == H_CUR_THREAD || h == H_CUR_PROCESS) {
        return current_thread();
    }
    if (h == 0 || h >= MAX_OBJ || g_obj[h].kind == KIND_NONE) {
        return NULL;
    }
    return &g_obj[h];
}

static uint32_t load32(uint64_t addr) {
    uint32_t v = 0;
    void *p = guest_ptr(addr);
    if (p) {
        v = __atomic_load_n((uint32_t *)p, __ATOMIC_SEQ_CST);
    }
    return v;
}

static void store32(uint64_t addr, uint32_t v) {
    void *p = guest_ptr(addr);
    if (p) {
        __atomic_store_n((uint32_t *)p, v, __ATOMIC_SEQ_CST);
    }
}

static int cas32(uint64_t addr, uint32_t expect, uint32_t next) {
    void *p = guest_ptr(addr);
    if (!p) {
        return 0;
    }
    return __atomic_compare_exchange_n((uint32_t *)p, &expect, next, 0, __ATOMIC_SEQ_CST,
                                      __ATOMIC_SEQ_CST);
}

static void wake_all(void) { pthread_cond_broadcast(&g_cv); }

static struct timespec deadline_after_ns(int64_t ns) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(ns / 1000000000ll);
    ts.tv_nsec += (long)(ns % 1000000000ll);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    return ts;
}

// Called after enqueuing the worker. Return with g_mu held. Very short
// exchanges can finish before a sleep/wake round trip. Back off on idle
// queues, and never start a fresh timeout after a wake or a handoff.
static uint32_t wait_worker(Obj *self, int64_t timeout, const struct timespec *deadline) {
    if (self->cancel) return KR_CANCELLED;
    if (timeout == 0) return KR_TIMED_OUT;
    Handoff *h = &handoffs[self - g_obj];
    h->signalled_ns = 0;
    ++handoff_stats.waits;
    if (h->cooldown) {
        --h->cooldown;
    } else if (timeout < 0 || timeout >= 1000000) {
        h->polling = 1;
        __atomic_store_n(&h->ready, 0u, __ATOMIC_RELAXED);
        const uint64_t until = handoff_now() + 40000u;
        pthread_mutex_unlock(&g_mu);
        do {
            for (int i=0; i<32; ++i) {
                if (__atomic_load_n(&h->ready, __ATOMIC_ACQUIRE)) break;
#if defined(__x86_64__) || defined(__i386__)
                __builtin_ia32_pause();
#endif
            }
        } while (!__atomic_load_n(&h->ready, __ATOMIC_ACQUIRE) && handoff_now() < until);
        pthread_mutex_lock(&g_mu);
        h->polling = 0;
        if (self->woken || self->cancel) {
            ++handoff_stats.fast;
            h->misses = 0;
        } else if (++h->misses == 4) {
            h->misses = 0;
            h->cooldown = 7;
        }
    }
    // Recheck after reacquiring g_mu, then let cond_wait release it
    // atomically. No signal can be lost at the transition to sleep.
    if (!self->woken && !self->cancel) {
        ++handoff_stats.slept;
        pthread_cond_t *cv = address_condition(self);
        while (!self->woken && !self->cancel) {
            if (timeout < 0) pthread_cond_wait(cv, &g_mu);
            else if (pthread_cond_timedwait(cv, &g_mu, deadline) != 0 &&
                     !self->woken && !self->cancel) return KR_TIMED_OUT;
        }
    }
    if (self->cancel) return KR_CANCELLED;
    if (h->signalled_ns) {
        uint64_t elapsed = handoff_now() - h->signalled_ns;
        ++handoff_stats.ready;
        handoff_stats.ns += elapsed;
        if (elapsed > handoff_stats.peak) handoff_stats.peak = elapsed;
    }
    return 0;
}

void svc_handoff_window(uint64_t frame) {
    // Sampling may skip a busy window but must never block the presenter.
    if (pthread_mutex_trylock(&g_mu) != 0) return;
    struct WorkerStats s = handoff_stats;
    handoff_stats = (struct WorkerStats){0};
    pthread_mutex_unlock(&g_mu);
    if (frame && s.waits)
        host_log("handoff", "frame %llu waits %u, fast %u, slept %u, signalled %u, ready to resume mean %.2f us, peak %.2f us",
                 (unsigned long long)frame, s.waits, s.fast, s.slept, s.ready,
                 s.ready ? s.ns / 1000.0 / s.ready : 0.0, s.peak / 1000.0);
}

static void *thread_main(void *arg) {
    Obj *t = arg;
    CPUState ctx;
    RecompFn fn;
    pthread_setspecific(g_key, t);
    host_thread_set((int)(t->handle & 15), t->entry, "guest");
    memset(&ctx, 0, sizeof ctx);
    ctx.x[0] = t->arg;
    ctx.sp = t->sp;
    ctx.pc = t->entry;
    guest_tls_attach(&ctx, t->id);
    fn = rt_lookup(t->entry);
    cpu_state_require(&ctx);
    host_log_sync("thread", "CPUState %p entry=0x%llx", (void *)&ctx, (unsigned long long)t->entry);
    if (!fn) {
        host_log_sync("thread", "entry 0x%llx is not registered", (unsigned long long)t->entry);
    } else {
        fn(&ctx);
        host_log_sync("thread", "entry 0x%llx returned", (unsigned long long)t->entry);
    }
    pthread_mutex_lock(&g_mu);
    t->exited = 1;
    if (t->sig) mark_event_locked(t->sig);
    wake_all();
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

static void note_call(uint32_t imm, CPUState *ctx, uint64_t pc) {
    if (imm < 256 && g_logn[imm] < LOG_N) {
        g_logn[imm]++;
        host_log_sync("svc", "0x%x #%u pc=0x%llx x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx", imm,
                      g_logn[imm], (unsigned long long)pc, (unsigned long long)ctx->x[0],
                      (unsigned long long)ctx->x[1], (unsigned long long)ctx->x[2],
                      (unsigned long long)ctx->x[3]);
    }
}

static void unimpl(CPUState *ctx, uint32_t imm, uint64_t pc) {
    if (imm >= 256 || !g_unimpl[imm]) {
        if (imm < 256) {
            g_unimpl[imm] = 1;
        }
        host_log_sync("svc", "unimplemented 0x%x at 0x%llx x0=0x%llx x1=0x%llx x2=0x%llx (return 0)",
                      imm, (unsigned long long)pc, (unsigned long long)ctx->x[0],
                      (unsigned long long)ctx->x[1], (unsigned long long)ctx->x[2]);
    }
    if (host_ini_int("svc_fatal", 0)) {
        host_log_sync("svc", "svc_fatal: stopping on 0x%x", imm);
        ctx->x[0] = KR_NOT_IMPL;
        host_set_guest_pc(pc);
        raise(SIGABRT);
        return;
    }
    ctx->x[0] = 0;
}

static int copy_guest(uint64_t dst, uint64_t src, uint64_t size) {
    uint8_t *d;
    uint8_t *s;
    if (size > (64ull << 20)) {
        host_log_sync("mem", "copy 0x%llx bytes skipped", (unsigned long long)size);
        return 0;
    }
    d = guest_ptr(dst);
    s = guest_ptr(src);
    if (!d || !s) {
        return -1;
    }
    memmove(d, s, (size_t)size);
    return 0;
}

static void write_info(void *dst, uint64_t addr, uint64_t size, uint32_t state, uint32_t perm) {
    uint8_t info[0x28];
    uint32_t attr = 0;
    memset(info, 0, sizeof info);
    memcpy(info, &addr, 8);
    memcpy(info + 8, &size, 8);
    memcpy(info + 16, &state, 4);
    memcpy(info + 20, &attr, 4);
    memcpy(info + 24, &perm, 4);
    memcpy(dst, info, sizeof info);
}

static uint64_t info_value(uint32_t id) {
    switch (id) {
    case 0: return 0xFull;
    case 1: return 0xFFFFFFFFull << 28;
    case 2: return guest_alias_base();
    case 3: return guest_alias_size();
    case 4: return HEAP_BASE;
    case 5: return guest_heap_size();
    case 6:
    case 21: {
        uint64_t budget = guest_commit_budget();
        return budget < (8ull << 30) ? budget : (8ull << 30);
    }
    case 7: return guest_committed();
    case 8: return 0;
    case 9: return 1;
    case 10: return 0;
    case 11: return rt_cntvct() ^ 0x9E3779B97F4A7C15ull;
    case 12: return 0x7000000000ull;
    case 13: return guest_memory_span();
    case 14: return GUEST_STACK_REGION_BASE;
    case 15: return GUEST_STACK_REGION_SIZE;
    case 16: return 0x1000000ull;
    case 17: return 0;
    case 18: return g_program_id ? g_program_id : 0x0400E88025B1A000ull;
    case 19: return 0;
    case 20: return GUEST_USER_EXC_CTX;
    case 22: return guest_committed();
    case 23: return 1;
    case 24: return 200;
    case 25: return rt_cntvct();
    case 26: return 1;
    case 27:
    case 28: return 0;
    case 29: return guest_ptr(0x74AFFFFFFFull) ? 0x74A0000000ull : 0;
    case 30: return guest_ptr(0x74AFFFFFFFull) ? 256ull << 20 : 0;
    case 31: return 0;
    case 33: return 0x1000;
    case 0xF0000002u: return rt_cntvct();
    default:
        host_log_sync("svc", "GetInfo id 0x%x -> 0", id);
        return 0;
    }
}

static void fill_context(CPUState *ctx, void *dst) {
    uint8_t raw[0x320];
    memset(raw, 0, sizeof raw);
    if (ctx) {
        memcpy(raw, ctx->x, sizeof ctx->x);
        memcpy(raw + 0xF8, &ctx->sp, 8);
        memcpy(raw + 0x100, &ctx->pc, 8);
        memcpy(raw + 0x310, &ctx->fpcr, 4);
        memcpy(raw + 0x318, &ctx->tpidr_el0, 8);
    }
    memcpy(dst, raw, sizeof raw);
}

static void log_guest_frames(const char *tag, CPUState *ctx) {
    uint64_t fp = ctx->x[29];
    int i;
    host_log_sync(tag, "lr=0x%llx fp=0x%llx", (unsigned long long)ctx->x[30], (unsigned long long)fp);
    for (i = 0; i < 8; i++) {
        uint64_t saved_fp = 0;
        uint64_t saved_lr = 0;
        void *p;
        if (!fp || (fp & 7ull)) {
            break;
        }
        p = guest_ptr(fp);
        if (!p) {
            break;
        }
        memcpy(&saved_fp, p, 8);
        memcpy(&saved_lr, (uint8_t *)p + 8, 8);
        host_log_sync(tag, "frame %d fp=0x%llx lr=0x%llx", i, (unsigned long long)fp,
                      (unsigned long long)saved_lr);
        if (!saved_fp || saved_fp == fp) {
            break;
        }
        fp = saved_fp;
    }
}

static int waiting_for(Obj *t, uint64_t addr, int kind) {
    return t->kind == KIND_THREAD && t->map_size == (uint64_t)kind && t->map_addr == addr && !t->woken;
}

/* The game signals one worker on its render queue. Thread handles describe
 * allocation order, which is independent of priority and arrival at the queue. */
static int worker_order(const Obj *left, const Obj *right) {
    if (left->prio != right->prio) return left->prio < right->prio ? -1 : 1;
    return (left->address_wait.order > right->address_wait.order) -
           (left->address_wait.order < right->address_wait.order);
}

static int compare_waiters(const void *a, const void *b) {
    return worker_order(*(Obj *const *)a, *(Obj *const *)b);
}

static void record_wait(Obj *thread, const CPUState *ctx) {
    thread->address_wait.order = ++g_address_order;
    thread->address_wait.caller = ctx->x[30];
    thread->address_wait.fp = ctx->x[29];
    thread->address_wait.sp = ctx->sp;
}

void svc_report_address_waits(void) {
    struct WaitReport {
        uint64_t tid, address, expected, current, caller, parent, mutex;
        unsigned mode, kind, owner;
        int priority, readable;
    } report[MAX_OBJ];
    size_t count = 0;
    uint64_t signals[3], reordered;
    unsigned attempts = 0;
    const struct timespec retry = {0, 500000};
    while (pthread_mutex_trylock(&g_mu) != 0) {
        if (++attempts == 32) {
            host_log("sched", "Worker wait snapshot busy after %u attempts", attempts);
            return;
        }
        nanosleep(&retry, NULL);
    }
    memcpy(signals, g_address_signals, sizeof(signals));
    reordered = g_address_reordered;
    for (int i = 1; i < MAX_OBJ; ++i) {
        Obj *t = &g_obj[i];
        if (t->kind != KIND_THREAD || !t->map_size || t->map_size > 3 || t->woken) continue;
        struct WaitReport *r = &report[count++];
        const unsigned mode = t->map_size == 3 ? t->address_wait.mode : 0;
        *r = (struct WaitReport){.tid = t->id, .address = t->map_addr, .mode = mode,
                                .priority = t->prio, .expected = t->address_wait.expected,
                                .caller = t->address_wait.caller};
        r->kind = (unsigned)t->map_size;
        r->mutex = r->kind == 2 ? t->condition_mutex : r->kind == 1 ? t->map_addr : 0;
        if (r->mutex && guest_range_committed(r->mutex, 4)) r->owner = load32(r->mutex) & ~HAS_WAITERS;
        const size_t size = mode == 3 ? sizeof(uint64_t) : sizeof(uint32_t);
        r->readable = guest_range_committed(t->map_addr, size);
        if (r->readable) r->current = size == 8 ?
            __atomic_load_n((uint64_t *)guest_ptr(t->map_addr), __ATOMIC_SEQ_CST) : load32(t->map_addr);
        const uint64_t fp = t->address_wait.fp, sp = t->address_wait.sp;
        if (fp >= sp && fp - sp <= (2u << 20) && !(fp & 15u) && guest_range_committed(fp, 16))
            memcpy(&r->parent, (const uint8_t *)guest_ptr(fp) + 8, sizeof(r->parent));
    }
    pthread_mutex_unlock(&g_mu);
    host_log("sched", "%zu parked worker waits. Signals plain=%llu increment=%llu counted=%llu, changed first=%llu",
             count, (unsigned long long)signals[0], (unsigned long long)signals[1],
             (unsigned long long)signals[2], (unsigned long long)reordered);
    for (size_t i = 0; i < count; ++i) {
        struct WaitReport *r = &report[i];
        host_log("sched", "Worker %llu prio=%d kind=%s mutex=%llx owner=%u mode=%u addr=%llx expect=%llx current=%s%llx caller=%llx parent=%llx",
                 (unsigned long long)r->tid, r->priority, r->kind == 1 ? "mutex" : r->kind == 2 ? "condition" : "address",
                 (unsigned long long)r->mutex, r->owner, r->mode, (unsigned long long)r->address,
                 (unsigned long long)r->expected, r->readable ? "" : "unmapped/", (unsigned long long)r->current,
                 (unsigned long long)r->caller, (unsigned long long)r->parent);
    }
}

static int address_matches(uint64_t addr, uint32_t mode, uint64_t expected) {
    if (mode == 3) {
        uint64_t *word = guest_ptr(addr);
        return __atomic_load_n(word, __ATOMIC_SEQ_CST) == expected;
    }
    uint32_t value = (uint32_t)expected;
    uint32_t current = load32(addr);
    if (mode == 2) {
        return current == value;
    }
    while ((int32_t)current < (int32_t)value) {
        if (mode == 0 || cas32(addr, current, current - 1u)) {
            return 1;
        }
        current = load32(addr);
    }
    return 0;
}

static int sync_word_valid(uint64_t addr) {
    return !(addr & 3u) && guest_range_committed(addr, sizeof(uint32_t));
}

/* g_mu serializes queue membership and the condition variable's waiter mark. */
static void clear_key_if_empty(uint64_t key) {
    uint32_t i;
    for (i = 1; i < MAX_OBJ; i++) {
        if (waiting_for(&g_obj[i], key, 2)) {
            return;
        }
    }
    store32(key, 0);
}

static void mutex_unlock(uint64_t addr) {
    Obj *next = NULL;
    int more = 0;
    uint32_t i;
    for (i = 1; i < MAX_OBJ; i++) {
        if (waiting_for(&g_obj[i], addr, 1)) {
            if (next) more = 1;
            if (!next || worker_order(&g_obj[i], next) < 0) next = &g_obj[i];
        }
    }
    if (!next) {
        store32(addr, 0);
        return;
    }
    store32(addr, next->wait_tag | (more ? HAS_WAITERS : 0));
    next->map_size = 0;
    next->woken = 1;
    wake_worker(next);
}

static void resume_condition_wait(Obj *thread) {
    uint64_t addr = thread->condition_mutex;
    for (;;) {
        uint32_t owner = load32(addr);
        if (!owner) {
            if (!cas32(addr, 0, thread->wait_tag)) {
                continue;
            }
            thread->map_size = 0;
            thread->woken = 1;
            wake_worker(thread);
            return;
        }
        if (!cas32(addr, owner, owner | HAS_WAITERS)) {
            continue;
        }
        thread->address_wait.order = ++g_address_order;
        thread->map_size = 1;
        thread->map_addr = addr;
        return;
    }
}

void svc_retry_physical_releases(void) {
    static uint64_t cursor, total;
    if (!guest_has_pending_releases() || pthread_mutex_trylock(&g_physical_mu) != 0) return;
    uint64_t addr = 0, size = 0;
    if (guest_next_physical_release(&cursor, &addr, &size)) {
        uint64_t freed = sar_gpu_discard_physical ? sar_gpu_discard_physical(addr, size) :
                                                   guest_discard_physical(addr, size);
        uint64_t before = total;
        total += freed;
        if (freed && (!before || (before >> 25) != (total >> 25)))
            host_log("mem", "Returned deferred game pages after graphics completed: %llu MiB total",
                     (unsigned long long)(total >> 20));
    }
    pthread_mutex_unlock(&g_physical_mu);
}

void svc_dispatch(CPUState *ctx, uint32_t imm, uint64_t pc) {
    if (!ctx) {
        return;
    }
    note_call(imm, ctx, pc);
    switch (imm) {
    case 0x01: { /* SetHeapSize(size = x1) -> x1 = base */
        uint64_t size = ctx->x[1];
        if (size & 0x1FFFFFu) {
            ctx->x[0] = KR_BAD_SIZE;
            return;
        }
        if (size > guest_heap_size() || guest_commit(HEAP_BASE, size ? size : 0x200000) != 0) {
            ctx->x[0] = KR_OOM;
            return;
        }
        ctx->x[1] = HEAP_BASE;
        ctx->x[0] = 0;
        return;
    }
    case 0x02: /* SetMemoryPermission(addr, size, perm) */
        if (guest_set_region(ctx->x[0], ctx->x[1], 0, 0, 1, (uint32_t)ctx->x[2], 0, 0) != 0) {
            ctx->x[0] = KR_BAD_ADDR;
            return;
        }
        ctx->x[0] = 0;
        return;
    case 0x03: /* SetMemoryAttribute(addr, size, mask, attr) */
        if (guest_set_region(ctx->x[0], ctx->x[1], 0, 0, 0, 0, 1, (uint32_t)ctx->x[3] & (uint32_t)ctx->x[2]) !=
            0) {
            ctx->x[0] = KR_BAD_ADDR;
            return;
        }
        ctx->x[0] = 0;
        return;
    case 0x04: { /* MapMemory(dst, src, size). Thread stacks land in the stack region. */
        uint64_t dst = ctx->x[0], src = ctx->x[1], size = ctx->x[2];
        uint64_t base = 0, span = 0;
        uint32_t state = 0, perm = 0, attr = 0;
        int in_stack;
        if (!size || (size & 0xFFFu)) {
            ctx->x[0] = KR_BAD_SIZE;
            return;
        }
        if (guest_query(dst, &base, &span, &state, &perm, &attr) != 0 || state != 0 || base > dst ||
            span < (dst - base) + size) {
            ctx->x[0] = KR(106);
            return;
        }
        if (guest_commit(dst, size) != 0 || copy_guest(dst, src, size) != 0) {
            ctx->x[0] = KR_OOM;
            return;
        }
        in_stack = dst >= GUEST_STACK_REGION_BASE &&
                   dst + size <= GUEST_STACK_REGION_BASE + GUEST_STACK_REGION_SIZE;
        guest_set_region(dst, size, 1, in_stack ? 11u : 7u, 1, 3, 1, 0);
        /* Source is the heap buffer MapAliasStack gives up. Inaccessible, perm 0. */
        guest_set_region(src, size, 1, 0x10, 1, 0, 1, 1);
        host_log_sync("svc", "MapMemory dst=0x%llx src=0x%llx size=0x%llx state=%u",
                      (unsigned long long)dst, (unsigned long long)src, (unsigned long long)size,
                      in_stack ? 11u : 7u);
        ctx->x[0] = 0;
        return;
    }
    case 0x05: { /* UnmapMemory(dst, src, size) */
        uint64_t dst = ctx->x[0], src = ctx->x[1], size = ctx->x[2];
        copy_guest(src, dst, size);
        guest_set_region(dst, size, 1, 0, 1, 0, 1, 0);
        guest_set_region(src, size, 1, 5, 1, 3, 1, 0);
        ctx->x[0] = 0;
        return;
    }
    case 0x06: { /* QueryMemory(MemoryInfo* x0, pageinfo* x1, addr x2) */
        uint64_t q = ctx->x[2];
        uint64_t addr = 0, size = 0;
        uint32_t state = 0, perm = 0, attr = 0;
        void *dst = guest_ptr(ctx->x[0]);
        void *page = guest_ptr(ctx->x[1]);
        static int logged;
        if (!dst) {
            ctx->x[0] = KR_BAD_ADDR;
            return;
        }
        if (guest_query(q, &addr, &size, &state, &perm, &attr) != 0) {
            addr = 0;
            size = 0x7000000000ull;
            state = 0;
            perm = 0;
            attr = 0;
        }
        write_info(dst, addr, size, state, perm);
        if (page && page != dst) {
            uint32_t zero = 0;
            memcpy(page, &zero, 4);
        }
        if (logged < 32) {
            logged++;
            host_log_sync("svc",
                          "QueryMemory q=0x%llx base=0x%llx size=0x%llx state=%u attr=%u perm=%u pc=0x%llx lr=0x%llx",
                          (unsigned long long)q, (unsigned long long)addr, (unsigned long long)size, state, attr,
                          perm, (unsigned long long)pc, (unsigned long long)ctx->x[30]);
        }
        ctx->x[1] = 0;
        ctx->x[0] = 0;
        return;
    }
    case 0x07:
        host_log_sync("svc", "ExitProcess (guest thread stops, shell stays)");
        pthread_exit(NULL);
        return;
    case 0x08: { /* CreateThread(entry, arg, sp, prio, core) -> x1 handle */
        Obj *t;
        pthread_mutex_lock(&g_mu);
        t = alloc_obj(KIND_THREAD);
        if (!t) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = KR_OOM;
            return;
        }
        t->entry = ctx->x[1];
        t->arg = ctx->x[2];
        t->sp = ctx->x[3];
        t->prio = (int)(uint32_t)ctx->x[4];
        t->core = (int32_t)(uint32_t)ctx->x[5] == -2 ? 0 : (int)(uint32_t)ctx->x[5];
        t->id = g_next_tid++;
        t->sig = calloc(1, sizeof(Sig));
        if (t->sig) {
            t->sig->refs = 1;
        }
        ctx->x[1] = t->handle;
        pthread_mutex_unlock(&g_mu);
        host_log_sync("svc", "CreateThread entry=0x%llx sp=0x%llx -> %u", (unsigned long long)t->entry,
                      (unsigned long long)t->sp, t->handle);
        ctx->x[0] = 0;
        return;
    }
    case 0x09: { /* StartThread(handle) */
        Obj *t;
        pthread_attr_t attr;
        pthread_mutex_lock(&g_mu);
        t = resolve((uint32_t)ctx->x[0]);
        if (!t || t->kind != KIND_THREAD) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = KR_BAD_HANDLE;
            return;
        }
        if (t->started) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = KR_BAD_STATE;
            return;
        }
        t->started = 1;
        pthread_mutex_unlock(&g_mu);
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 8u << 20);
        if (pthread_create(&t->host, &attr, thread_main, t) != 0) {
            pthread_attr_destroy(&attr);
            ctx->x[0] = KR_OOM;
            return;
        }
        pthread_detach(t->host);
        pthread_attr_destroy(&attr);
        ctx->x[0] = 0;
        return;
    }
    case 0x0A: { /* ExitThread */
        Obj *t = current_thread();
        host_log_sync("svc", "ExitThread id=%llu", (unsigned long long)(t ? t->id : 0));
        if (t) {
            pthread_mutex_lock(&g_mu);
            t->exited = 1;
            if (t->sig) mark_event_locked(t->sig);
            wake_all();
            pthread_mutex_unlock(&g_mu);
        }
        pthread_exit(NULL);
        return;
    }
    case 0x0B: { /* SleepThread(ns). Zero and negative yield modes relinquish the worker. */
        int64_t ns = (int64_t)ctx->x[0];
        struct timespec ts;
        if (ns <= 0) {
            sched_yield();
        } else {
            if (ns > 2000000000ll) {
                static int capped;
                if (!capped) {
                    capped = 1;
                    host_log_sync("svc", "SleepThread capped at 2s (asked %lld ns)", (long long)ctx->x[0]);
                }
                ns = 2000000000ll;
            }
            ts.tv_sec = (time_t)(ns / 1000000000ll);
            ts.tv_nsec = (long)(ns % 1000000000ll);
            nanosleep(&ts, NULL);
        }
        ctx->x[0] = 0;
        return;
    }
    case 0x0C: { /* GetThreadPriority(handle = w1) -> w1 */
        Obj *t;
        pthread_mutex_lock(&g_mu);
        t = resolve((uint32_t)ctx->x[1]);
        if (!t || t->kind != KIND_THREAD) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = KR_BAD_HANDLE;
            return;
        }
        ctx->x[1] = (uint32_t)t->prio;
        pthread_mutex_unlock(&g_mu);
        ctx->x[0] = 0;
        return;
    }
    case 0x0D: { /* SetThreadPriority(handle, prio) */
        Obj *t;
        pthread_mutex_lock(&g_mu);
        t = resolve((uint32_t)ctx->x[0]);
        if (!t || t->kind != KIND_THREAD) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = KR_BAD_HANDLE;
            return;
        }
        t->prio = (int)(uint32_t)ctx->x[1];
        pthread_mutex_unlock(&g_mu);
        ctx->x[0] = 0;
        return;
    }
    case 0x0E: { /* GetThreadCoreMask(handle = w2) -> w1 core, x2 mask */
        Obj *t;
        pthread_mutex_lock(&g_mu);
        t = resolve((uint32_t)ctx->x[2]);
        if (!t || t->kind != KIND_THREAD) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = KR_BAD_HANDLE;
            return;
        }
        ctx->x[1] = (uint32_t)t->core;
        ctx->x[2] = t->affinity ? t->affinity : 1;
        pthread_mutex_unlock(&g_mu);
        ctx->x[0] = 0;
        return;
    }
    case 0x0F: { /* SetThreadCoreMask(handle, core, mask) */
        Obj *t;
        int32_t core;
        pthread_mutex_lock(&g_mu);
        t = resolve((uint32_t)ctx->x[0]);
        if (!t || t->kind != KIND_THREAD) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = KR_BAD_HANDLE;
            return;
        }
        core = (int32_t)(uint32_t)ctx->x[1];
        if (core >= 0) {
            t->core = core;
        }
        if (ctx->x[2]) {
            t->affinity = ctx->x[2];
        }
        pthread_mutex_unlock(&g_mu);
        ctx->x[0] = 0;
        return;
    }
    case 0x10: { /* GetCurrentProcessorNumber */
        Obj *t = current_thread();
        ctx->x[0] = t ? (uint32_t)t->core : 0;
        return;
    }
    case 0x11: { /* SignalEvent */
        Obj *e;
        pthread_mutex_lock(&g_mu);
        e = resolve((uint32_t)ctx->x[0]);
        if (!e || (e->kind != KIND_EVENT && e->kind != KIND_THREAD)) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = KR_BAD_HANDLE;
            return;
        }
        if (e->sig) mark_event_locked(e->sig);
        wake_all();
        pthread_mutex_unlock(&g_mu);
        ctx->x[0] = 0;
        return;
    }
    case 0x12: /* ClearEvent */
    case 0x17: { /* ResetSignal */
        Obj *e;
        pthread_mutex_lock(&g_mu);
        e = resolve((uint32_t)ctx->x[0]);
        if (!e || !e->sig) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = e ? 0 : KR_BAD_HANDLE;
            return;
        }
        if (imm == 0x17 && !e->sig->signaled) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = KR_BAD_STATE;
            return;
        }
        e->sig->signaled = 0;
        pthread_mutex_unlock(&g_mu);
        ctx->x[0] = 0;
        return;
    }
    case 0x13: { /* MapSharedMemory(handle, addr, size, perm) */
        Obj *sm;
        uint64_t addr = ctx->x[1], size = ctx->x[2];
        pthread_mutex_lock(&g_mu);
        sm = resolve((uint32_t)ctx->x[0]);
        if (!sm || sm->kind != KIND_SHMEM) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = KR_BAD_HANDLE;
            return;
        }
        if (sm->is_hid && size != sm->backing_n) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = KR_BAD_SIZE;
            return;
        }
        if (guest_commit(addr, size) != 0 ||
            (sm->is_hid && hid_map_shared(guest_ptr(addr), (size_t)size) != 0)) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = KR_OOM;
            return;
        }
        if (sm->backing && guest_ptr(addr)) {
            size_t n = size < sm->backing_n ? (size_t)size : sm->backing_n;
            memcpy(guest_ptr(addr), sm->backing, n);
        }
        guest_set_region(addr, size, 1, 6, 1, (uint32_t)ctx->x[3] & 7u, 0, 0);
        sm->map_addr = addr;
        sm->map_size = size;
        pthread_mutex_unlock(&g_mu);
        ctx->x[0] = 0;
        return;
    }
    case 0x14: /* UnmapSharedMemory */
        if (ctx->x[2] == hid_shared_size()) hid_unmap_shared(guest_ptr(ctx->x[1]));
        guest_set_region(ctx->x[1], ctx->x[2], 1, 0, 1, 0, 0, 0);
        ctx->x[0] = 0;
        return;
    case 0x15: { /* CreateTransferMemory(addr, size, perm) -> x1 */
        Obj *tm;
        pthread_mutex_lock(&g_mu);
        tm = alloc_obj(KIND_TMEM);
        if (!tm) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = KR_OOM;
            return;
        }
        tm->map_addr = ctx->x[1];
        tm->map_size = ctx->x[2];
        tm->perm = (uint32_t)ctx->x[3];
        ctx->x[1] = tm->handle;
        pthread_mutex_unlock(&g_mu);
        ctx->x[0] = 0;
        return;
    }
    case 0x16: { /* CloseHandle */
        Obj *o;
        uint32_t h = (uint32_t)ctx->x[0];
        if (h == H_CUR_THREAD || h == H_CUR_PROCESS) {
            ctx->x[0] = 0;
            return;
        }
        pthread_mutex_lock(&g_mu);
        o = resolve(h);
        if (!o) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = KR_BAD_HANDLE;
            return;
        }
        if (o->sig && --o->sig->refs <= 0) {
            free(o->sig);
        }
        if (o->display_note && --o->display_note->refs == 0) free(o->display_note);
        if (o->resolution_event && --o->resolution_event->refs == 0) free(o->resolution_event);
        uint32_t closed_group = o->kind == KIND_SESSION ? o->ipc_group : 0;
        if (o->kind == KIND_SESSION) ipc_svc_resource_change(o->name, -1);
        free(o->backing);
        memset(o, 0, sizeof *o);
        if (closed_group) {
            unsigned i;
            for (i = 1; i < MAX_OBJ; ++i)
                if (g_obj[i].kind == KIND_SESSION && g_obj[i].ipc_group == closed_group) break;
            if (i == MAX_OBJ) ipc_domain_destroy(closed_group);
        }
        pthread_mutex_unlock(&g_mu);
        ctx->x[0] = 0;
        return;
    }
    case 0x18: { /* WaitSynchronization(index in x1, handles, count, timeout) */
        uint64_t addr = ctx->x[1];
        int32_t count = (int32_t)(uint32_t)ctx->x[2];
        int64_t timeout = (int64_t)ctx->x[3];
        uint32_t handles[64], result = 0, invalid_handle = 0;
        Sig *events[64] = {0};
        Obj *threads[64] = {0};
        uint64_t ids[64] = {0};
        struct timespec deadline = {0};
        int expired = timeout == 0;
        int selected = -1;
        if (count < 0 || count > 64) {
            ctx->x[0] = KR(119);
            return;
        }
        if (count) {
            size_t bytes = (size_t)count * sizeof(handles[0]);
            if (!guest_range_committed(addr, bytes)) {
                ctx->x[0] = KR_BAD_ADDR;
                ctx->x[1] = UINT64_MAX;
                return;
            }
            memcpy(handles, guest_ptr(addr), bytes);
        }
        Obj *self = current_thread();
        if (!self) {
            ctx->x[0] = KR_OOM;
            ctx->x[1] = UINT64_MAX;
            return;
        }
        if (timeout > 0) deadline = deadline_after_ns(timeout);
        pthread_mutex_lock(&g_mu);
        for (int i = 0; i < count; ++i) {
            Obj *o = resolve(handles[i]);
            if (!o) {
                invalid_handle = handles[i];
                result = KR_BAD_HANDLE;
                break;
            }
            if (o->kind == KIND_THREAD) {
                threads[i] = o;
                ids[i] = o->id;
            }
            if (o->sig) {
                events[i] = o->sig;
                ++events[i]->refs;
            }
        }
        EventWait wait = {.thread = self, .events = events, .join_threads = threads,
                          .count = count, .delivered = -1};
        int listening = 0;
        unsigned resumed_after_reset = 0;
        while (!result && selected < 0) {
            if (wait.delivered >= 0) {
                selected = wait.delivered;
                if (!events[selected]->signaled) resumed_after_reset = ++g_resumed_after_reset;
                break;
            }
            if (self->cancel) {
                self->cancel = 0;
                result = KR_CANCELLED;
                break;
            }
            for (int i = 0; i < count; ++i) {
                int ready;
                if (threads[i] && threads[i]->kind == KIND_THREAD && threads[i]->id == ids[i]) {
                    ready = threads[i]->exited;
                } else {
                    ready = events[i] && events[i]->signaled;
                }
                if (ready) {
                    selected = i;
                    break;
                }
            }
            if (selected >= 0) break;
            if (expired) {
                result = KR_TIMED_OUT;
                break;
            }
            if (!listening) {
                wait.next = g_event_waits;
                g_event_waits = &wait;
                listening = 1;
            }
            if (timeout < 0) pthread_cond_wait(&g_cv, &g_mu);
            else expired = pthread_cond_timedwait(&g_cv, &g_mu, &deadline) != 0;
        }
        if (listening) {
            EventWait **link = &g_event_waits;
            while (*link != &wait) link = &(*link)->next;
            *link = wait.next;
        }
        for (int i = 0; i < count; ++i) {
            if (events[i] && --events[i]->refs == 0) free(events[i]);
        }
        pthread_mutex_unlock(&g_mu);
        if (resumed_after_reset && !(resumed_after_reset & (resumed_after_reset - 1)))
            host_log("svc", "Resumed game job after its event was reset (total %u)", resumed_after_reset);
        if (result == KR_BAD_HANDLE) host_log_sync("svc", "WaitSynchronization bad handle 0x%x", invalid_handle);
        ctx->x[0] = result;
        ctx->x[1] = selected < 0 ? UINT64_MAX : (uint64_t)selected;
        return;
    }
    case 0x19: { /* CancelSynchronization */
        Obj *t;
        pthread_mutex_lock(&g_mu);
        t = resolve((uint32_t)ctx->x[0]);
        if (!t || t->kind != KIND_THREAD) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = KR_BAD_HANDLE;
            return;
        }
        t->cancel = 1;
        t->woken = 1;
        if (t->map_size >= 1 && t->map_size <= 3) wake_worker(t);
        else wake_all();
        pthread_mutex_unlock(&g_mu);
        ctx->x[0] = 0;
        return;
    }
    case 0x1A: { /* ArbitrateLock(owner, addr, tag) */
        uint32_t owner = (uint32_t)ctx->x[0];
        uint64_t addr = ctx->x[1];
        Obj *self;
        if (!sync_word_valid(addr)) {
            ctx->x[0] = KR_BAD_ADDR;
            return;
        }
        self = current_thread();
        if (!self) {
            ctx->x[0] = KR_OOM;
            return;
        }
        pthread_mutex_lock(&g_mu);
        if (load32(addr) != (owner | HAS_WAITERS)) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = 0;
            return;
        }
        self->woken = 0;
        self->wait_tag = (uint32_t)ctx->x[2];
        record_wait(self, ctx);
        self->map_addr = addr;
        self->map_size = 1;
        ctx->x[0] = wait_worker(self, -1, NULL);
        self->map_size = 0;
        self->cancel = 0;
        pthread_mutex_unlock(&g_mu);
        return;
    }
    case 0x1B: /* ArbitrateUnlock(addr) */
        if (!sync_word_valid(ctx->x[0])) {
            ctx->x[0] = KR_BAD_ADDR;
            return;
        }
        pthread_mutex_lock(&g_mu);
        mutex_unlock(ctx->x[0]);
        pthread_mutex_unlock(&g_mu);
        ctx->x[0] = 0;
        return;
    case 0x1C: { /* WaitProcessWideKeyAtomic(mutex, key, tag, timeout) */
        uint64_t maddr = ctx->x[0], key = ctx->x[1];
        int64_t timeout = (int64_t)ctx->x[3];
        struct timespec deadline = {0};
        uint32_t result = 0;
        Obj *self;
        if (!sync_word_valid(maddr) || !sync_word_valid(key) || maddr == key) {
            ctx->x[0] = KR_BAD_ADDR;
            return;
        }
        self = current_thread();
        if (!self) {
            ctx->x[0] = KR_OOM;
            return;
        }
        if (timeout > 0) {
            deadline = deadline_after_ns(timeout);
        }
        pthread_mutex_lock(&g_mu);
        store32(key, 1);
        self->woken = 0;
        self->wait_tag = (uint32_t)ctx->x[2];
        record_wait(self, ctx);
        self->condition_mutex = maddr;
        self->map_addr = key;
        self->map_size = 2;
        mutex_unlock(maddr);
        result = wait_worker(self, timeout, &deadline);
        self->cancel = 0;
        self->map_size = 0;
        if (result) {
            clear_key_if_empty(key);
        }
        pthread_mutex_unlock(&g_mu);
        ctx->x[0] = result;
        return;
    }
    case 0x1D: { /* SignalProcessWideKey(key, count) */
        uint64_t key = ctx->x[0];
        int32_t count = (int32_t)(uint32_t)ctx->x[1];
        Obj *queued[MAX_OBJ];
        int n = 0;
        if (!sync_word_valid(key)) {
            ctx->x[0] = KR_BAD_ADDR;
            return;
        }
        pthread_mutex_lock(&g_mu);
        for (int i = 1; i < MAX_OBJ; ++i) {
            if (waiting_for(&g_obj[i], key, 2)) queued[n++] = &g_obj[i];
        }
        if (n > 1) qsort(queued, n, sizeof(queued[0]), compare_waiters);
        const int limit = count > 0 && count < n ? count : n;
        for (int i = 0; i < limit; ++i) resume_condition_wait(queued[i]);
        if (limit == n) {
            store32(key, 0);
        }
        pthread_mutex_unlock(&g_mu);
        ctx->x[0] = 0;
        return;
    }
    case 0x1F: { /* ConnectToNamedPort(name) -> x1 handle */
        char name[13];
        uint32_t h;
        void *p = guest_ptr(ctx->x[1]);
        memset(name, 0, sizeof name);
        if (!p) {
            ctx->x[0] = KR_NOT_FOUND;
            return;
        }
        memcpy(name, p, 12);
        h = ipc_connect_named_port(name);
        if (!h) {
            ctx->x[0] = KR_NOT_FOUND;
            return;
        }
        ctx->x[1] = h;
        ctx->x[0] = 0;
        return;
    }
    case 0x21: /* SendSyncRequest(session). Buffer is the thread IPC page at tpidrro. */
        ctx->x[0] = ipc_send_sync_request(ctx, (uint32_t)ctx->x[0], ctx->tpidrro_el0, 0x100);
        return;
    case 0x22: /* SendSyncRequestWithUserBuffer(buf, size, session) */
        ctx->x[0] = ipc_send_sync_request(ctx, (uint32_t)ctx->x[2], ctx->x[0], ctx->x[1]);
        return;
    case 0x25: { /* GetThreadId. x1 = handle. If x0 is a guest pointer, the id is stored there too. */
        Obj *t;
        uint64_t id;
        void *out;
        uint32_t handle = (uint32_t)ctx->x[1];
        pthread_mutex_lock(&g_mu);
        t = resolve(handle);
        if (!t || t->kind != KIND_THREAD) {
            t = resolve((uint32_t)ctx->x[0]);
            if (!t || t->kind != KIND_THREAD) {
                pthread_mutex_unlock(&g_mu);
                ctx->x[0] = KR_BAD_HANDLE;
                return;
            }
            id = t->id ? t->id : t->handle;
            pthread_mutex_unlock(&g_mu);
            ctx->x[1] = id;
            ctx->x[0] = 0;
            return;
        }
        id = t->id ? t->id : t->handle;
        pthread_mutex_unlock(&g_mu);
        out = guest_ptr(ctx->x[0]);
        if (out) {
            memcpy(out, &id, 8);
        }
        host_log_sync("svc", "GetThreadId handle=%u id=%llu out=%p", handle, (unsigned long long)id, out);
        ctx->x[1] = id;
        ctx->x[0] = 0;
        return;
    }
    case 0x26: { /* Break(reason, arg, size) */
        uint32_t reason = (uint32_t)ctx->x[0];
        uint32_t word = 0;
        void *argp = guest_ptr(ctx->x[1]);
        if (argp && ctx->x[2] >= 4) {
            memcpy(&word, argp, 4);
        }
        host_log_sync("svc", "Break reason=0x%x arg=0x%llx size=0x%llx u32=0x%08x pc=0x%llx lr=0x%llx", reason,
                      (unsigned long long)ctx->x[1], (unsigned long long)ctx->x[2], word,
                      (unsigned long long)pc, (unsigned long long)ctx->x[30]);
        log_guest_frames("svc", ctx);
        ipc_dump_recent();
        if (reason & 0x80000000u) {
            ctx->x[0] = 0;
            return;
        }
        host_log_sync("svc", "Break stops the guest thread");
        pthread_exit(NULL);
        return;
    }
    case 0x27: { /* OutputDebugString */
        void *p = guest_ptr(ctx->x[0]);
        uint64_t n = ctx->x[1];
        char buf[240];
        if (!p || !n) {
            host_log_sync("guest", "debug string empty");
        } else {
            if (n > 200) {
                n = 200;
            }
            memcpy(buf, p, (size_t)n);
            buf[n] = '\0';
            host_log_sync("guest", "%s", buf);
        }
        ctx->x[0] = 0;
        return;
    }
    case 0x28: /* ReturnFromException */
        host_log_sync("svc", "ReturnFromException pc=0x%llx", (unsigned long long)pc);
        ctx->x[0] = 0;
        return;
    case 0x29: /* GetInfo(id = w1) -> x1 */
    case 0x6F: /* GetSystemInfo, same register shape */
        ctx->x[1] = info_value((uint32_t)ctx->x[1]);
        ctx->x[0] = 0;
        return;
    case 0x2C: { /* MapPhysicalMemory */
        const uint64_t addr = ctx->x[0], size = ctx->x[1];
        pthread_mutex_lock(&g_physical_mu);
        int rc = guest_commit_physical(addr, size);
        if (!rc) rc = guest_set_region(addr, size, 1, 5, 1, 3, 0, 0);
        pthread_mutex_unlock(&g_physical_mu);
        ctx->x[0] = rc ? KR_OOM : 0;
        return;
    }
    case 0x2D: { /* UnmapPhysicalMemory */
        const uint64_t addr = ctx->x[0], size = ctx->x[1];
        pthread_mutex_lock(&g_physical_mu);
        int rc = guest_set_region(addr, size, 1, 0, 1, 0, 0, 0);
        uint64_t freed = 0;
        if (!rc) {
            guest_mark_physical_release(addr, size);
            freed = sar_gpu_discard_physical ? sar_gpu_discard_physical(addr, size) :
                                               guest_discard_physical(addr, size);
        }
        pthread_mutex_unlock(&g_physical_mu);
        host_log("mem", "UnmapPhysicalMemory %llx +%llx returned %llu KiB",
                 (unsigned long long)addr, (unsigned long long)size, (unsigned long long)(freed >> 10));
        ctx->x[0] = rc ? KR_OOM : 0;
        return;
    }
    case 0x32: /* SetThreadActivity */
        ctx->x[0] = 0;
        return;
    case 0x33: { /* GetThreadContext3(out, handle) */
        Obj *t;
        void *dst = guest_ptr(ctx->x[0]);
        if (!dst) {
            ctx->x[0] = KR_BAD_ADDR;
            return;
        }
        pthread_mutex_lock(&g_mu);
        t = resolve((uint32_t)ctx->x[1]);
        pthread_mutex_unlock(&g_mu);
        if (!t || t->kind != KIND_THREAD) {
            ctx->x[0] = KR_BAD_HANDLE;
            return;
        }
        fill_context(t == current_thread() ? ctx : NULL, dst);
        ctx->x[0] = 0;
        return;
    }
    case 0x34: { /* WaitForAddress(addr, type, value, timeout) */
        uint64_t addr = ctx->x[0];
        uint32_t type = (uint32_t)ctx->x[1];
        int64_t timeout = (int64_t)ctx->x[3];
        size_t width = type == 3 ? sizeof(uint64_t) : sizeof(uint32_t);
        uint32_t result = 0;
        struct timespec deadline = {0};
        Obj *self;
        if (type > 3) {
            ctx->x[0] = KR_BAD_ENUM;
            return;
        }
        if ((addr & (width - 1u)) || !guest_range_committed(addr, width)) {
            ctx->x[0] = KR_BAD_ADDR;
            return;
        }
        self = current_thread();
        if (!self) {
            ctx->x[0] = KR_OOM;
            return;
        }
        if (timeout > 0) {
            deadline = deadline_after_ns(timeout);
        }
        pthread_mutex_lock(&g_mu);
        if (!address_matches(addr, type, ctx->x[2])) {
            result = KR_BAD_STATE;
        } else if (timeout == 0) {
            result = KR_TIMED_OUT;
        } else {
            self->woken = 0;
            self->map_addr = addr;
            self->map_size = 3;
            record_wait(self, ctx);
            self->address_wait.mode = type;
            self->address_wait.expected = type == 3 ? ctx->x[2] : (uint32_t)ctx->x[2];
            result = wait_worker(self, timeout, &deadline);
            self->cancel = 0;
            self->map_size = 0;
        }
        pthread_mutex_unlock(&g_mu);
        ctx->x[0] = result;
        return;
    }
    case 0x35: { /* SignalToAddress(addr, type, value, count) */
        uint64_t addr = ctx->x[0];
        uint32_t type = (uint32_t)ctx->x[1], value = (uint32_t)ctx->x[2];
        int32_t count = (int32_t)(uint32_t)ctx->x[3];
        Obj *queued[MAX_OBJ];
        int waiting = 0;
        int report_first = 0;
        if (type > 2) {
            ctx->x[0] = KR_BAD_ENUM;
            return;
        }
        if (!sync_word_valid(addr)) {
            ctx->x[0] = KR_BAD_ADDR;
            return;
        }
        pthread_mutex_lock(&g_mu);
        for (int i = 1; i < MAX_OBJ; ++i) {
            if (waiting_for(&g_obj[i], addr, 3)) queued[waiting++] = &g_obj[i];
        }
        const int limit = count > 0 && count < waiting ? count : waiting;
        if (type != 0) {
            uint32_t next = value + 1u;
            if (type == 2 && waiting) next = limit == waiting ? value - 1u : value;
            const int matched = next == value ? load32(addr) == value : cas32(addr, value, next);
            if (!matched) {
                pthread_mutex_unlock(&g_mu);
                ctx->x[0] = KR_BAD_STATE;
                return;
            }
        }
        ++g_address_signals[type];
        if (limit < waiting) {
            Obj *first_slot = queued[0];
            qsort(queued, waiting, sizeof(queued[0]), compare_waiters);
            if (first_slot != queued[0]) report_first = ++g_address_reordered == 1;
        }
        for (int i = 0; i < limit; ++i) {
            queued[i]->woken = 1;
            queued[i]->map_size = 0;
            wake_worker(queued[i]);
        }
        pthread_mutex_unlock(&g_mu);
        if (report_first) host_log("sched", "Contended address wake selected by priority and arrival order");
        ctx->x[0] = 0;
        return;
    }
    case 0x45: { /* CreateEvent -> x1 writable, x2 readable */
        Obj *w;
        Obj *r;
        Sig *sig = calloc(1, sizeof *sig);
        if (!sig) {
            ctx->x[0] = KR_OOM;
            return;
        }
        sig->refs = 2;
        pthread_mutex_lock(&g_mu);
        w = alloc_obj(KIND_EVENT);
        r = w ? alloc_obj(KIND_EVENT) : NULL;
        if (!r) {
            if (w) memset(w, 0, sizeof *w);
            pthread_mutex_unlock(&g_mu);
            free(sig);
            ctx->x[0] = KR_OOM;
            return;
        }
        w->sig = sig;
        r->sig = sig;
        Obj *thread = g_key_ok ? pthread_getspecific(g_key) : NULL;
        if (thread && thread->event_capture && !*thread->event_capture) {
            ++sig->refs;
            *thread->event_capture = sig;
        }
        ctx->x[1] = w->handle;
        ctx->x[2] = r->handle;
        pthread_mutex_unlock(&g_mu);
        ctx->x[0] = 0;
        return;
    }
    case 0x50: { /* CreateSharedMemory(size) -> x1 */
        Obj *sm;
        size_t n = (size_t)ctx->x[1];
        pthread_mutex_lock(&g_mu);
        sm = alloc_obj(KIND_SHMEM);
        if (!sm) {
            pthread_mutex_unlock(&g_mu);
            ctx->x[0] = KR_OOM;
            return;
        }
        sm->backing_n = n;
        sm->backing = n ? calloc(1, n) : NULL;
        ctx->x[1] = sm->handle;
        pthread_mutex_unlock(&g_mu);
        ctx->x[0] = 0;
        return;
    }
    case 0x51: { /* MapTransferMemory(handle, addr, size, perm) */
        Obj *tm;
        pthread_mutex_lock(&g_mu);
        tm = resolve((uint32_t)ctx->x[0]);
        pthread_mutex_unlock(&g_mu);
        if (!tm || tm->kind != KIND_TMEM) {
            ctx->x[0] = KR_BAD_HANDLE;
            return;
        }
        if (guest_commit(ctx->x[1], ctx->x[2]) != 0) {
            ctx->x[0] = KR_OOM;
            return;
        }
        if (tm->map_addr && tm->map_size) {
            copy_guest(ctx->x[1], tm->map_addr, ctx->x[2] < tm->map_size ? ctx->x[2] : tm->map_size);
        }
        guest_set_region(ctx->x[1], ctx->x[2], 1, 13, 1, (uint32_t)ctx->x[3] & 7u, 0, 0);
        ctx->x[0] = 0;
        return;
    }
    case 0x52: /* UnmapTransferMemory */
        guest_set_region(ctx->x[1], ctx->x[2], 1, 0, 1, 0, 0, 0);
        ctx->x[0] = 0;
        return;
    default:
        unimpl(ctx, imm, pc);
        return;
    }
}
