#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cerrno>
#include <fcntl.h>
#include <memory>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include "glslang/Include/glslang_c_interface.h"
#include "glslang/Public/resource_limits_c.h"
#include "ps5host.h"

extern "C" {
#include "sha256.h"
int barrel_open_archive(const char *game, uint64_t *offset, uint64_t *size);
}

namespace {
int archive_fd = -1;
uint64_t archive_base, archive_size;
std::string cache_directory;
std::string game_directory;
bool compiler_open = false;

bool begin_shader_cache(const char *cache) {
    if (compiler_open || (mkdir(cache, 0755) < 0 && errno != EEXIST)) return false;
    if (!glslang_initialize_process()) return false;
    compiler_open = true;
    cache_directory = cache;
    return true;
}

void end_shader_cache() {
    if (compiler_open) glslang_finalize_process();
    compiler_open = false;
    cache_directory.clear();
}

bool valid_key(const char *key) {
    return std::strlen(key) == 16 && std::strspn(key, "0123456789abcdef") == 16;
}

bool write_file(const std::string &path, const void *data, size_t size) {
    int fd = open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    const char *bytes = static_cast<const char *>(data);
    size_t done = 0;
    while (done < size) {
        ssize_t n = write(fd, bytes + done, size - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += static_cast<size_t>(n);
    }
    bool complete = done == size;
    if (close(fd) != 0) complete = false;
    return complete;
}

bool file_digest(const std::string &path, size_t limit, uint8_t *result) {
    int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return false;
    Sha256 h;
    pl_sha256_init(&h);
    uint8_t b[8192];
    size_t total = 0;
    bool ok = true;
    for (;;) {
        ssize_t n = read(fd, b, sizeof b);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 || static_cast<size_t>(n) > limit - total) { ok = false; break; }
        if (!n) break;
        total += static_cast<size_t>(n);
        pl_sha256_update(&h, b, static_cast<size_t>(n));
    }
    close(fd);
    if (ok && total) pl_sha256_final(&h, result);
    return ok && total;
}
}

extern "C" int barrel_shader_open(const char *game, const char *cache, uint64_t *length) {
    const std::string plain = std::string(game) + "/romfs/data.zip";
    archive_base = archive_size = 0;
    archive_fd = open(plain.c_str(), O_RDONLY | O_NOFOLLOW);
    if (archive_fd >= 0) {
        off_t bytes = lseek(archive_fd, 0, SEEK_END);
        if (bytes <= 0) { close(archive_fd); archive_fd = -1; return -1; }
        archive_size = static_cast<uint64_t>(bytes);
    } else {
        archive_fd = barrel_open_archive(game, &archive_base, &archive_size);
        if (archive_fd < 0) return -1;
    }
    if (!begin_shader_cache(cache)) {
        close(archive_fd);
        archive_fd = -1;
        return -1;
    }
    game_directory = game;
    *length = archive_size;
    return 0;
}

extern "C" void barrel_shader_close() {
    if (archive_fd >= 0) {
        close(archive_fd);
        archive_fd = -1;
    }
    end_shader_cache();
    game_directory.clear();
}

extern "C" int barrel_shader_read(uint64_t at, void *data, size_t size) {
    if (archive_fd < 0 || at > archive_size || size > archive_size - at) return -1;
    size_t done = 0;
    while (done < size) {
        ssize_t n = pread(archive_fd, static_cast<char *>(data) + done, size - done,
                          static_cast<off_t>(archive_base + at + done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        done += static_cast<size_t>(n);
    }
    return 0;
}

extern "C" bool barrel_have_shader(const char *key) {
    if (!valid_key(key)) return false;
    std::string stem = cache_directory + "/" + key;
    uint8_t expected[64], hashes[64];
    int fd = open((stem + ".sum").c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return false;
    size_t bytes = 0;
    while (bytes < sizeof expected) {
        ssize_t n = read(fd, expected + bytes, sizeof expected - bytes);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        bytes += static_cast<size_t>(n);
    }
    close(fd);
    return bytes == sizeof expected && file_digest(stem+".spv",32u<<20,hashes)
        && file_digest(stem+".meta",2u<<20,hashes+32) && std::memcmp(expected,hashes,64)==0;
}

extern "C" int barrel_save_shader(const char *key, const char *kind, const char *code,
                                   const char *metadata, size_t metadata_bytes) {
    if (!valid_key(key) || !metadata_bytes || metadata_bytes > (2u << 20)) return -1;
    glslang_stage_t stage;
    if (std::strcmp(kind,"vert")==0) stage=GLSLANG_STAGE_VERTEX;
    else if (std::strcmp(kind,"frag")==0) stage=GLSLANG_STAGE_FRAGMENT;
    else if (std::strcmp(kind,"comp")==0) stage=GLSLANG_STAGE_COMPUTE;
    else return -1;
    glslang_input_t input{};
    input.language=GLSLANG_SOURCE_GLSL;
    input.stage=stage;
    input.client=GLSLANG_CLIENT_VULKAN;
    input.client_version=GLSLANG_TARGET_VULKAN_1_3;
    input.target_language=GLSLANG_TARGET_SPV;
    input.target_language_version=GLSLANG_TARGET_SPV_1_6;
    input.code=code;
    input.default_version=450;
    input.default_profile=GLSLANG_NO_PROFILE;
    input.messages=static_cast<glslang_messages_t>(GLSLANG_MSG_SPV_RULES_BIT|GLSLANG_MSG_VULKAN_RULES_BIT);
    input.resource=glslang_default_resource();
    std::unique_ptr<glslang_shader_t,decltype(&glslang_shader_delete)> shader(glslang_shader_create(&input),glslang_shader_delete);
    if (!shader) return -1;
    if (!glslang_shader_preprocess(shader.get(),&input) || !glslang_shader_parse(shader.get(),&input)) {
        host_log_sync("setup","Shader %.16s (%s) compile failed: %.160s",key,kind,glslang_shader_get_info_log(shader.get()));
        return -1;
    }
    std::unique_ptr<glslang_program_t,decltype(&glslang_program_delete)> program(glslang_program_create(),glslang_program_delete);
    if (!program) return -1;
    glslang_program_add_shader(program.get(),shader.get());
    if (!glslang_program_link(program.get(),input.messages)) {
        host_log_sync("setup","Shader %.16s link failed: %.160s",key,glslang_program_get_info_log(program.get()));
        return -1;
    }
    glslang_program_SPIRV_generate(program.get(),stage);
    const size_t words = glslang_program_SPIRV_get_size(program.get());
    const uint32_t *spv = glslang_program_SPIRV_get_ptr(program.get());
    if (!spv || words < 5 || words > (8u << 20) || spv[0] != 0x07230203u) return -1;
    const size_t bytes = words * sizeof(uint32_t);
    const std::string stem = cache_directory + "/" + key;
    uint8_t hashes[64];
    pl_sha256(spv,bytes,hashes);
    pl_sha256(metadata,metadata_bytes,hashes+32);
    if (!write_file(stem+".spv.part",spv,bytes) || !write_file(stem+".meta.part",metadata,metadata_bytes)
        || !write_file(stem+".sum.part",hashes,sizeof hashes)) return -1;
    if (rename((stem+".meta.part").c_str(),(stem+".meta").c_str())<0
        || rename((stem+".spv.part").c_str(),(stem+".spv").c_str())<0
        || rename((stem+".sum.part").c_str(),(stem+".sum").c_str())<0) return -1;
    return 0;
}

static bool write_override(const char *name, const void *data, size_t size) {
    const std::string directory = game_directory + "/romfs_override";
    if (mkdir(directory.c_str(), 0755) < 0 && errno != EEXIST) return false;
    const std::string path = directory + "/" + name;
    const std::string temporary = path + ".part";
    if (!write_file(temporary, data, size) || rename(temporary.c_str(), path.c_str()) != 0) return false;
    uint8_t digest[32];
    pl_sha256(data, size, digest);
    char hex[65];
    for (size_t i = 0; i < sizeof digest; ++i)
        std::snprintf(hex + 2 * i, 3, "%02x", static_cast<unsigned>(digest[i]));
    host_log_sync("setup", "Prepared %s (%zu bytes, SHA-256 %s)", name, size, hex);
    return true;
}

extern "C" int barrel_save_render_settings(const void *data, size_t size) {
    if (!size || !write_override("veclipse_build.cvar", data, size)) return -1;
    host_log_sync("setup", "Prepared PS5 render settings from backup (%zu bytes)", size);
    return 0;
}

extern "C" int barrel_save_overlay(const void *data, size_t size) {
    if (size < 24 || size > (2u << 20) || memcmp(data, "BRROWS1\0", 8) != 0) return -1;
    if (!write_override("mission-rows.bin", data, size)) return -1;
    host_log_sync("setup", "Built native mission and gameplay settings from backup: %zu overlay bytes", size);
    return 0;
}

extern "C" int brps64_translate_stage(const char *, const void *, size_t,
                                       const void *, size_t, const void *, size_t);

namespace {
struct StageJob {
    const char *directory, *key;
    const void *control, *code, *constants;
    size_t control_size, code_size, constants_size;
    int status;
};

void *translate_stage_job(void *arg) {
    auto &job = *static_cast<StageJob *>(arg);
    if (begin_shader_cache(job.directory)) {
        job.status = brps64_translate_stage(job.key, job.control, job.control_size,
                                            job.code, job.code_size, job.constants, job.constants_size);
        end_shader_cache();
    }
    return nullptr;
}
}

// Invoked on demand by the serialized renderer. Shader translation uses a native
// stack and releases compiler memory before the PS5 driver creates the pipeline.
extern "C" int brps64_compile_runtime_shader(const char *directory, const char *key,
    const void *control, size_t control_size, const void *code, size_t code_size,
    const void *constants, size_t constants_size) {
    StageJob job{directory, key, control, code, constants, control_size, code_size, constants_size, -1};
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return -1;
    pthread_t thread;
    int error = pthread_attr_setstacksize(&attr, 16u << 20);
    if (!error) error = pthread_create(&thread, &attr, translate_stage_job, &job);
    pthread_attr_destroy(&attr);
    if (error || pthread_join(thread, nullptr) != 0) return -1;
    return job.status;
}
