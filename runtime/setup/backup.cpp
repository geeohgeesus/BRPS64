#include "backup.hpp"
extern "C" {
#include "sha256.h"
}

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <fcntl.h>
#include <map>
#include <memory>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

namespace barrel_setup {
namespace {
using Bytes = std::vector<uint8_t>;
using Stream = std::unique_ptr<FILE, decltype(&std::fclose)>;

uint32_t u32(const uint8_t *p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
uint64_t u64(const uint8_t *p) { return u32(p) | uint64_t(u32(p + 4)) << 32; }
bool within(uint64_t offset, uint64_t size, uint64_t end) { return offset <= end && size <= end - offset; }
bool fail(std::string &error, const char *reason) {
    error = reason;
    return false;
}

struct Index {
    const Bytes &toc;
    size_t dirs, files, children, strings, strings_end;
    uint64_t blob, length;
    std::map<std::string, File> merged;
    std::string &error;

    bool collect(uint32_t id, const std::string &parent, std::set<uint32_t> &visited, std::set<std::string> &names,
                 unsigned depth) {
        if (depth > 64 || id >= (files - dirs) / 24 || !visited.insert(id).second)
            return fail(error, "Invalid backup directory tree");
        const uint8_t *directory = toc.data() + dirs + size_t(id) * 24;
        uint32_t first = u32(directory + 8), count = u32(directory + 12);
        if (!within(first, count, (strings - children) / 4))
            return fail(error, "Invalid backup directory range");
        const size_t ndirs = (files - dirs) / 24, nfiles = (children - files) / 80;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t child = u32(toc.data() + children + (size_t(first) + i) * 4);
            if (child >= ndirs + nfiles)
                return fail(error, "Invalid backup file index");
            bool isdir = child < ndirs;
            size_t at = isdir ? dirs + size_t(child) * 24 : files + (child - ndirs) * 80;
            const uint8_t *row = toc.data() + at;
            uint32_t off = u32(row), len = u32(row + 4);
            if (!len || len > 255 || !within(off, len, strings_end - strings))
                return fail(error, "Invalid backup filename");
            std::string name(reinterpret_cast<const char *>(toc.data() + strings + off), len);
            if (name == "." || name == ".." || name.find_first_of("/\\") != std::string::npos ||
                std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; }))
                return fail(error, "Invalid backup path component");
            std::string path = parent + "/" + name;
            if (path.size() > 768 || !names.insert(path).second)
                return fail(error, "Duplicate or oversized backup path");
            if (isdir) {
                if (!collect(child, path, visited, names, depth + 1))
                    return false;
                continue;
            }
            File file{};
            file.path = path;
            file.size = u64(row + 8);
            file.offset = u64(row + 16);
            file.stored = u64(row + 24);
            uint64_t codec = u64(row + 64);
            if (codec > 1 || (codec == 0 && file.size != file.stored) || (file.stored && file.offset < blob) ||
                !within(file.offset, file.stored, length))
                return fail(error, "Invalid backup file extent or compression");
            file.compressed = codec == 1;
            std::copy_n(row + 32, file.sha256.size(), file.sha256.begin());
            merged[path] = std::move(file);
        }
        return true;
    }
};
} // namespace

bool inspect(const std::string &path, uint64_t title, uint32_t update, Backup &out, std::string &error) {
    error.clear();
    int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return fail(error, "Cannot open this backup");
    Stream in(fdopen(fd, "rb"), std::fclose);
    if (!in) { close(fd); return fail(error, "Cannot open backup stream"); }
    off_t actual = lseek(fd, 0, SEEK_END);
    if (actual < 128 || lseek(fd, 0, SEEK_SET) != 0) return fail(error, "Cannot read this backup");
    uint8_t header[128];
    if (std::fread(header, 1, sizeof header, in.get()) != sizeof header || std::memcmp(header, "NUP\x01", 4))
        return fail(error, "Choose a decrypted NUP backup");
    const uint64_t off = u64(header + 8), size = u64(header + 16);
    const uint64_t blob = u64(header + 56), length = u64(header + 64);
    const uint32_t packages = u32(header + 72);
    if (header[4] != 128 || header[5] || header[6] != 1 || header[7] || off < 128 ||
        length != uint64_t(actual) || blob > length || !within(off, size, blob) || size < 48 ||
        size > 64 * 1024 * 1024 || !packages || u32(header + 76))
        return fail(error, "Invalid NUP header or length");
    Bytes toc(size);
    std::array<uint8_t, 32> digest{};
    if (fseeko(in.get(), static_cast<off_t>(off), SEEK_SET) ||
        std::fread(toc.data(), 1, toc.size(), in.get()) != toc.size())
        return fail(error, "Incomplete backup index");
    pl_sha256(toc.data(), toc.size(), digest.data());
    if (std::memcmp(digest.data(), header + 24, digest.size()) || std::memcmp(toc.data(), "TOC\x01", 4) ||
        u32(toc.data() + 4) != packages)
        return fail(error, "Backup index checksum or format is invalid");
    uint64_t ndirs = u64(toc.data() + 8), nfiles = u64(toc.data() + 16);
    uint64_t strings = u64(toc.data() + 24), nstrings = u64(toc.data() + 32);
    if (strings > size || !within(strings, nstrings, size) || packages > (size - 48) / 64 || ndirs > size / 24 ||
        nfiles > size / 80)
        return fail(error, "Invalid backup index size");
    size_t dirs = 48 + size_t(packages) * 64;
    size_t files = dirs + size_t(ndirs) * 24, children = files + size_t(nfiles) * 80;
    if (children > strings)
        return fail(error, "Invalid backup tables");
    Index index{toc, dirs, files, children, size_t(strings), size_t(strings + nstrings), blob, length, {}, error};
    std::vector<const uint8_t *> parts;
    bool right_title = false, right_update = false;
    for (uint32_t i = 0; i < packages; ++i) {
        const auto *part = toc.data() + 48 + size_t(i) * 64;
        if (u64(part) != title)
            continue;
        right_title = true;
        uint32_t kind = u32(part + 24), version = u32(part + 20);
        if (kind > 1 || version > update)
            continue;
        right_update |= version == update;
        parts.push_back(part);
    }
    if (!right_title)
        return fail(error, "This backup is for a different game");
    if (!right_update)
        return fail(error, "This game needs update 2.0.0");
    std::stable_sort(parts.begin(), parts.end(), [](const uint8_t *a, const uint8_t *b) {
        if (u32(a + 24) != u32(b + 24))
            return u32(a + 24) < u32(b + 24);
        return u32(a + 20) < u32(b + 20);
    });
    for (const uint8_t *part : parts) {
        std::set<uint32_t> visited;
        std::set<std::string> names;
        uint32_t exefs = u32(part + 12), romfs = u32(part + 16);
        if (exefs != UINT32_MAX && !index.collect(exefs, "exefs", visited, names, 0))
            return false;
        if (romfs != UINT32_MAX && !index.collect(romfs, "romfs", visited, names, 0))
            return false;
    }
    if (!index.merged.count("exefs/main") || !index.merged.count("romfs/data.zip"))
        return fail(error, "The backup is missing game code or data");
    Backup result;
    result.path = path;
    for (uint8_t byte : digest) {
        constexpr char hex[] = "0123456789abcdef";
        result.fingerprint += hex[byte >> 4];
        result.fingerprint += hex[byte & 15];
    }
    for (auto &item : index.merged) {
        if (item.second.size > std::numeric_limits<uint64_t>::max() - result.bytes)
            return fail(error, "Invalid total output size");
        result.bytes += item.second.size;
        result.files.push_back(std::move(item.second));
    }
    out = std::move(result);
    return true;
}

int open_archive(const std::string &game, uint64_t title, uint32_t update, uint64_t &offset, uint64_t &size) {
    int ref = open((game + "/archive.ref").c_str(), O_RDONLY | O_NOFOLLOW);
    if (ref < 0) return errno == ENOENT ? -1 : -2;
    off_t length = lseek(ref, 0, SEEK_END);
    if (length < 74 || length > 4168 || lseek(ref, 0, SEEK_SET) < 0) { close(ref); return -2; }
    Stream contents(fdopen(ref, "rb"), std::fclose);
    if (!contents) { close(ref); return -2; }
    std::string record(size_t(length), '\0');
    if (std::fread(record.data(), 1, record.size(), contents.get()) != record.size() ||
        record.compare(0, 7, "BRARC1\n") || record[71] != '\n' || record[72] != '/' ||
        record.find('\0') != std::string::npos) return -2;
    std::string path = record.substr(72), error;
    Backup backup;
    if (!inspect(path, title, update, backup, error) || backup.fingerprint != record.substr(7, 64)) return -2;
    for (const File &file : backup.files) {
        if (file.path != "romfs/data.zip" || file.compressed) continue;
        int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW);
        if (fd < 0) return -2;
        uint8_t header[128];
        off_t bytes = lseek(fd, 0, SEEK_END);
        if (bytes < 128 || pread(fd, header, sizeof header, 0) != sizeof header ||
            std::memcmp(header, "NUP\1", 4) != 0 || u64(header + 64) != uint64_t(bytes) ||
            !within(file.offset, file.size, uint64_t(bytes))) { close(fd); return -2; }
        constexpr char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < 32; ++i) {
            if (hex[header[24+i] >> 4] != backup.fingerprint[2*i] ||
                hex[header[24+i] & 15] != backup.fingerprint[2*i+1]) { close(fd); return -2; }
        }
        offset = file.offset;
        size = file.size;
        return fd;
    }
    return -2;
}
} // namespace barrel_setup

#ifdef SAR_GAME_GPU
extern "C" int barrel_open_archive(const char *game, uint64_t *offset, uint64_t *size) {
    return barrel_setup::open_archive(game, SAR_INPUT_TITLE, SAR_INPUT_VERSION, *offset, *size);
}
#endif
