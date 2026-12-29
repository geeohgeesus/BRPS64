#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace barrel_setup {
struct File {
    std::string path;
    uint64_t offset, stored, size;
    bool compressed;
    std::array<uint8_t, 32> sha256;
    unsigned source = 0; // Index in Backup::inputs, independent of base/patch ordering within an NUP.
};

struct Source {
    std::string path, fingerprint;
};

struct Backup {
    std::array<Source, 2> inputs;
    std::string fingerprint;
    std::vector<File> files;
    uint64_t bytes = 0;
};

// Check only files beside the player. Match the title and update from the NUP tables.
bool discover(const std::string &directory, uint64_t title, uint32_t update, Backup &out, std::string &error);
bool inspect(const std::string &path, uint64_t title, uint32_t update, Backup &out, std::string &error);

// Returning false stops at a chunk boundary. Complete, verified files can be reused.
using Progress = std::function<bool(const std::string &file, uint64_t done, uint64_t total)>;
bool prepare(const Backup &backup, const std::string &root, const Progress &progress, std::string &error,
             bool use_archive_in_place = false);
int open_archive(const std::string &game, uint64_t title, uint32_t update, uint64_t &offset, uint64_t &size);
} // namespace barrel_setup
