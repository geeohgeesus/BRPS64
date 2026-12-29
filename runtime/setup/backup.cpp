#include "backup.hpp"
extern "C" {
#include "sha256.h"
}

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <dirent.h>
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
struct Candidate {
    Source input;
    std::map<std::string, File> files;
    uint32_t version = 0;
    bool recognized = false, matches = true, base = false, updated = false;
};

std::string hex_digest(const std::array<uint8_t, 32> &digest) {
    std::string result;
    constexpr char hex[] = "0123456789abcdef";
    for (uint8_t b : digest) {
        result += hex[b >> 4];
        result += hex[b & 15];
    }
    return result;
}

bool read_index(const std::string &path, uint64_t title, uint32_t update, Candidate &result, std::string &error) {
    error.clear();
    int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return fail(error, "Cannot open this backup");
    Stream in(fdopen(fd, "rb"), std::fclose);
    if (!in) { close(fd); return fail(error, "Cannot open backup stream"); }
    off_t actual = lseek(fd, 0, SEEK_END);
    if (actual < 128 || lseek(fd, 0, SEEK_SET) != 0) return fail(error, "Cannot read this backup");
    uint8_t header[128];
    if (std::fread(header, 1, sizeof header, in.get()) != sizeof header || std::memcmp(header, "NUP\x01", 4))
        return fail(error, "Invalid NUP format");
    result.recognized = true;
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
        result.base |= kind == 0;
        result.version = std::max(result.version, version);
        parts.push_back(part);
    }
    result.matches = right_title;
    if (!right_title)
        return fail(error, "This backup is for a different game");
    if (parts.empty())
        return fail(error, "This game needs update 1.2.0");
    result.updated = right_update;
    std::stable_sort(parts.begin(), parts.end(), [](const uint8_t *a, const uint8_t *b) {
        if (u32(a + 24) != u32(b + 24))
            return u32(a + 24) < u32(b + 24);
        return u32(a + 20) < u32(b + 20);
    });
    for (const uint8_t *part : parts) {
        std::set<uint32_t> visited;
        std::set<std::string> names;
        // Code-only or data-only updates can mark an absent tree with
        // either UINT32_MAX or the package root containing the other tree.
        const uint32_t root = u32(part + 8);
        uint32_t exefs = u32(part + 12), romfs = u32(part + 16);
        if (exefs == root && romfs != UINT32_MAX) exefs = UINT32_MAX;
        if (romfs == root && exefs != UINT32_MAX) romfs = UINT32_MAX;
        if (exefs != UINT32_MAX && !index.collect(exefs, "exefs", visited, names, 0))
            return false;
        if (romfs != UINT32_MAX && !index.collect(romfs, "romfs", visited, names, 0))
            return false;
    }
    result.input.path = path;
    result.input.fingerprint = hex_digest(digest);
    result.files = std::move(index.merged);
    return true;
}

bool complete(const Candidate &c) {
    return c.updated && c.files.count("exefs/main") && c.files.count("romfs/data.zip");
}

// Keep the old index key for a single NUP. For a split pair the order is
// always game, update, regardless of the directory order or filenames.
bool assemble(Candidate &game, Candidate *patch, Backup &out, std::string &error) {
    Backup result;
    result.inputs[0] = game.input;
    result.fingerprint = game.input.fingerprint;
    if (patch) {
        if (!game.base || !patch->updated || patch->base)
            return fail(error, "Game and update do not match");
        result.inputs[1] = patch->input;
        const auto pair = game.input.fingerprint + patch->input.fingerprint;
        std::array<uint8_t, 32> digest{};
        pl_sha256(pair.data(), pair.size(), digest.data());
        result.fingerprint = hex_digest(digest);
        for (auto &item : patch->files) {
            item.second.source = 1;
            game.files[item.first] = std::move(item.second);
        }
        game.updated = true;
    }
    if (!game.updated)
        return fail(error, "This game needs update 1.2.0");
    if (!complete(game))
        return fail(error, "The backup is missing game code or data");
    for (auto &item : game.files) {
        if (item.second.size > std::numeric_limits<uint64_t>::max() - result.bytes)
            return fail(error, "Invalid total output size");
        result.bytes += item.second.size;
        result.files.push_back(std::move(item.second));
    }
    error.clear();
    out = std::move(result);
    return true;
}
} // namespace

bool inspect(const std::string &path, uint64_t title, uint32_t update, Backup &out, std::string &error) {
    Candidate game;
    return read_index(path, title, update, game, error) && assemble(game, nullptr, out, error);
}

bool discover(const std::string &directory, uint64_t title, uint32_t update, Backup &out, std::string &error) {
    error.clear();
    DIR *dir = opendir(directory.c_str());
    if (!dir) return fail(error, "Cannot read the BRPS64 folder");
    std::vector<std::string> names;
    for (;;) {
        errno = 0;
        dirent *entry = readdir(dir);
        if (!entry) {
            const int status = errno;
            closedir(dir);
            if (status) return fail(error, "Could not finish scanning the BRPS64 folder");
            break;
        }
        if (entry->d_type != DT_REG && entry->d_type != DT_UNKNOWN) continue;
        const std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    Candidate base, patch;
    std::string issue;
    for (const auto &name : names) {
        // Path bytes pass unchanged from readdir to open. Never interpolate
        // a filename into the UI, logs, build key or a line-based manifest.
        Candidate item;
        std::string why;
        if (!read_index(directory + "/" + name, title, update, item, why)) {
            if (item.recognized && item.matches) issue = why;
            continue;
        }
        // A self-contained game always wins, including a premerged 1.2.0 dump.
        if (item.base && complete(item)) return assemble(item, nullptr, out, error);
        if (item.base && (!base.base || item.version > base.version)) base = std::move(item);
        else if (!item.base && item.updated && (!patch.updated || (!complete(patch) && complete(item))))
            patch = std::move(item);
    }
    if (base.base && patch.updated) return assemble(base, &patch, out, error);
    if (complete(patch)) return assemble(patch, nullptr, out, error);
    if (patch.updated) return fail(error, "Update found. Add the base game");
    if (base.base) return assemble(base, nullptr, out, error);
    error = issue.empty() ? "No compatible game found" : issue;
    return false;
}

int open_archive(const std::string &game, uint64_t title, uint32_t update, uint64_t &offset, uint64_t &size) {
    int ref = open((game + "/archive.ref").c_str(), O_RDONLY | O_NOFOLLOW);
    if (ref < 0) return errno == ENOENT ? -1 : -2;
    off_t length = lseek(ref, 0, SEEK_END);
    if (length < 74 || length > 8265 || lseek(ref, 0, SEEK_SET) < 0) { close(ref); return -2; }
    Stream contents(fdopen(ref, "rb"), std::fclose);
    if (!contents) { close(ref); return -2; }
    std::string record(size_t(length), '\0');
    if (std::fread(record.data(), 1, record.size(), contents.get()) != record.size() ||
        record[71] != '\n' || record[72] != '/') return -2;
    // BRARC1 stores one absolute path. BRARC2 separates the two raw paths
    // with NUL, the one byte that cannot occur in a filesystem path.
    const bool split = record.compare(0, 7, "BRARC2\n") == 0;
    if (!split && record.compare(0, 7, "BRARC1\n")) return -2;
    const auto separator = record.find('\0');
    if (split != (separator != std::string::npos) ||
        (split && (separator <= 73 || separator + 1 >= record.size() || record[separator + 1] != '/' ||
                   record.find('\0', separator + 1) != std::string::npos))) return -2;
    std::string error;
    Candidate base, patch;
    Backup backup;
    // A legacy archive inside the moved data directory travelled with the
    // build. Only remap that precise sibling path on the same volume.
    // /app0, USB sources and unrelated custom paths keep their exact bytes.
    auto source_path = [&](std::string source) {
        const auto pos = game.rfind("/BRPS64/build-input/");
        if (pos != std::string::npos) {
            const auto old = game.substr(0, pos) + "/sar-ps5/";
            if (source.compare(0, old.size(), old) == 0)
                source.replace(0, old.size(), game.substr(0, pos) + "/BRPS64/");
        }
        return source;
    };
    if (!read_index(source_path(record.substr(72, separator - 72)), title, update, base, error) ||
        (split && !read_index(source_path(record.substr(separator + 1)), title, update, patch, error)) ||
        !assemble(base, split ? &patch : nullptr, backup, error) ||
        backup.fingerprint != record.substr(7, 64)) return -2;
    for (const File &file : backup.files) {
        if (file.path != "romfs/data.zip" || file.compressed) continue;
        const auto &source = backup.inputs[file.source];
        int fd = open(source.path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return -2;
        uint8_t header[128];
        off_t bytes = lseek(fd, 0, SEEK_END);
        if (bytes < 128 || pread(fd, header, sizeof header, 0) != sizeof header ||
            std::memcmp(header, "NUP\1", 4) != 0 || u64(header + 64) != uint64_t(bytes) ||
            !within(file.offset, file.size, uint64_t(bytes))) { close(fd); return -2; }
        constexpr char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < 32; ++i) {
            if (hex[header[24+i] >> 4] != source.fingerprint[2*i] ||
                hex[header[24+i] & 15] != source.fingerprint[2*i+1]) { close(fd); return -2; }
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
