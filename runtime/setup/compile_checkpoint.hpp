#pragma once
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>
extern "C" {
#include "sha256.h"
}

namespace barrel_setup {
// One independent record for each submission. Only a successful atomic object
// rename may be recorded. No partial index ever counts as a completed module.
// An interrupted write or damaged object costs just that job on the next try.
class CompileCheckpoint {
    using Digest = std::array<uint8_t, 32>;
    struct Record {
        Digest key;
        Digest object;
        uint64_t bytes;
    };
    static_assert(sizeof(Record) == 72);
    static constexpr size_t max_jobs = 200000;
    int fd_ = -1;
    Sha256 prefix_{};
    off_t previous_ = 0;

    Digest key(size_t slot, const std::string &path) const {
        Sha256 state = prefix_;
        const auto start = path.rfind('/') + 1;
        pl_sha256_update(&state, &slot, sizeof slot);
        pl_sha256_update(&state, path.data() + start, path.size() - start);
        Digest result;
        pl_sha256_final(&state, result.data());
        return result;
    }

public:
    CompileCheckpoint() = default;
    CompileCheckpoint(const CompileCheckpoint &) = delete;
    CompileCheckpoint &operator=(const CompileCheckpoint &) = delete;
    ~CompileCheckpoint() { reset(); }

    void reset() {
        if (fd_ >= 0) close(fd_);
        fd_ = -1;
        previous_ = 0;
    }
    bool begin(const std::string &directory, const char *recipe, const void *module, size_t size) {
        reset();
        if (!size || !module || !recipe || std::strlen(recipe) != 64) return false;
        fd_ = open((directory + "/objects.partial-v1").c_str(),
                   O_CREAT | O_RDWR | O_NOFOLLOW | O_NONBLOCK, 0600);
        if (fd_ < 0) return false;
        previous_ = lseek(fd_, 0, SEEK_END);
        if (previous_ < 0 || uint64_t(previous_) > max_jobs * sizeof(Record)) {
            reset();
            return false;
        }
        // Freeze the identity before any worker starts. The hash includes all
        // compiler inputs, the actual module bytes and the deterministic job ID.
        pl_sha256_init(&prefix_);
        pl_sha256_update(&prefix_, recipe, 64);
        pl_sha256_update(&prefix_, module, size);
        return true;
    }
    bool record(size_t slot, const std::string &path, const void *data, size_t bytes) const {
        if (fd_ < 0 || slot >= max_jobs || bytes < 64 || bytes > (256u << 20)) return false;
        Record item{key(slot, path), {}, bytes};
        Sha256 hash;
        pl_sha256_init(&hash);
        pl_sha256_update(&hash, item.key.data(), item.key.size());
        pl_sha256_update(&hash, data, bytes);
        pl_sha256_final(&hash, item.object.data());
        const auto *p = reinterpret_cast<const uint8_t *>(&item);
        size_t pos = 0;
        while (pos < sizeof item) {
            ssize_t n = pwrite(fd_, p + pos, sizeof item - pos, off_t(slot * sizeof item + pos));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += size_t(n);
        }
        return true;
    }
    size_t lookup(size_t slot, const std::string &path) const {
        if (fd_ < 0 || slot >= max_jobs || (slot + 1) * sizeof(Record) > uint64_t(previous_)) return 0;
        Record item{};
        ssize_t n;
        do {
            n = pread(fd_, &item, sizeof item, off_t(slot * sizeof item));
        } while (n < 0 && errno == EINTR);
        if (n != sizeof item || item.bytes < 64 || item.bytes > (256u << 20) ||
            item.key != key(slot, path)) return 0;
        const int file = open((path + ".o").c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        if (file < 0) return 0;
        bool valid = lseek(file, 0, SEEK_END) == off_t(item.bytes);
        Sha256 hash;
        pl_sha256_init(&hash);
        pl_sha256_update(&hash, item.key.data(), item.key.size());
        uint8_t block[32768];
        for (size_t pos = 0; valid && pos < item.bytes;) {
            size_t want = item.bytes - pos;
            if (want > sizeof block) want = sizeof block;
            n = pread(file, block, want, off_t(pos));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { valid = false; break; }
            pl_sha256_update(&hash, block, size_t(n));
            pos += size_t(n);
        }
        close(file);
        Digest digest;
        pl_sha256_final(&hash, digest.data());
        return valid && digest == item.object ? size_t(item.bytes) : 0;
    }
};
}
