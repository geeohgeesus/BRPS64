#include "ps5host_internal.h"
#include "runtime.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int add_one(int value) { return value + 1; }

static void *resolve(const char *name, int weak, void *user) {
    (void)weak;
    (void)user;
    if (strcmp(name, "imported_add") == 0) {
        return (void *)add_one;
    }
    return NULL;
}

int main(int argc, char **argv) {
    int fd;
    void *base = NULL;
    int (*run)(void);
    int **reloc;
    if (argc != 2) {
        return 2;
    }
    float (*scale_float)(float, int) = guest_blob_resolve_import("ldexpf");
    if (!scale_float || scale_float(1.5f, 3) != 12.0f ||
        !guest_blob_resolve_import("ldexp") || guest_blob_resolve_import("not_a_game_import")) {
        fprintf(stderr, "guest math imports mismatch\n");
        return 6;
    }
    host_paths_init();
    host_log_prime();
    host_log_thread_start();
    if (nso_reloc_selftest() != 0) {
        fprintf(stderr, "nso reloc mismatch\n");
        return 5;
    }
    printf("RELOC ok\n");
    fd = open(argv[1], O_RDONLY);
    if (fd < 0 || blob_elf_map(fd, resolve, NULL, &base) != 0) {
        return 3;
    }
    close(fd);
    run = blob_symbol(base, "run");
    reloc = blob_symbol(base, "rel");
    if (!run || !reloc || !reloc[0] || reloc[0][0] != 1 || run() != 2) {
        fprintf(stderr, "blob load mismatch\n");
        return 4;
    }
    printf("BLOB ok\n");
    return 0;
}
