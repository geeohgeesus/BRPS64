#include "backup.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc != 6)
        return 2;
    std::string mode = argv[1];
    const bool scan = mode.compare(0, 5, "scan-") == 0;
    if (scan) mode.erase(0, 5);
    barrel_setup::Backup backup;
    std::string error;
    const auto title = std::strtoull(argv[4], nullptr, 10);
    const auto update = std::strtoul(argv[5], nullptr, 10);
    bool ok = scan ? barrel_setup::discover(argv[3], title, update, backup, error)
                   : barrel_setup::inspect(argv[2], title, update, backup, error);
    if (ok && mode == "archive") {
        uint64_t offset = 0, size = 0;
        std::string game = std::string(argv[3]) + "/build-input/" + backup.fingerprint + "/game";
        int fd = barrel_setup::open_archive(game, title, update, offset, size);
        if (fd < 0) return 1;
        std::printf("%llu %llu\n", (unsigned long long)offset, (unsigned long long)size);
        close(fd);
        return 0;
    }
    uint64_t first_raw_byte = UINT64_MAX;
    if (ok && mode != "inspect")
        ok = barrel_setup::prepare(
            backup, argv[3],
            [&](const std::string &file, uint64_t done, uint64_t) {
                if (file != "romfs/data.zip") return true;
                if (mode == "cancel") return false;
                if (mode != "cancel-partial") return true;
                if (first_raw_byte == UINT64_MAX) first_raw_byte = done;
                return done - first_raw_byte < 512 * 1024;
            },
            error, mode == "in-place");
    if (!ok)
        std::puts(error.c_str());
    return ok ? 0 : 1;
}
