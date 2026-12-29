#include "backup.hpp"
extern "C" {
#include "sha256.h"
// Stable streaming interface from libzstd, supplied by the PS5 kit.
struct ZSTD_DCtx_s;
struct ZSTD_inBuffer_s {
    const void *src;
    size_t size, pos;
};
struct ZSTD_outBuffer_s {
    void *dst;
    size_t size, pos;
};
ZSTD_DCtx_s *ZSTD_createDStream(void);
size_t ZSTD_freeDStream(ZSTD_DCtx_s *);
size_t ZSTD_initDStream(ZSTD_DCtx_s *);
size_t ZSTD_decompressStream(ZSTD_DCtx_s *, ZSTD_outBuffer_s *, ZSTD_inBuffer_s *);
unsigned ZSTD_isError(size_t);
}

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

namespace barrel_setup {
namespace {
using Stream = std::unique_ptr<FILE, decltype(&std::fclose)>;
constexpr size_t block = 512 * 1024;

bool read_block(int fd, uint8_t *buffer, size_t size) {
    while (size) {
        ssize_t count = read(fd, buffer, size);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        buffer += count;
        size -= size_t(count);
    }
    return true;
}

bool write_block(int fd, const uint8_t *buffer, size_t size) {
    while (size) {
        ssize_t count = write(fd, buffer, size);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        buffer += count;
        size -= size_t(count);
    }
    return true;
}

bool directory(const std::string &path, std::string &error) {
    if (mkdir(path.c_str(),0755) != 0 && errno != EEXIST) {
        error = std::string("Create directory: ") + std::strerror(errno);
        return false;
    }
    int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) {
        error = std::string("Open directory: ") + std::strerror(errno);
        return false;
    }
    close(fd);
    return true;
}

bool verify_existing(const std::string &path, const File &file, std::vector<uint8_t> &buffer,
                     const Progress &progress, uint64_t before, uint64_t total, bool &cancelled) {
    int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return false;
    Stream in(fdopen(fd,"rb"),std::fclose);
    if (!in) { close(fd); return false; }
    off_t size = lseek(fd,0,SEEK_END);
    if (size < 0 || uint64_t(size) != file.size || lseek(fd,0,SEEK_SET) != 0) return false;
    Sha256 hash;
    pl_sha256_init(&hash);
    uint64_t checked = 0;
    while (checked < file.size) {
        size_t want = size_t(std::min<uint64_t>(buffer.size(), file.size - checked));
        if (!read_block(fd, buffer.data(), want))
            return false;
        pl_sha256_update(&hash, buffer.data(), want);
        checked += want;
        if (!progress(file.path, before + checked, total)) {
            cancelled = true;
            return false;
        }
    }
    std::array<uint8_t, 32> sum;
    pl_sha256_final(&hash, sum.data());
    return sum == file.sha256;
}

bool expand(int input, int output, const File &file, std::vector<uint8_t> &in, std::vector<uint8_t> &out,
            const Progress &progress, uint64_t before, uint64_t total, std::string &error) {
    if (lseek(input, static_cast<off_t>(file.offset), SEEK_SET) < 0) {
        error = "Cannot seek in backup";
        return false;
    }
    Sha256 hash;
    pl_sha256_init(&hash);
    uint64_t written = 0, left = file.stored;
    // A stopped raw copy can continue at a byte offset. Verify the prefix
    // against the selected backup before including it in the final checksum.
    off_t partial = lseek(output, 0, SEEK_END);
    if (partial < 0 || lseek(output, 0, SEEK_SET) < 0) {
        error = "Cannot seek in partial file";
        return false;
    }
    if (!file.compressed && uint64_t(partial) <= file.size) {
        while (written < uint64_t(partial)) {
            size_t n = size_t(std::min<uint64_t>(in.size(), uint64_t(partial) - written));
            if (!read_block(input, in.data(), n) || !read_block(output, out.data(), n) ||
                std::memcmp(in.data(), out.data(), n) != 0)
                break;
            pl_sha256_update(&hash, in.data(), n);
            written += n;
            if (!progress(file.path, before + written, total)) {
                error = "Preparation cancelled";
                return false;
            }
        }
    }
    if (uint64_t(partial) != written) {
        if (ftruncate(output, off_t(written)) < 0 || lseek(output, off_t(written), SEEK_SET) < 0 ||
            lseek(input, off_t(file.offset + written), SEEK_SET) < 0) {
            error = "Cannot resume partial file";
            return false;
        }
    }
    left -= written;
    auto write = [&](const uint8_t *p, size_t n) {
        if (n > file.size - written) {
            error = "File exceeds its declared size";
            return false;
        }
        if (!write_block(output, p, n)) {
            error = std::strerror(errno);
            return false;
        }
        pl_sha256_update(&hash, p, n);
        written += n;
        if (!progress(file.path, before + written, total)) {
            error = "Preparation cancelled";
            return false;
        }
        return true;
    };
    std::unique_ptr<ZSTD_DCtx_s, decltype(&ZSTD_freeDStream)> stream(
        file.compressed ? ZSTD_createDStream() : nullptr, ZSTD_freeDStream);
    size_t remaining = 0;
    if (file.compressed && (!stream || ZSTD_isError(ZSTD_initDStream(stream.get())))) {
        error = "Cannot start decompression";
        return false;
    }
    while (left) {
        size_t n = size_t(std::min<uint64_t>(left, in.size()));
        if (!read_block(input, in.data(), n)) {
            error = "Backup ended early";
            return false;
        }
        left -= n;
        if (!stream) {
            if (!write(in.data(), n))
                return false;
            continue;
        }
        ZSTD_inBuffer_s src{in.data(), n, 0};
        for (;;) {
            size_t prev = src.pos;
            ZSTD_outBuffer_s dst{out.data(), out.size(), 0};
            remaining = ZSTD_decompressStream(stream.get(), &dst, &src);
            if (ZSTD_isError(remaining)) {
                error = "Invalid compressed data";
                return false;
            }
            if (!write(out.data(), dst.pos))
                return false;
            if (src.pos == n && (!remaining || left || dst.pos < out.size()))
                break;
            if (prev == src.pos && !dst.pos) {
                error = "Incomplete compressed data";
                return false;
            }
        }
    }
    std::array<uint8_t, 32> sum;
    pl_sha256_final(&hash, sum.data());
    if (remaining || written != file.size || sum != file.sha256) {
        error = "File size or SHA-256 does not match the backup";
        return false;
    }
    return true;
}
} // namespace

bool prepare(const Backup &backup, const std::string &root, const Progress &progress, std::string &error,
             bool use_archive_in_place) {
    error.clear();
    if (backup.fingerprint.size() != 64 || backup.files.empty()) {
        error = "No usable game files found";
        return false;
    }
    Stream inputs[] = {Stream(nullptr, std::fclose), Stream(nullptr, std::fclose)};
    for (size_t i = 0; i < backup.inputs.size(); ++i) {
        const auto &path = backup.inputs[i].path;
        if (path.empty()) continue;
        int source = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        if (source < 0) {
            error = "Game or update is unavailable";
            return false;
        }
        inputs[i].reset(fdopen(source, "rb"));
        if (!inputs[i]) {
            close(source);
            error = "Cannot open game files";
            return false;
        }
    }
    std::string builds = root + "/build-input", dir = builds + "/" + backup.fingerprint;
    std::string game = dir + "/game", temp_dir = dir + "/partial";
    if (!directory(builds, error) || !directory(dir, error) || !directory(game, error) ||
        !directory(temp_dir, error))
        return false;

    int lockfd = open((dir + "/prepare.lock").c_str(), O_CREAT | O_NOFOLLOW | O_RDWR, 0600);
    if (lockfd < 0) {
        error = std::strerror(errno);
        return false;
    }
    Stream guard(fdopen(lockfd, "r+"), std::fclose);
    if (!guard) {
        error = std::strerror(errno);
        close(lockfd);
        return false;
    }
    struct flock lock {};
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    if (fcntl(lockfd, F_SETLK, &lock)) {
        error = "This backup is being prepared";
        return false;
    }

    // The default in-place route verifies a large contiguous archive. Keep
    // smaller resume boundaries when a raw copy is actually needed.
    std::vector<uint8_t> in(use_archive_in_place ? 4 * block : block), out(block);
    uint64_t before = 0;
    std::string archive_partial;
    for (size_t i = 0; i < backup.files.size(); ++i) {
        const File &file = backup.files[i];
        if (file.source >= backup.inputs.size() || !inputs[file.source]) {
            error = "Missing game file source";
            return false;
        }
        const auto &input = inputs[file.source];
        if (!progress(file.path, before, backup.bytes)) {
            error = "Preparation cancelled";
            return false;
        }
        for (size_t pos = file.path.find('/'); pos != std::string::npos; pos = file.path.find('/', pos + 1))
            if (!directory(game + "/" + file.path.substr(0, pos), error))
                return false;
        if (use_archive_in_place && !file.compressed && file.path == "romfs/data.zip") {
            int fd = fileno(input.get());
            if (lseek(fd, off_t(file.offset), SEEK_SET) < 0) {
                error = "Cannot seek to game assets";
                return false;
            }
            Sha256 hash;
            pl_sha256_init(&hash);
            uint64_t checked = 0;
            while (checked < file.size) {
                size_t n = size_t(std::min<uint64_t>(in.size(), file.size - checked));
                if (!read_block(fd, in.data(), n)) {
                    error = "Cannot read game assets";
                    return false;
                }
                pl_sha256_update(&hash, in.data(), n);
                checked += n;
                if (!progress(file.path, before + checked, backup.bytes)) {
                    error = "Preparation cancelled";
                    return false;
                }
            }
            std::array<uint8_t, 32> digest;
            pl_sha256_final(&hash, digest.data());
            if (digest != file.sha256) {
                error = "Game asset SHA-256 does not match the backup";
                return false;
            }
            archive_partial = temp_dir + "/" + std::to_string(i) + ".part";
            before += file.size;
            continue;
        }
        std::string dest = game + "/" + file.path;
        bool cancelled = false;
        if (!verify_existing(dest, file, in, progress, before, backup.bytes, cancelled)) {
            if (cancelled) {
                error = "Preparation cancelled";
                return false;
            }
            // This staging directory belongs to the selected index. Finals are only replaced after verification.
            std::string tmp = temp_dir + "/" + std::to_string(i) + ".part";
            int fd = open(tmp.c_str(), O_CREAT | O_NOFOLLOW | O_RDWR, 0600);
            if (fd < 0) {
                error = std::strerror(errno);
                return false;
            }
            Stream output(fdopen(fd, "r+"), std::fclose);
            if (!output) {
                error = std::strerror(errno);
                close(fd);
                return false;
            }
            bool ok = expand(fileno(input.get()), fd, file, in, out, progress, before, backup.bytes, error);
            if (ok && fsync(fd)) {
                error = std::strerror(errno);
                ok = false;
            }
            if (ok && rename(tmp.c_str(), dest.c_str())) {
                error = std::strerror(errno);
                ok = false;
            }
            if (!ok) return false;
        }
        before += file.size;
    }
    if (!archive_partial.empty()) {
        const std::string temporary = temp_dir + "/archive.ref.part";
        const bool split = !backup.inputs[1].path.empty();
        std::string contents = (split ? "BRARC2\n" : "BRARC1\n") + backup.fingerprint + "\n" + backup.inputs[0].path;
        if (split) {
            contents.push_back('\0');
            contents += backup.inputs[1].path;
        }
        int fd = open(temporary.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW, 0600);
        if (fd < 0) { error = std::strerror(errno); return false; }
        bool ok = write_block(fd, reinterpret_cast<const uint8_t *>(contents.data()), contents.size());
        if (ok) ok = fsync(fd) == 0;
        if (close(fd) != 0) ok = false;
        if (!ok || rename(temporary.c_str(), (game + "/archive.ref").c_str()) < 0) {
            error = "Cannot save verified backup location";
            return false;
        }
        // A previous interrupted copy of this same archive is now redundant.
        unlink(archive_partial.c_str());
    }
    return true;
}
} // namespace barrel_setup
