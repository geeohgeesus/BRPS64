#include "ps5host_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define MAX_CLIENTS 2
#define CMD_MAX 256
#define READ_MAX 4096

static atomic_int g_port;
static int g_listen = -1;
static pthread_t g_thread;
static atomic_int g_started;

struct client {
    int fd;
    int tail;
    char buf[CMD_MAX];
    size_t n;
};

static int set_nb(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -1;
    }
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int send_nb(int fd, const char *s) {
    size_t n = strlen(s);
    size_t off = 0;
    int spins = 0;
    while (off < n && spins < 8) {
        ssize_t w = send(fd, s + off, n - off, MSG_NOSIGNAL);
        if (w > 0) {
            off += (size_t)w;
            continue;
        }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p;
            p.fd = fd;
            p.events = POLLOUT;
            p.revents = 0;
            if (poll(&p, 1, 50) <= 0) {
                spins++;
            }
            continue;
        }
        return -1;
    }
    return off == n ? 0 : -1;
}

static int send_line(int fd, const char *s) {
    char line[512];
    snprintf(line, sizeof line, "%s\n", s);
    return send_nb(fd, line);
}

static void cmd_state(int fd) {
    char line[160];
    int i;
    int fps = host_fps_milli();
    snprintf(line, sizeof line, "pc=0x%llx", (unsigned long long)host_guest_pc());
    send_line(fd, line);
    snprintf(line, sizeof line, "fps=%d.%03d", fps / 1000, fps % 1000);
    send_line(fd, line);
    snprintf(line, sizeof line, "frame=%llu", (unsigned long long)host_frame_count());
    send_line(fd, line);
    snprintf(line, sizeof line, "threads=%d", host_thread_count());
    send_line(fd, line);
    for (i = 0; i < 16; i++) {
        uint64_t pc = 0;
        char name[32];
        if (!host_thread_at(i, &pc, name, sizeof name)) {
            continue;
        }
        snprintf(line, sizeof line, "thread slot=%d name=%s pc=0x%llx", i, name,
                 (unsigned long long)pc);
        send_line(fd, line);
    }
    send_line(fd, ".");
}

static void cmd_regions(int fd) {
    int n = host_region_count();
    int i;
    char line[160];
    for (i = 0; i < n; i++) {
        uint64_t base = 0;
        uint64_t size = 0;
        char name[32];
        if (!host_region_at(i, &base, &size, name, sizeof name)) {
            continue;
        }
        snprintf(line, sizeof line, "region name=%s base=0x%llx size=%llu", name,
                 (unsigned long long)base, (unsigned long long)size);
        send_line(fd, line);
    }
    send_line(fd, ".");
}

static void cmd_log_dump(int fd) {
    uint32_t end = host_log_seq();
    uint32_t begin = end > 64 ? end - 64 : 0;
    uint32_t i;
    send_line(fd, "OK log");
    for (i = begin; i < end; i++) {
        char text[240];
        char line[280];
        if (!host_log_read(i, text, sizeof text)) {
            continue;
        }
        snprintf(line, sizeof line, "LOG %s", text);
        if (send_line(fd, line) != 0) {
            return;
        }
    }
    send_line(fd, ".");
}

static int parse_u64(const char *s, uint64_t *out) {
    char *end = NULL;
    unsigned long long v;
    if (!s || !*s) {
        return -1;
    }
    v = strtoull(s, &end, 0);
    if (end == s || (end && *end)) {
        return -1;
    }
    *out = (uint64_t)v;
    return 0;
}

static void cmd_read(int fd, const char *args) {
    char a1[64];
    char a2[64];
    uint64_t addr = 0;
    uint64_t len64 = 0;
    uint32_t len;
    unsigned char buf[READ_MAX];
    char hex[READ_MAX * 2 + 1];
    uint32_t i;
    if (sscanf(args, "%63s %63s", a1, a2) != 2 || parse_u64(a1, &addr) != 0 ||
        parse_u64(a2, &len64) != 0) {
        send_line(fd, "ERR usage READ <addr> <len>");
        send_line(fd, ".");
        return;
    }
    if (len64 == 0 || len64 > READ_MAX) {
        send_line(fd, "ERR len must be 1..4096");
        send_line(fd, ".");
        return;
    }
    len = (uint32_t)len64;
    if (host_copy_memory(addr, buf, len) != 0) {
        send_line(fd, "ERR not registered or not readable");
        send_line(fd, ".");
        return;
    }
    for (i = 0; i < len; i++) {
        static const char *digits = "0123456789abcdef";
        hex[i * 2] = digits[buf[i] >> 4];
        hex[i * 2 + 1] = digits[buf[i] & 0xf];
    }
    hex[len * 2] = '\0';
    {
        char head[64];
        snprintf(head, sizeof head, "OK %u", len);
        send_line(fd, head);
    }
    send_nb(fd, hex);
    send_nb(fd, "\n.\n");
}

static void handle_line(struct client *c, char *line) {
    char *cmd;
    char *args;
    while (*line == ' ' || *line == '\t') {
        line++;
    }
    cmd = line;
    args = strpbrk(line, " \t");
    if (args) {
        *args++ = '\0';
        while (*args == ' ' || *args == '\t') {
            args++;
        }
    } else {
        args = (char *)"";
    }
    for (char *p = cmd; *p; p++) {
        if (*p >= 'a' && *p <= 'z') {
            *p = (char)(*p - 'a' + 'A');
        }
    }
    if (strcmp(cmd, "PING") == 0) {
        send_line(c->fd, "PONG");
        send_line(c->fd, ".");
    } else if (strcmp(cmd, "STATE") == 0) {
        send_line(c->fd, "OK state");
        cmd_state(c->fd);
    } else if (strcmp(cmd, "REGIONS") == 0) {
        send_line(c->fd, "OK regions");
        cmd_regions(c->fd);
    } else if (strcmp(cmd, "LOG") == 0) {
        cmd_log_dump(c->fd);
    } else if (strcmp(cmd, "TAIL") == 0) {
        c->tail = 1;
        send_line(c->fd, "OK tail");
    } else if (strcmp(cmd, "READ") == 0) {
        cmd_read(c->fd, args);
    } else if (strcmp(cmd, "QUIT") == 0) {
        send_line(c->fd, "BYE");
        send_line(c->fd, ".");
        close(c->fd);
        c->fd = -1;
    } else if (strcmp(cmd, "CRASHTEST") == 0) {
        if (strcmp(args, "CONFIRM") != 0 || host_ini_int("allow_crash_test", 0) != 1) {
            send_line(c->fd, "ERR crash test disabled");
            send_line(c->fd, ".");
            return;
        }
        send_line(c->fd, "OK crashing");
        send_line(c->fd, ".");
        host_log_sync("debug", "CRASHTEST requested");
        raise(SIGSEGV);
    } else if (strcmp(cmd, "HELP") == 0) {
        send_line(c->fd, "OK commands PING STATE REGIONS LOG TAIL READ QUIT");
        send_line(c->fd, ".");
    } else if (cmd[0] == '\0') {
        send_line(c->fd, ".");
    } else {
        send_line(c->fd, "ERR unknown");
        send_line(c->fd, ".");
    }
}

static void flush_tail(struct client *c, uint32_t *cursor) {
    uint32_t end;
    uint32_t i;
    if (!c->tail || c->fd < 0) {
        return;
    }
    end = host_log_seq();
    if (*cursor > end) {
        *cursor = end;
    }
    for (i = *cursor; i < end; i++) {
        char text[240];
        char line[280];
        if (!host_log_read(i, text, sizeof text)) {
            continue;
        }
        snprintf(line, sizeof line, "LOG %s", text);
        if (send_line(c->fd, line) != 0) {
            close(c->fd);
            c->fd = -1;
            return;
        }
    }
    *cursor = end;
}

static void *debug_main(void *arg) {
    struct client clients[MAX_CLIENTS];
    uint32_t cursors[MAX_CLIENTS];
    int i;
    (void)arg;
    host_thread_set(1, 0, "debug");
    for (i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;
        clients[i].tail = 0;
        clients[i].n = 0;
        cursors[i] = host_log_seq();
    }
    for (;;) {
        struct pollfd pfds[1 + MAX_CLIENTS];
        int nf = 0;
        int map[1 + MAX_CLIENTS];
        int ready;
        pfds[nf].fd = g_listen;
        pfds[nf].events = POLLIN;
        pfds[nf].revents = 0;
        map[nf] = -1;
        nf++;
        for (i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd < 0) {
                continue;
            }
            flush_tail(&clients[i], &cursors[i]);
            if (clients[i].fd < 0) {
                continue;
            }
            pfds[nf].fd = clients[i].fd;
            pfds[nf].events = POLLIN;
            pfds[nf].revents = 0;
            map[nf] = i;
            nf++;
        }
        ready = poll(pfds, (nfds_t)nf, 100);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pfds[0].revents & POLLIN) {
            struct sockaddr_in addr;
            socklen_t alen = sizeof addr;
            int fd = accept(g_listen, (struct sockaddr *)&addr, &alen);
            int slot = -1;
            if (fd >= 0) {
                set_nb(fd);
                for (i = 0; i < MAX_CLIENTS; i++) {
                    if (clients[i].fd < 0) {
                        slot = i;
                        break;
                    }
                }
                if (slot < 0) {
                    send_line(fd, "ERR busy");
                    close(fd);
                } else {
                    clients[slot].fd = fd;
                    clients[slot].tail = 0;
                    clients[slot].n = 0;
                    cursors[slot] = host_log_seq();
                    send_line(fd, "HELLO sar-ps5 1");
                }
            }
        }
        for (i = 1; i < nf; i++) {
            int slot;
            char tmp[128];
            ssize_t n;
            if (!(pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) {
                continue;
            }
            slot = map[i];
            if (slot < 0 || clients[slot].fd < 0) {
                continue;
            }
            n = recv(clients[slot].fd, tmp, sizeof tmp, 0);
            if (n <= 0) {
                close(clients[slot].fd);
                clients[slot].fd = -1;
                continue;
            }
            {
                ssize_t k;
                for (k = 0; k < n; k++) {
                    char ch = tmp[k];
                    if (ch == '\r') {
                        continue;
                    }
                    if (ch == '\n') {
                        clients[slot].buf[clients[slot].n] = '\0';
                        handle_line(&clients[slot], clients[slot].buf);
                        clients[slot].n = 0;
                        if (clients[slot].fd < 0) {
                            break;
                        }
                        continue;
                    }
                    if (clients[slot].n + 1 >= sizeof clients[slot].buf) {
                        send_line(clients[slot].fd, "ERR line too long");
                        close(clients[slot].fd);
                        clients[slot].fd = -1;
                        break;
                    }
                    clients[slot].buf[clients[slot].n++] = ch;
                }
            }
        }
    }
    return NULL;
}

int host_debug_start(int port) {
    struct sockaddr_in addr;
    int fd;
    int on = 1;
    if (atomic_exchange_explicit(&g_started, 1, memory_order_acq_rel)) {
        return host_debug_port();
    }
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        atomic_store(&g_started, 0);
        return -1;
    }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)(port < 0 ? 0 : port));
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        close(fd);
        atomic_store(&g_started, 0);
        return -1;
    }
    if (listen(fd, 2) != 0) {
        close(fd);
        atomic_store(&g_started, 0);
        return -1;
    }
    set_nb(fd);
    {
        socklen_t alen = sizeof addr;
        if (getsockname(fd, (struct sockaddr *)&addr, &alen) == 0) {
            port = ntohs(addr.sin_port);
        }
    }
    g_listen = fd;
    atomic_store(&g_port, port);
    if (pthread_create(&g_thread, NULL, debug_main, NULL) != 0) {
        close(fd);
        g_listen = -1;
        atomic_store(&g_started, 0);
        return -1;
    }
    return port;
}

int host_debug_port(void) {
    return atomic_load(&g_port);
}
