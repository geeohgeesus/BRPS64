/* Horizon IPC, ported from SpaceAnimalsRecomp recomp/runtime/os/ipc.cpp.
 * TIPC RegisterClient (type 0x10, no outputs) replies with the three words
 * 0, 1, 0. Unimplemented commands reply with kernel NotImplemented (0x4201)
 * and do not invent handles. */
#include "ipc_svc.h"
#include "runtime.h"
#include "ps5host.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define IPC_SFCI 0x49434653u
#define IPC_SFCO 0x4F434653u
#define IPC_NOT_IMPL (1u | (33u << 9))
#define IPC_BAD_HANDLE (1u | (114u << 9))
#define IPC_MAX 16
#define IPC_RAW 0x100
#define IPC_RING 32
#define DOM_GROUPS 48
#define DOM_OBJS 24

int ipc_sess_get(uint32_t handle, char *name, size_t name_n, int *domain, uint32_t *group, uint16_t *ptr);
void ipc_sess_set(uint32_t handle, int domain, uint32_t group);
uint32_t ipc_sess_open(const char *name);
uint32_t ipc_sess_clone(uint32_t handle);

static char g_ring[IPC_RING][160];
static unsigned g_ring_i;
static unsigned g_ring_n;

static struct {
    int live;
    uint32_t next_id;
    struct {
        int live;
        uint32_t id;
        uint16_t ptr;
        char name[48];
    } obj[DOM_OBJS];
} g_dom[DOM_GROUPS];

static void ipc_log(const char *tag, const char *fmt, ...) {
    char body[140];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);
    host_log_sync(tag, "%s", body);
    snprintf(g_ring[g_ring_i % IPC_RING], sizeof g_ring[0], "[%s] %s", tag, body);
    g_ring_i++;
    if (g_ring_n < IPC_RING) {
        g_ring_n++;
    }
}

void ipc_dump_recent(void) {
    unsigned n = g_ring_n;
    unsigned start = g_ring_i - n;
    unsigned i;
    char copy[IPC_RING][160];
    for (i = 0; i < n; i++) {
        memcpy(copy[i], g_ring[(start + i) % IPC_RING], sizeof copy[i]);
    }
    host_log_sync("ipc", "recent %u", n);
    for (i = 0; i < n; i++) {
        host_log_sync("ipc", "recent %s", copy[i]);
    }
}

static uint32_t rd32(uint64_t addr) {
    uint32_t v = 0;
    void *p = guest_ptr(addr);
    if (p) {
        memcpy(&v, p, 4);
    }
    return v;
}

static pthread_mutex_t domain_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t dom_new(void) {
    uint32_t i;
    pthread_mutex_lock(&domain_lock);
    for (i = 1; i < DOM_GROUPS; i++) {
        if (!g_dom[i].live) {
            memset(&g_dom[i], 0, sizeof g_dom[i]);
            g_dom[i].live = 1;
            g_dom[i].next_id = 1;
            pthread_mutex_unlock(&domain_lock);
            return i;
        }
    }
    pthread_mutex_unlock(&domain_lock);
    return 0;
}

static uint32_t dom_add(uint32_t group, const char *name, uint16_t ptr) {
    uint32_t i;
    uint32_t id;
    if (!group || group >= DOM_GROUPS) return 0;
    pthread_mutex_lock(&domain_lock);
    if (!g_dom[group].live) { pthread_mutex_unlock(&domain_lock); return 0; }
    id = g_dom[group].next_id++;
    for (i = 0; i < DOM_OBJS; i++) {
        if (!g_dom[group].obj[i].live) {
            g_dom[group].obj[i].live = 1;
            g_dom[group].obj[i].id = id;
            g_dom[group].obj[i].ptr = ptr;
            snprintf(g_dom[group].obj[i].name, sizeof g_dom[group].obj[i].name, "%s", name ? name : "?");
            ipc_svc_resource_change(name, 1);
            pthread_mutex_unlock(&domain_lock);
            return id;
        }
    }
    pthread_mutex_unlock(&domain_lock);
    return 0;
}

static int dom_find(uint32_t group, uint32_t id, char *name, size_t name_n, uint16_t *ptr) {
    uint32_t i;
    if (!group || group >= DOM_GROUPS) {
        return 0;
    }
    pthread_mutex_lock(&domain_lock);
    for (i = 0; i < DOM_OBJS; i++) {
        if (g_dom[group].obj[i].live && g_dom[group].obj[i].id == id) {
            if (name && name_n) {
                snprintf(name, name_n, "%s", g_dom[group].obj[i].name);
            }
            if (ptr) {
                *ptr = g_dom[group].obj[i].ptr;
            }
            pthread_mutex_unlock(&domain_lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&domain_lock);
    return 0;
}

static void dom_erase(uint32_t group, uint32_t id) {
    uint32_t i;
    if (!group || group >= DOM_GROUPS) {
        return;
    }
    pthread_mutex_lock(&domain_lock);
    for (i = 0; i < DOM_OBJS; i++) {
        if (g_dom[group].obj[i].live && g_dom[group].obj[i].id == id) {
            ipc_svc_resource_change(g_dom[group].obj[i].name, -1);
            g_dom[group].obj[i].live = 0;
            break;
        }
    }
    pthread_mutex_unlock(&domain_lock);
}

void ipc_domain_destroy(uint32_t group) {
    if (!group || group >= DOM_GROUPS) return;
    pthread_mutex_lock(&domain_lock);
    for (unsigned i = 0; i < DOM_OBJS; ++i) {
        if (g_dom[group].obj[i].live) ipc_svc_resource_change(g_dom[group].obj[i].name, -1);
    }
    memset(&g_dom[group], 0, sizeof g_dom[group]);
    pthread_mutex_unlock(&domain_lock);
}

typedef struct {
    uint32_t type, nx, na, nb, nw, ndata, recv_mode;
    int special;
    uint64_t data;
} Parsed;

typedef struct {
    uint64_t addr, size;
    uint32_t mode;
} IpcBuf;

typedef struct {
    uint32_t cmd, result;
    uint64_t pid;
    uint32_t copy_h[IPC_MAX], move_h[IPC_MAX];
    uint32_t ncopy, nmove;
    IpcBuf x[IPC_MAX], a[IPC_MAX], b[IPC_MAX], w[IPC_MAX], c[IPC_MAX];
    uint32_t nx, na, nb, nw, nc;
    uint8_t in[IPC_RAW];
    size_t in_size;
    uint32_t in_obj[IPC_MAX];
    uint32_t nin_obj;
    uint8_t out[IPC_RAW];
    size_t out_n;
    uint32_t out_copy[IPC_MAX], out_move[IPC_MAX];
    uint32_t nout_copy, nout_move;
} Req;

static void take_in(Req *r, uint64_t addr, size_t n) {
    size_t c = n;
    void *p;
    r->in_size = n;
    if (c > sizeof r->in) {
        c = sizeof r->in;
    }
    p = c ? guest_ptr(addr) : NULL;
    if (p && c) {
        memcpy(r->in, p, c);
    }
}

static void parse(uint64_t buf, Parsed *p, Req *r) {
    uint32_t w0 = rd32(buf);
    uint32_t w1 = rd32(buf + 4);
    uint64_t q = buf + 8;
    uint32_t i;
    memset(p, 0, sizeof *p);
    p->type = w0 & 0xFFFFu;
    p->nx = (w0 >> 16) & 0xFu;
    p->na = (w0 >> 20) & 0xFu;
    p->nb = (w0 >> 24) & 0xFu;
    p->nw = (w0 >> 28) & 0xFu;
    p->ndata = w1 & 0x3FFu;
    p->recv_mode = (w1 >> 10) & 0xFu;
    p->special = (w1 >> 31) & 1;
    if (p->special) {
        uint32_t sh = rd32(q);
        uint32_t ncopy, nmove;
        q += 4;
        ncopy = (sh >> 1) & 0xFu;
        nmove = (sh >> 5) & 0xFu;
        if (sh & 1u) {
            void *pidp = guest_ptr(q);
            if (pidp) {
                memcpy(&r->pid, pidp, 8);
            }
            q += 8;
        }
        for (i = 0; i < ncopy; i++, q += 4) {
            if (r->ncopy < IPC_MAX) {
                r->copy_h[r->ncopy++] = rd32(q);
            }
        }
        for (i = 0; i < nmove; i++, q += 4) {
            if (r->nmove < IPC_MAX) {
                r->move_h[r->nmove++] = rd32(q);
            }
        }
    }
    for (i = 0; i < p->nx; i++, q += 8) {
        uint32_t a = rd32(q);
        uint32_t lo = rd32(q + 4);
        if (r->nx < IPC_MAX) {
            IpcBuf *b = &r->x[r->nx++];
            b->addr = lo | ((uint64_t)((a >> 12) & 0xFu) << 32) | ((uint64_t)((a >> 6) & 7u) << 36);
            b->size = a >> 16;
            b->mode = (a & 0x3Fu) | ((a >> 3) & 0x1C0u);
        }
    }
    for (i = 0; i < p->na; i++, q += 12) {
        uint32_t s = rd32(q), lo = rd32(q + 4), c = rd32(q + 8);
        if (r->na < IPC_MAX) {
            IpcBuf *b = &r->a[r->na++];
            b->addr = lo | ((uint64_t)((c >> 28) & 0xFu) << 32) | ((uint64_t)((c >> 2) & 7u) << 36);
            b->size = (uint64_t)s | ((uint64_t)((c >> 24) & 0xFu) << 32);
            b->mode = c & 3u;
        }
    }
    for (i = 0; i < p->nb; i++, q += 12) {
        uint32_t s = rd32(q), lo = rd32(q + 4), c = rd32(q + 8);
        if (r->nb < IPC_MAX) {
            IpcBuf *b = &r->b[r->nb++];
            b->addr = lo | ((uint64_t)((c >> 28) & 0xFu) << 32) | ((uint64_t)((c >> 2) & 7u) << 36);
            b->size = (uint64_t)s | ((uint64_t)((c >> 24) & 0xFu) << 32);
            b->mode = c & 3u;
        }
    }
    for (i = 0; i < p->nw; i++, q += 12) {
        uint32_t s = rd32(q), lo = rd32(q + 4), c = rd32(q + 8);
        if (r->nw < IPC_MAX) {
            IpcBuf *b = &r->w[r->nw++];
            b->addr = lo | ((uint64_t)((c >> 28) & 0xFu) << 32) | ((uint64_t)((c >> 2) & 7u) << 36);
            b->size = (uint64_t)s | ((uint64_t)((c >> 24) & 0xFu) << 32);
            b->mode = c & 3u;
        }
    }
    p->data = q;
    {
        uint32_t nc = p->recv_mode >= 2 ? (p->recv_mode == 2 ? 1 : p->recv_mode - 2) : 0;
        uint64_t caddr = p->data + 4ull * p->ndata;
        for (i = 0; i < nc; i++, caddr += 8) {
            uint32_t lo = rd32(caddr);
            uint32_t hi = rd32(caddr + 4);
            if (r->nc < IPC_MAX) {
                IpcBuf *b = &r->c[r->nc++];
                b->addr = lo | ((uint64_t)(hi & 0xFFFFu) << 32);
                b->size = hi >> 16;
            }
        }
    }
}

/* Same packing as upstream write_reply. TIPC with result 0 and no handles is 0, 1, 0. */
static void write_reply(uint64_t buf, uint64_t bufsize, const Req *r, int tipc, int domain, const uint32_t *ids,
                        uint32_t nids) {
    uint32_t w[8 + IPC_MAX * 2];
    uint8_t raw[IPC_RAW + 64];
    size_t nw = 0;
    size_t raw_n = 0;
    int special = r->nout_copy || r->nout_move;
    size_t i;
    void *dst;
    w[nw++] = 0;
    w[nw++] = 0;
    if (special) {
        w[nw++] = ((uint32_t)r->nout_copy << 1) | ((uint32_t)r->nout_move << 5);
    }
    for (i = 0; i < r->nout_copy && nw < sizeof w / sizeof w[0]; i++) {
        w[nw++] = r->out_copy[i];
    }
    for (i = 0; i < r->nout_move && nw < sizeof w / sizeof w[0]; i++) {
        w[nw++] = r->out_move[i];
    }
    if (tipc) {
        uint32_t result = r->result;
        memcpy(raw, &result, 4);
        raw_n = 4;
        if (r->out_n && raw_n + r->out_n <= sizeof raw) {
            memcpy(raw + raw_n, r->out, r->out_n);
            raw_n += r->out_n;
        }
    } else {
        size_t pad = (16 - (nw * 4) % 16) % 16;
        size_t extra;
        memset(raw, 0, sizeof raw);
        raw_n = pad;
        if (domain) {
            uint32_t dh[4] = {nids, 0, 0, 0};
            memcpy(raw + raw_n, dh, 16);
            raw_n += 16;
        }
        {
            uint32_t oh[4] = {IPC_SFCO, 0, r->result, 0};
            memcpy(raw + raw_n, oh, 16);
            raw_n += 16;
        }
        if (r->out_n && raw_n + r->out_n <= sizeof raw) {
            memcpy(raw + raw_n, r->out, r->out_n);
            raw_n += r->out_n;
        }
        for (i = 0; i < nids && raw_n + 4 <= sizeof raw; i++) {
            memcpy(raw + raw_n, &ids[i], 4);
            raw_n += 4;
        }
        extra = 16 - pad;
        if (raw_n + extra <= sizeof raw) {
            raw_n += extra;
        }
    }
    if (raw_n & 3u) {
        raw_n = (raw_n + 3u) & ~3u;
    }
    {
        size_t nwords = raw_n / 4;
        size_t total = nw * 4 + raw_n;
        w[0] = 0;
        w[1] = (uint32_t)nwords | (special ? 0x80000000u : 0);
        if (total > bufsize || total > sizeof raw + sizeof w) {
            ipc_log("ipc", "response too large %zu", total);
            return;
        }
        dst = guest_ptr(buf);
        if (!dst) {
            ipc_log("ipc", "reply buffer unmapped");
            return;
        }
        memcpy(dst, w, nw * 4);
        memcpy((uint8_t *)dst + nw * 4, raw, raw_n);
    }
}

static int add_object(Req *r, int domain, uint32_t *group, uint32_t session, const char *name, uint32_t *ids,
                     uint32_t *nids) {
    if (domain) {
        uint32_t id;
        if (*nids >= IPC_MAX) return 0;
        if (!*group) {
            *group = dom_new();
            if (*group) {
                ipc_sess_set(session, 1, *group);
            }
        }
        id = *group ? dom_add(*group, name, 0x8000) : 0;
        if (!id) {
            return 0;
        }
        ids[(*nids)++] = id;
        return 1;
    }
    {
        if (r->nout_move >= IPC_MAX) return 0;
        uint32_t h = ipc_sess_open(name);
        if (!h) {
            return 0;
        }
        r->out_move[r->nout_move++] = h;
        return 1;
    }
}

static void sm_handle(Req *r) {
    if (r->cmd == 0 || r->cmd == 4) {
        ipc_log("sm", "%s", r->cmd == 0 ? "RegisterClient" : "DetachClient");
        return;
    }
    if (r->cmd == 1) {
        char nm[9];
        uint32_t h;
        size_t n = r->in_size < 8 ? r->in_size : 8;
        memset(nm, 0, sizeof nm);
        if (n) {
            memcpy(nm, r->in, n);
        }
        if (!ipc_svc_known(nm)) {
            ipc_log("ipc", "UNSUPPORTED sm: cmd=1 %s", nm[0] ? nm : "?");
            r->result = IPC_NOT_IMPL;
            return;
        }
        h = ipc_sess_open(nm);
        if (!h) {
            ipc_log("ipc", "UNSUPPORTED sm: cmd=1 %s", nm);
            r->result = IPC_NOT_IMPL;
            return;
        }
        r->out_move[r->nout_move++] = h;
        ipc_log("sm", "GetService %s -> %u", nm, h);
        return;
    }
    ipc_log("ipc", "UNSUPPORTED sm: cmd=%u", r->cmd);
    r->result = IPC_NOT_IMPL;
}

static void dispatch_cmd(Req *r, const char *name, int domain, uint32_t *group, uint32_t session, uint32_t *ids,
                         uint32_t *nids, int tipc) {
    IpcCall call;
    int i;
    if (name && strcmp(name, "sm:") == 0) {
        sm_handle(r);
        return;
    }
    memset(&call, 0, sizeof call);
    call.svc = name;
    call.session = session;
    call.cmd = r->cmd;
    call.in = r->in;
    call.in_n = r->in_size;
    if (r->nx) {
        call.x_addr = r->x[0].addr;
        call.x_sz = r->x[0].size;
    }
    if (r->na) {
        call.a_addr = r->a[0].addr;
        call.a_sz = r->a[0].size;
    }
    if (r->na > 1) {
        call.a2_addr = r->a[1].addr;
        call.a2_sz = r->a[1].size;
    } else if (r->nx > 1) {
        call.a2_addr = r->x[1].addr;
        call.a2_sz = r->x[1].size;
    }
    if (r->nb) {
        call.b_addr = r->b[0].addr;
        call.b_sz = r->b[0].size;
    }
    if (r->nb > 1) {
        call.b2_addr = r->b[1].addr;
        call.b2_sz = r->b[1].size;
    }
    if (r->nc > 1) {
        call.c2_addr = r->c[1].addr;
        call.c2_sz = r->c[1].size;
    }
    if (r->nw) {
        call.w_addr = r->w[0].addr;
        call.w_sz = r->w[0].size;
    }
    if (r->nc) {
        call.c_addr = r->c[0].addr;
        call.c_sz = r->c[0].size;
    }
    call.nin_copy = r->ncopy < 4 ? (int)r->ncopy : 4;
    call.nin_move = r->nmove < 4 ? (int)r->nmove : 4;
    if (call.nin_copy) {
        memcpy(call.in_copy, r->copy_h, (size_t)call.nin_copy * 4);
    }
    if (call.nin_move) {
        memcpy(call.in_move, r->move_h, (size_t)call.nin_move * 4);
    }
    ipc_svc_call(&call);
    if (!call.ok) {
        ipc_log("ipc", "UNSUPPORTED %s cmd=%u", name && name[0] ? name : "?", r->cmd);
        r->result = IPC_NOT_IMPL;
        return;
    }
    r->result = call.result;
    if (call.raw_n) {
        memcpy(r->out, call.raw, call.raw_n);
        r->out_n = call.raw_n;
    }
    for (i = 0; i < call.ncopy && r->nout_copy < IPC_MAX; i++) {
        r->out_copy[r->nout_copy++] = call.copy_h[i];
    }
    for (i = 0; i < call.nmove && r->nout_move < IPC_MAX; i++) {
        r->out_move[r->nout_move++] = call.move_h[i];
    }
    /* TIPC clients read a move handle. A domain id would show up as handle 0. */
    for (i = 0; i < call.nchild; i++) {
        if (!add_object(r, domain && !tipc, group, session, call.child[i], ids, nids)) r->result = IPC_NOT_IMPL;
        ipc_svc_resource_change(call.child[i], -1);
    }
}

uint32_t ipc_connect_named_port(const char *name) {
    uint32_t h;
    if (!name || strcmp(name, "sm:") != 0) {
        ipc_log("ipc", "ConnectToNamedPort %s unknown", name ? name : "?");
        return 0;
    }
    h = ipc_sess_open("sm:");
    if (h) {
        ipc_log("ipc", "ConnectToNamedPort sm: -> %u", h);
    }
    return h;
}

uint32_t ipc_send_sync_request(CPUState *ctx, uint32_t handle, uint64_t buf, uint64_t size) {
    Parsed p;
    Req r;
    char name[48];
    char target[48];
    int domain = 0;
    uint32_t group = 0;
    uint16_t ptr = 0x8000;
    int tipc;
    uint32_t out_ids[IPC_MAX];
    uint32_t nids = 0;
    (void)ctx;
    memset(&r, 0, sizeof r);
    memset(name, 0, sizeof name);
    memset(target, 0, sizeof target);
    if (!buf || !size || !guest_ptr(buf)) {
        ipc_log("ipc", "SendSyncRequest handle=%u buffer missing", handle);
        return IPC_BAD_HANDLE;
    }
    if (!ipc_sess_get(handle, name, sizeof name, &domain, &group, &ptr)) {
        ipc_log("ipc", "SendSyncRequest on an invalid handle 0x%x", handle);
        return IPC_BAD_HANDLE;
    }
    snprintf(target, sizeof target, "%s", name);
    parse(buf, &p, &r);
    tipc = p.type >= 16;
    if (p.type == 2 || p.type == 15) {
        ipc_log("ipc", "close %s", name);
        return 0;
    }
    if (tipc) {
        r.cmd = p.type - 16;
        take_in(&r, p.data, 4ull * p.ndata);
    } else {
        uint64_t raw = (p.data + 15ull) & ~15ull;
        uint64_t hdr = raw;
        uint32_t dom_type = 0, dom_obj = 0, dom_size = 0, dom_nin = 0;
        if (domain && (p.type == 4 || p.type == 6)) {
            uint8_t b[16];
            void *hp = guest_ptr(raw);
            memset(b, 0, sizeof b);
            if (hp) {
                memcpy(b, hp, 16);
            }
            dom_type = b[0];
            dom_nin = b[1];
            dom_size = (uint32_t)b[2] | ((uint32_t)b[3] << 8);
            memcpy(&dom_obj, b + 4, 4);
            hdr = raw + 16;
            if (dom_type == 2) {
                Req empty;
                memset(&empty, 0, sizeof empty);
                dom_erase(group, dom_obj);
                write_reply(buf, size, &empty, 0, 1, NULL, 0);
                return 0;
            }
            if (!dom_find(group, dom_obj, target, sizeof target, &ptr)) {
                ipc_log("ipc", "%s: unknown domain object %u", name, dom_obj);
                return IPC_BAD_HANDLE;
            }
            if (dom_nin > IPC_MAX) {
                dom_nin = IPC_MAX;
            }
            {
                uint32_t i;
                for (i = 0; i < dom_nin; i++) {
                    r.in_obj[r.nin_obj++] = rd32(hdr + dom_size + 4ull * i);
                }
            }
        }
        if (rd32(hdr) != IPC_SFCI) {
            ipc_log("ipc", "%s: unexpected CMIF header 0x%08x (type %u)", target, rd32(hdr), p.type);
        }
        r.cmd = rd32(hdr + 8);
        {
            size_t avail = 4ull * p.ndata > (hdr + 16 - p.data) ? 4ull * p.ndata - (hdr + 16 - p.data) : 0;
            size_t in_n = domain && dom_size >= 16 && dom_size - 16 < avail ? dom_size - 16 : avail;
            take_in(&r, hdr + 16, in_n);
        }
        if (p.type == 5 || p.type == 7) {
            if (r.cmd == 0) {
                uint32_t id;
                if (!group) {
                    group = dom_new();
                }
                id = group ? dom_add(group, name, ptr) : 0;
                if (!id) {
                    r.result = IPC_NOT_IMPL;
                } else {
                    ipc_sess_set(handle, 1, group);
                    memcpy(r.out, &id, 4);
                    r.out_n = 4;
                }
                write_reply(buf, size, &r, 0, 0, NULL, 0);
                return 0;
            }
            if (r.cmd == 1) {
                uint32_t id = 0;
                char oname[48];
                if (r.in_size >= 4) {
                    memcpy(&id, r.in, 4);
                }
                if (!dom_find(group, id, oname, sizeof oname, NULL)) {
                    r.result = IPC_BAD_HANDLE;
                } else {
                    uint32_t h = ipc_sess_open(oname);
                    if (!h) {
                        r.result = IPC_NOT_IMPL;
                    } else if (r.nout_move < IPC_MAX) {
                        r.out_move[r.nout_move++] = h;
                    }
                }
                write_reply(buf, size, &r, 0, 0, NULL, 0);
                return 0;
            }
            if (r.cmd == 2 || r.cmd == 4) {
                uint32_t h = ipc_sess_clone(handle);
                if (!h) {
                    r.result = IPC_NOT_IMPL;
                } else if (r.nout_move < IPC_MAX) {
                    r.out_move[r.nout_move++] = h;
                }
                write_reply(buf, size, &r, 0, 0, NULL, 0);
                return 0;
            }
            if (r.cmd == 3) {
                uint16_t sz = ptr;
                memset(r.out, 0, 4);
                memcpy(r.out, &sz, 2);
                r.out_n = 4;
                write_reply(buf, size, &r, 0, 0, NULL, 0);
                return 0;
            }
            ipc_log("ipc", "UNSUPPORTED control cmd=%u", r.cmd);
            r.result = IPC_NOT_IMPL;
            write_reply(buf, size, &r, 0, 0, NULL, 0);
            return 0;
        }
    }
    dispatch_cmd(&r, target, domain, &group, handle, out_ids, &nids, tipc);
    write_reply(buf, size, &r, tipc, domain && !tipc, out_ids, nids);
    return 0;
}
