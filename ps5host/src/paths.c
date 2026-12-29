#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "ps5host_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_root[512];
static char g_ini[576];
static char g_build_root[512];

static int mkdir_one(const char *path) {
    if (mkdir(path, 0777) == 0 || errno == EEXIST) {
        return 0;
    }
    return -1;
}

static int mkdir_p(const char *path) {
    char buf[512];
    size_t n;
    size_t i;
    if (!path || path[0] != '/') {
        return -1;
    }
    n = strlen(path);
    if (n == 0 || n >= sizeof buf) {
        return -1;
    }
    memcpy(buf, path, n + 1);
    for (i = 1; i < n; i++) {
        if (buf[i] != '/') {
            continue;
        }
        buf[i] = '\0';
        if (mkdir_one(buf) != 0) {
            return -1;
        }
        buf[i] = '/';
    }
    return mkdir_one(buf);
}

static int path_ok(const char *p) {
    if (!p || p[0] != '/') {
        return 0;
    }
    if (strstr(p, "..")) {
        return 0;
    }
    if (strncmp(p, "/data", 5) != 0 && strncmp(p, "/mnt/", 5) != 0 &&
        strncmp(p, "/tmp", 4) != 0) {
        return 0;
    }
    return strlen(p) < sizeof g_root;
}

static void read_marker(char *dst, size_t cap) {
    char path[64];
    char buf[512];
    int fd;
    ssize_t n;
    dst[0] = '\0';
    snprintf(path, sizeof path, "/app0/%s", SAR_MARKER);
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return;
    }
    n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) {
        return;
    }
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) {
        buf[--n] = '\0';
    }
    if (path_ok(buf) && strlen(buf) < cap) {
        memcpy(dst, buf, strlen(buf) + 1);
    }
}

/* Data moves as a unit before any files are opened. Old players leave
 * sar_data_root.txt in app0, so accept either spelling on every boot.
 * Keep the selected storage device and leave custom folder names alone. */
static int data_has(const char *root, const char *item) {
    char path[576];
    struct stat st;
    int n = snprintf(path, sizeof path, "%s/%s", root, item);
    return n > 0 && (size_t)n < sizeof path && stat(path, &st) == 0;
}

static void select_data_folder(void) {
    static const char old_name[] = "sar-ps5", new_name[] = "BRPS64";
    char legacy[sizeof g_root], next[sizeof g_root];
    size_t n = strlen(g_root);
    while (n > 1 && g_root[n - 1] == '/') g_root[--n] = 0;
    const char *leaf = strrchr(g_root, '/');
    if (!leaf || (strcmp(leaf + 1, old_name) && strcmp(leaf + 1, new_name))) return;
    size_t prefix = (size_t)(leaf + 1 - g_root);
    if (prefix + sizeof old_name > sizeof legacy) return;
    memcpy(legacy, g_root, prefix);
    memcpy(legacy + prefix, old_name, sizeof old_name);
    memcpy(next, g_root, prefix);
    memcpy(next + prefix, new_name, sizeof new_name);

    // Only migrate a BRPS64 data directory. Never follow a legacy symlink.
    int fd = open(legacy, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd >= 0) {
        close(fd);
        int old_save = data_has(legacy, "save/save_game_data.save");
        int old_build = data_has(legacy, "current-build") || data_has(legacy, "guest.elf");
        if (old_save || old_build || data_has(legacy, "sar.ini") ||
            data_has(legacy, "language.ini") || data_has(legacy, "build-input")) {
            // On the same volume rename is atomic, including an empty
            // destination. It cannot replace a populated directory.
            if (rename(legacy, next) != 0) {
                int new_save = data_has(next, "save/save_game_data.save");
                int new_build = data_has(next, "current-build") || data_has(next, "guest.elf");
                // Leave both trees intact. Prefer a saved campaign, then a
                // usable build. On rename failure, never start from scratch.
                if (!new_save && (old_save || !new_build)) {
                    memcpy(g_root, legacy, prefix + sizeof old_name);
                    return;
                }
            }
        }
    }
    memcpy(g_root, next, prefix + sizeof new_name);
}

static void ensure_tree(const char *root) {
    char sub[576];
    static const char *parts[] = {
        "", "/logs", "/save", "/mods", "/shader-cache", "/mesa-cache",
        "/game", "/game/exefs", "/game/romfs", NULL
    };
    int i;
    for (i = 0; parts[i]; i++) {
        snprintf(sub, sizeof sub, "%s%s", root, parts[i]);
        mkdir_p(sub);
    }
}

int host_ini_write_default(const char *path, int debug, int port) {
    FILE *fp;
    struct stat st;
    if (stat(path, &st) == 0) {
        return 0;
    }
    fp = fopen(path, "w");
    if (!fp) {
        return -1;
    }
    fprintf(fp,
            "# Barrel Roll. Created on first boot. Edit on the console or redeploy.\n"
            "# debug=0 closes the TCP debug port. debug_port is the listen port.\n"
            "# allow_crash_test=1 lets a debug client request CRASHTEST CONFIRM.\n"
            "debug=%d\n"
            "debug_port=%d\n"
            "allow_crash_test=0\n"
            "log_heartbeat=1\n",
            debug, port);
    fclose(fp);
    return 0;
}

const char *host_refresh_build_root(void) {
    char selection[600], id[66], candidate[512], path[576];
    snprintf(g_build_root,sizeof g_build_root,"%s",g_root);
    int size=snprintf(selection,sizeof selection,"%s/current-build",g_root);
    if (size<0 || (size_t)size>=sizeof selection) return g_build_root;
    int fd=open(selection,O_RDONLY|O_NOFOLLOW);
    if (fd<0) return g_build_root;
    ssize_t n=read(fd,id,sizeof id);
    close(fd);
    if (n!=65 || id[64]!='\n') return g_build_root;
    id[64]='\0';
    if (strspn(id,"0123456789abcdef")!=64) return g_build_root;
    size=snprintf(candidate,sizeof candidate,"%s/build-input/%s",g_root,id);
    if (size<0 || (size_t)size>=sizeof candidate) return g_build_root;
    snprintf(path,sizeof path,"%s/guest.elf",candidate);
    fd=open(path,O_RDONLY|O_NOFOLLOW);
    if (fd<0) return g_build_root;
    unsigned char header[20];
    n=read(fd,header,sizeof header);
    close(fd);
    if (n!=sizeof header || memcmp(header,"\177ELF",4) || header[4]!=2 || header[5]!=1
        || header[16]!=3 || header[17] || header[18]!=62 || header[19]) return g_build_root;
    memcpy(g_build_root,candidate,(size_t)size+1);
    return g_build_root;
}

const char *host_build_root(void) {
    return g_build_root[0] ? g_build_root : g_root;
}

void host_paths_init(void) {
    const char *env = NULL;
#ifdef HOST_BUILD
    env = getenv("SAR_PS5_DATA");
#endif
    g_root[0] = '\0';
    if (env && path_ok(env)) {
        snprintf(g_root, sizeof g_root, "%s", env);
    } else {
        read_marker(g_root, sizeof g_root);
    }
    if (g_root[0] == '\0') {
        snprintf(g_root, sizeof g_root, "%s", SAR_DATA_DEFAULT);
    }
    select_data_folder();
    ensure_tree(g_root);
    host_refresh_build_root();
    snprintf(g_ini, sizeof g_ini, "%s/%s", g_root, SAR_INI_NAME);
#ifdef HOST_BUILD
    {
        const char *dbg = getenv("SAR_PS5_DEBUG");
        const char *port = getenv("SAR_PS5_DEBUG_PORT");
        int d = dbg ? atoi(dbg) : 1;
        int p = port ? atoi(port) : 0;
        host_ini_write_default(g_ini, d, p);
    }
#else
    host_ini_write_default(g_ini, 1, 9074);
#endif
    host_ini_load(g_ini);
}

const char *host_data_root(void) {
    return g_root;
}

const char *host_ini_path(void) {
    return g_ini;
}
