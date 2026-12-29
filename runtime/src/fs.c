#define _GNU_SOURCE
#include "runtime.h"
#include "boot_progress.h"
#include "ps5host.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>
#include "mission_row_data.h"

#define MAX_FILES 65536
#define MAX_DIRS 8192
#define MAX_COMP 240
#define MAX_REL 512
#define FS_NONE 0xFFFFFFFFu

struct fs_dir {
    char name[MAX_COMP];
    int parent;
    int child;
    int child_tail;
    int sibling;
    int file;
    int file_tail;
    uint32_t meta_off;
};

struct fs_file {
    char rel[MAX_REL];
    int parent;
    int sibling;
    uint64_t size;
    uint64_t data_off;
    uint32_t meta_off;
};

static char g_root[512];
static int g_archive_fd = -1;
static uint64_t g_archive_base, g_archive_size;
#ifdef SAR_GAME_GPU
extern int barrel_open_archive(const char *game, uint64_t *offset, uint64_t *size);
#endif
static char g_cvar_override[768];
static uint64_t g_cvar_size;
static struct fs_dir *g_dirs;
static struct fs_file *g_files;
static uint32_t g_ndirs;
static uint32_t g_nfiles;
static uint8_t *g_image;
static uint64_t g_image_size;
static uint64_t g_file_data_off;
static uint64_t g_total;
static uint64_t g_hdr[10];

static uint32_t path_hash(uint32_t parent, const char *name, uint32_t len) {
    uint32_t hash = parent ^ 123456789u;
    uint32_t i;
    for (i = 0; i < len; i++) {
        hash = (hash >> 5) | (hash << 27);
        hash ^= (uint8_t)name[i];
    }
    return hash;
}

static uint32_t align4(uint32_t v) { return (v + 3u) & ~3u; }

static const char *file_name(const struct fs_file *f) {
    const char *s = strrchr(f->rel, '/');
    return s ? s + 1 : f->rel;
}

static int add_dir(int parent, const char *name) {
    int id;
    if (g_ndirs >= MAX_DIRS) {
        return -1;
    }
    id = (int)g_ndirs++;
    memset(&g_dirs[id], 0, sizeof g_dirs[id]);
    g_dirs[id].parent = parent;
    g_dirs[id].child = -1;
    g_dirs[id].child_tail = -1;
    g_dirs[id].sibling = -1;
    g_dirs[id].file = -1;
    g_dirs[id].file_tail = -1;
    snprintf(g_dirs[id].name, sizeof g_dirs[id].name, "%s", name ? name : "");
    if (parent >= 0) {
        struct fs_dir *p = &g_dirs[parent];
        if (p->child < 0) {
            p->child = id;
            p->child_tail = id;
        } else {
            g_dirs[p->child_tail].sibling = id;
            p->child_tail = id;
        }
    }
    return id;
}

static int add_file(int parent, const char *rel, uint64_t size) {
    int id;
    if (g_nfiles >= MAX_FILES || !rel || strlen(rel) >= MAX_REL) {
        return -1;
    }
    id = (int)g_nfiles++;
    memset(&g_files[id], 0, sizeof g_files[id]);
    snprintf(g_files[id].rel, sizeof g_files[id].rel, "%s", rel);
    g_files[id].parent = parent;
    g_files[id].sibling = -1;
    g_files[id].size = size;
    if (parent >= 0 && parent < (int)g_ndirs) {
        struct fs_dir *p = &g_dirs[parent];
        if (p->file < 0) {
            p->file = id;
            p->file_tail = id;
        } else {
            g_files[p->file_tail].sibling = id;
            p->file_tail = id;
        }
    }
    return id;
}

static void walk_rom(const char *dir, const char *rel_prefix, int parent) {
    DIR *d = opendir(dir);
    struct dirent *ent;
    if (!d) {
        return;
    }
    while ((ent = readdir(d)) != NULL) {
        char path[768];
        char rel[MAX_REL];
        struct stat st;
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        if (strlen(ent->d_name) >= MAX_COMP) {
            continue;
        }
        snprintf(path, sizeof path, "%s/%s", dir, ent->d_name);
        if (stat(path, &st) != 0) {
            continue;
        }
        if (rel_prefix[0]) {
            snprintf(rel, sizeof rel, "%s/%s", rel_prefix, ent->d_name);
        } else {
            snprintf(rel, sizeof rel, "%s", ent->d_name);
        }
        if (S_ISDIR(st.st_mode)) {
            int child = add_dir(parent, ent->d_name);
            if (child >= 0) {
                walk_rom(path, rel, child);
            }
        } else if (S_ISREG(st.st_mode)) {
            uint64_t size = (uint64_t)st.st_size;
            if (g_cvar_size && !strcmp(rel, "veclipse_build.cvar")) size = g_cvar_size;
            if (row_data && !strcmp(rel, "data.zip")) size = row_virtual_size;
            if (add_file(parent, rel, size) < 0) {
                host_log("fs", "file table full at %u", g_nfiles);
                break;
            }
        }
    }
    closedir(d);
}

static uint32_t buckets_for(uint32_t count) {
    uint32_t n = 4;
    while (n < count * 2u && n < 65536u) {
        n *= 2u;
    }
    return n;
}

static int build_image(void) {
    uint32_t dir_bytes = 0;
    uint32_t file_bytes = 0;
    uint32_t hash_dirs;
    uint32_t hash_files;
    uint32_t i;
    uint64_t data = 0;
    uint8_t *dirhash;
    uint8_t *filehash;
    uint8_t *dirs;
    uint8_t *files;
    for (i = 0; i < g_ndirs; i++) {
        g_dirs[i].meta_off = dir_bytes;
        dir_bytes += align4(0x18u + (uint32_t)strlen(g_dirs[i].name));
    }
    for (i = 0; i < g_nfiles; i++) {
        g_files[i].meta_off = file_bytes;
        file_bytes += align4(0x20u + (uint32_t)strlen(file_name(&g_files[i])));
        g_files[i].data_off = data;
        data += (g_files[i].size + 0xFu) & ~0xFull;
    }
    hash_dirs = buckets_for(g_ndirs ? g_ndirs : 1);
    hash_files = buckets_for(g_nfiles ? g_nfiles : 1);
    g_file_data_off = 0x50ull + (uint64_t)hash_dirs * 4ull + dir_bytes + (uint64_t)hash_files * 4ull + file_bytes;
    g_image_size = g_file_data_off;
    g_total = g_file_data_off + data;
    g_image = (uint8_t *)calloc(1, (size_t)g_image_size + 16u);
    if (!g_image) {
        return -1;
    }
    g_hdr[0] = 0x50;
    g_hdr[1] = 0x50;
    g_hdr[2] = (uint64_t)hash_dirs * 4ull;
    g_hdr[3] = g_hdr[1] + g_hdr[2];
    g_hdr[4] = dir_bytes;
    g_hdr[5] = g_hdr[3] + g_hdr[4];
    g_hdr[6] = (uint64_t)hash_files * 4ull;
    g_hdr[7] = g_hdr[5] + g_hdr[6];
    g_hdr[8] = file_bytes;
    g_hdr[9] = g_file_data_off;
    memcpy(g_image, g_hdr, sizeof g_hdr);
    dirhash = g_image + g_hdr[1];
    dirs = g_image + g_hdr[3];
    filehash = g_image + g_hdr[5];
    files = g_image + g_hdr[7];
    memset(dirhash, 0xFF, hash_dirs * 4u);
    memset(filehash, 0xFF, hash_files * 4u);
    for (i = 0; i < g_ndirs; i++) {
        struct fs_dir *d = &g_dirs[i];
        uint32_t nlen = (uint32_t)strlen(d->name);
        uint32_t parent_off = d->parent >= 0 ? g_dirs[d->parent].meta_off : 0;
        uint32_t sib = d->sibling >= 0 ? g_dirs[d->sibling].meta_off : FS_NONE;
        uint32_t child = d->child >= 0 ? g_dirs[d->child].meta_off : FS_NONE;
        uint32_t file = d->file >= 0 ? g_files[d->file].meta_off : FS_NONE;
        uint32_t hash = path_hash(parent_off, d->name, nlen);
        uint32_t bucket = hash & (hash_dirs - 1u);
        uint32_t *htable = (uint32_t *)dirhash;
        uint8_t *e = dirs + d->meta_off;
        uint32_t next = htable[bucket];
        memset(e, 0, align4(0x18u + nlen));
        memcpy(e + 0, &parent_off, 4);
        memcpy(e + 4, &sib, 4);
        memcpy(e + 8, &child, 4);
        memcpy(e + 12, &file, 4);
        memcpy(e + 16, &next, 4);
        memcpy(e + 20, &nlen, 4);
        if (nlen) {
            memcpy(e + 24, d->name, nlen);
        }
        htable[bucket] = d->meta_off;
    }
    for (i = 0; i < g_nfiles; i++) {
        struct fs_file *f = &g_files[i];
        const char *name = file_name(f);
        uint32_t nlen = (uint32_t)strlen(name);
        uint32_t parent_off = f->parent >= 0 ? g_dirs[f->parent].meta_off : 0;
        uint32_t sib = f->sibling >= 0 ? g_files[f->sibling].meta_off : FS_NONE;
        uint32_t hash = path_hash(parent_off, name, nlen);
        uint32_t bucket = hash & (hash_files - 1u);
        uint32_t *htable = (uint32_t *)filehash;
        uint8_t *e = files + f->meta_off;
        uint32_t next = htable[bucket];
        memset(e, 0, align4(0x20u + nlen));
        memcpy(e + 0, &parent_off, 4);
        memcpy(e + 4, &sib, 4);
        memcpy(e + 8, &f->data_off, 8);
        memcpy(e + 16, &f->size, 8);
        memcpy(e + 24, &next, 4);
        memcpy(e + 28, &nlen, 4);
        if (nlen) {
            memcpy(e + 32, name, nlen);
        }
        htable[bucket] = f->meta_off;
    }
    return 0;
}

int fs_set_root(const char *game_dir) {
    if (!game_dir) {
        return -1;
    }
    snprintf(g_root, sizeof g_root, "%s", game_dir);
    return 0;
}

int brps64_current_menu(const char *rows, uint64_t archive_size) {
    SarRowHeader header;
    FILE *fp = fopen(rows, "rb");
    if (fp) {
        int current = fread(&header, sizeof header, 1, fp) == 1 &&
                      memcmp(header.magic, "BRROWS1", sizeof header.magic) == 0 &&
                      // A zero size asks only whether the compiled game has the
                      // language control added in revision 2. Revision 3 changes
                      // text only, so refresh the overlay without a game relink.
                      (archive_size ? header.original_size == archive_size && header.reserved == 3
                                    : header.reserved == 2 || header.reserved == 3);
        fclose(fp);
        return current;
    }
    return 0;
}

#ifdef SAR_GAME_GPU
extern int brps64_rebuild_menu(const char *game, const char *cache);
extern int barrel_setup_keep_old_controls(void);

static int prepare_native_menu(const char *rows) {
    if (brps64_current_menu(rows, g_archive_size)) return 1;
    char cache[768];
    int length = snprintf(cache, sizeof cache, "%s/shader-cache", host_build_root());
    if (length < 0 || (size_t)length >= sizeof cache) return 0;
    host_log("fs", "Updating native menu assets from the selected game backup");
    return brps64_rebuild_menu(g_root, cache) == 0;
}
#endif

int fs_index(void) {
    char rom[576];
    free(g_dirs);
    free(g_files);
    free(g_image);
    g_dirs = (struct fs_dir *)calloc(MAX_DIRS, sizeof(struct fs_dir));
    g_files = (struct fs_file *)calloc(MAX_FILES, sizeof(struct fs_file));
    g_ndirs = 0;
    g_nfiles = 0;
    g_image = NULL;
    g_image_size = 0;
    g_total = 0;
    if (!g_dirs || !g_files) {
        return -1;
    }
    if (add_dir(-1, "") < 0) {
        return -1;
    }
    char rows[640], archive[640];
    snprintf(rows, sizeof rows, "%s/romfs_override/mission-rows.bin", g_root);
    snprintf(archive, sizeof archive, "%s/romfs/data.zip", g_root);
    if (g_archive_fd >= 0) close(g_archive_fd);
    g_archive_fd = -1;
    g_archive_base = g_archive_size = 0;
    int archive_fd = open(archive, O_RDONLY);
    if (archive_fd >= 0) {
        off_t end = lseek(archive_fd, 0, SEEK_END);
        if (end >= 0) g_archive_size = (uint64_t)end;
    }
#ifdef SAR_GAME_GPU
    else {
        g_archive_fd = barrel_open_archive(g_root, &g_archive_base, &g_archive_size);
        if (g_archive_fd == -2) {
            host_log("fs", "Cannot open the verified game backup at its saved location");
            return -1;
        }
        archive_fd = g_archive_fd;
    }
#endif
    int use_rows = 1;
#ifdef SAR_GAME_GPU
    if (archive_fd >= 0 && !barrel_setup_keep_old_controls() &&
        (g_archive_fd >= 0 || strcmp(host_build_root(), host_data_root()) != 0))
        use_rows = prepare_native_menu(rows);
#endif
    int rows_loaded = row_mount(use_rows ? rows : NULL, archive_fd, g_archive_base, g_archive_size);
    if (!use_rows) host_log("fs", "Native menu update failed; using the original game assets");
    if (archive_fd >= 0 && g_archive_fd < 0) close(archive_fd);
    if (rows_loaded) host_log("fs", rows_loaded > 0 ? "Native menu rows loaded" : "Native row file differs from this archive");
    struct stat cvar;
    snprintf(g_cvar_override, sizeof g_cvar_override, "%s/romfs_override/veclipse_build.cvar", g_root);
    g_cvar_size = 0;
    if (stat(g_cvar_override, &cvar) == 0 && S_ISREG(cvar.st_mode) && cvar.st_size > 0) {
        g_cvar_size = (uint64_t)cvar.st_size;
        host_log("fs", "Using packaged render settings (%llu bytes)", (unsigned long long)g_cvar_size);
    }
    snprintf(rom, sizeof rom, "%s/romfs", g_root);
    walk_rom(rom, "", 0);
    if (g_archive_fd >= 0 && add_file(0, "data.zip", row_data ? row_virtual_size : g_archive_size) < 0)
        return -1;
    if (build_image() != 0) {
        return -1;
    }
    host_log("fs", "indexed %u romfs files in %u directories, image header %llu bytes under %s", g_nfiles,
             g_ndirs, (unsigned long long)g_image_size, g_root);
    return 0;
}

uint32_t fs_file_count(void) { return g_nfiles; }
uint64_t fs_romfs_size(void) { return g_total; }

static int open_rel(const char *rel) {
    char path[768];
    if (g_cvar_size && !strcmp(rel, "romfs/veclipse_build.cvar")) return open(g_cvar_override, O_RDONLY);
    snprintf(path, sizeof path, "%s/%s", g_root, rel);
    return open(path, O_RDONLY);
}

int fs_read_path(const char *rel, void *dst, uint64_t off, uint32_t n) {
    int fd;
    ssize_t got;
    if (!rel || !dst) {
        return -1;
    }
    if (g_archive_fd >= 0 && !strcmp(rel, "romfs/data.zip")) {
        if (row_data) return row_read(g_archive_fd, g_archive_base, dst, off, n);
        if (off >= g_archive_size) return 0;
        if (n > g_archive_size - off) n = (uint32_t)(g_archive_size - off);
        got = pread(g_archive_fd, dst, n, (off_t)(g_archive_base + off));
        return got < 0 ? -1 : (int)got;
    }
    fd = open_rel(rel);
    if (fd < 0) {
        return -1;
    }
    if (row_data && !strcmp(rel, "romfs/data.zip")) got = row_read(fd, 0, dst, off, n);
    else got = pread(fd, dst, n, (off_t)off);
    close(fd);
    return got < 0 ? -1 : (int)got;
}

static uint32_t img32(uint64_t off) {
    uint32_t v = 0;
    if (g_image && off + 4 <= g_image_size) {
        memcpy(&v, g_image + off, 4);
    }
    return v;
}

static int find_hashed(int is_file, uint32_t parent, const char *name, uint32_t nlen, uint32_t *found) {
    uint64_t hash_off = is_file ? g_hdr[5] : g_hdr[1];
    uint64_t hash_size = is_file ? g_hdr[6] : g_hdr[2];
    uint64_t meta_off = is_file ? g_hdr[7] : g_hdr[3];
    uint64_t meta_size = is_file ? g_hdr[8] : g_hdr[4];
    uint32_t nb;
    uint32_t off;
    uint32_t guard = 0;
    uint32_t name_at = is_file ? 0x20u : 0x18u;
    uint32_t len_at = is_file ? 0x1Cu : 0x14u;
    uint32_t hash_at = is_file ? 0x18u : 0x10u;
    if (!g_image || hash_size < 4) {
        return -1;
    }
    nb = (uint32_t)(hash_size / 4u);
    off = img32(hash_off + (uint64_t)(path_hash(parent, name, nlen) & (nb - 1u)) * 4u);
    while (off != FS_NONE && guard++ < 100000u) {
        uint32_t elen;
        uint32_t step;
        if ((uint64_t)off + name_at > meta_size) {
            return -1;
        }
        elen = img32(meta_off + off + len_at);
        step = align4(name_at + elen);
        if ((uint64_t)off + step > meta_size) {
            return -1;
        }
        if (img32(meta_off + off) == parent && elen == nlen &&
            (nlen == 0 || memcmp(g_image + meta_off + off + name_at, name, nlen) == 0)) {
            *found = off;
            return 0;
        }
        off = img32(meta_off + off + hash_at);
    }
    return -1;
}

int fs_romfs_find(const char *path, int *is_dir, uint64_t *data_off, uint64_t *size) {
    uint32_t dir = 0;
    const char *p = path ? path : "";
    if (!g_image || g_ndirs == 0) {
        return -1;
    }
    while (*p == '/') {
        p++;
    }
    if (!*p) {
        if (is_dir) {
            *is_dir = 1;
        }
        if (data_off) {
            *data_off = 0;
        }
        if (size) {
            *size = 0;
        }
        return 0;
    }
    while (*p) {
        char comp[MAX_COMP];
        uint32_t n = 0;
        int last;
        uint32_t child = 0;
        uint32_t file = 0;
        while (*p && *p != '/' && n + 1 < sizeof comp) {
            comp[n++] = *p++;
        }
        comp[n] = 0;
        if (*p == '/') {
            p++;
        }
        last = (*p == 0);
        if (!last) {
            if (find_hashed(0, dir, comp, n, &child) != 0) {
                return -1;
            }
            dir = child;
            continue;
        }
        if (find_hashed(1, dir, comp, n, &file) == 0) {
            uint64_t rel = 0;
            uint64_t sz = 0;
            memcpy(&rel, g_image + g_hdr[7] + file + 8, 8);
            memcpy(&sz, g_image + g_hdr[7] + file + 16, 8);
            if (is_dir) {
                *is_dir = 0;
            }
            if (data_off) {
                *data_off = g_file_data_off + rel;
            }
            if (size) {
                *size = sz;
            }
            return 0;
        }
        if (find_hashed(0, dir, comp, n, &child) == 0) {
            if (is_dir) {
                *is_dir = 1;
            }
            if (data_off) {
                *data_off = 0;
            }
            if (size) {
                *size = 0;
            }
            return 0;
        }
        return -1;
    }
    return -1;
}

int fs_romfs_read(uint64_t off, void *dst, uint32_t n) {
    uint32_t i;
    if (!dst || !g_image) {
        return -1;
    }
    if (n == 0) {
        return 0;
    }
    if (off >= g_total) {
        return -1;
    }
    if ((uint64_t)n > g_total - off) {
        n = (uint32_t)(g_total - off);
    }
    if (off < g_file_data_off) {
        uint32_t chunk = n;
        uint64_t avail = g_file_data_off - off;
        if ((uint64_t)chunk > avail) {
            chunk = (uint32_t)avail;
        }
        if (off + chunk <= g_image_size) {
            memcpy(dst, g_image + off, chunk);
        } else if (off < g_image_size) {
            uint32_t have = (uint32_t)(g_image_size - off);
            memcpy(dst, g_image + off, have);
            memset((uint8_t *)dst + have, 0, chunk - have);
        } else {
            memset(dst, 0, chunk);
        }
        return (int)chunk;
    }
    {
        uint64_t rel = off - g_file_data_off;
        uint64_t gap = g_total - g_file_data_off;
        for (i = 0; i < g_nfiles; i++) {
            uint64_t start = g_files[i].data_off;
            uint64_t end = start + g_files[i].size;
            if (rel >= start && rel < end) {
                uint64_t local = rel - start;
                uint32_t chunk = n;
                int got;
                char disk[MAX_REL + 8];
                if ((uint64_t)chunk > end - rel) {
                    chunk = (uint32_t)(end - rel);
                }
                snprintf(disk, sizeof disk, "romfs/%s", g_files[i].rel);
                got = fs_read_path(disk, dst, local, chunk);
                if (got <= 0) {
                    return -1;
                }
                sar_boot_asset_read((uint32_t)got);
                return got;
            }
            if (start > rel && start < gap) {
                gap = start;
            }
        }
        {
            uint32_t chunk = n;
            if ((uint64_t)chunk > gap - rel) {
                chunk = (uint32_t)(gap - rel);
            }
            if (chunk == 0) {
                return -1;
            }
            memset(dst, 0, chunk);
            return (int)chunk;
        }
    }
}
