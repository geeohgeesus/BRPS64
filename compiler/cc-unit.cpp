#include "compile.h"
#include "cpu-recipe.h"
#include "../runtime/setup/compile_checkpoint.hpp"
#include <atomic>
#include "../runtime/setup/compile_jobs.hpp"
#include <ps5platform/kernel.h>
#include <ps5platform/heap.h>
#include <cstdio>
#include <algorithm>
#include <dirent.h>
#include "link.h"
#include <vector>
#include <memory>
#include "ps5host.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <string>
#include "../runtime/setup/link_objects.hpp"
#include "../runtime/setup/physics_update.hpp"
#include <sys/stat.h>

extern "C" const CompileFile barrel_headers[];
extern "C" const int barrel_header_count;

static barrel_setup::CompileCheckpoint checkpoint;
static std::atomic<bool> checkpoint_error{false};
static size_t reused;
static std::string job_dir;
static int compile_unit(size_t slot, const char *output, const char *source, size_t length, size_t &object_length) {
    const char *path = "/br/unit.cpp";
    const char *args[] = {
        "-triple", "x86_64-sie-ps5", "-emit-obj", "-mrelocation-model", "pic", "-pic-level", "2",
        "-target-cpu", "znver2", "-ffp-contract=off", "-femulated-tls", "-fno-rtti", "-O1",
        "-std=c++17", "-x", "c++", "-I/br/runtime", "-isystem", "/br/libcpp", "-isystem", "/br/include",
        "-isystem", "/br/compiler", "-isystem", "/br/common", "-include", "/br/glue/guest_delta.h",
        "-include", "/br/runtime/clang_compat.h", "-DRECOMP_MEM_OFFSET=guest_host_delta",
        "-fwrapv", "-relaxed-aliasing", "-target-feature", "+cx16",
        "-fgnuc-version=4.2.1", "-fdeclspec", "-fno-use-init-array", "-ffunction-sections",
        "-Wno-parentheses-equality", "-fdata-sections", "-fno-plt", "-funwind-tables=2", "-mframe-pointer=all", "-ferror-limit", "2", "-working-directory", "/br", path
    };
    size_t obj_size = 0;
    char *diagnosis = nullptr;
    void *object = cc1_compile_with(args, sizeof args / sizeof *args, path, source, length,
                                    barrel_headers, barrel_header_count, &obj_size, &diagnosis);
    if (diagnosis) {
        const char *error = strstr(diagnosis, "error:");
        if (error) host_log_sync("setup","C++ diagnostic: %.132s", error);
        else if (*diagnosis) host_log_sync("setup","C++ diagnostic: %.132s", diagnosis);
        free(diagnosis);
    }
    if (!object) return -1;
    const auto *b = static_cast<const uint8_t *>(object);
    if (obj_size < 64 || memcmp(b,"\177ELF",4) || b[4] != 2 || b[5] != 1 || b[16] != 1 || b[18] != 62) {
        free(object);
        return -2;
    }
    std::string name(output);
    std::string out = name + ".o";
    std::string tmp = out + ".part";
    int fd = open(tmp.c_str(),O_CREAT | O_TRUNC | O_NOFOLLOW | O_WRONLY,0600);
    bool ok = fd >= 0;
    for (size_t pos = 0; ok && pos < obj_size;) {
        ssize_t done = write(fd,b+pos,obj_size-pos);
        if (done < 0 && errno == EINTR) continue;
        if (done <= 0) { ok = false; break; }
        pos += size_t(done);
    }
    if (fd >= 0 && close(fd)) ok = false;
    std::unique_ptr<void, decltype(&free)> kept(object, free);
    if (ok) ok = rename(tmp.c_str(),out.c_str()) == 0;
    if (!ok) return -3;
    if (!checkpoint_error.load(std::memory_order_relaxed) &&
        !checkpoint.record(slot, name, b, obj_size) && !checkpoint_error.exchange(true))
        host_log_sync("setup", "Partial CPU checkpoint unavailable. Continuing this module");
    object_length = obj_size;
    return 0;
}

extern "C" int barrel_setup_cpu_progress(const char *, unsigned long long, unsigned long long);
extern "C" int barrel_setup_poll_input(void);
static std::unique_ptr<barrel_setup::CompileStream> stream;
static std::string module_name;
static size_t next_log, expected_objects;
static bool draining;

static int compile_source(size_t slot, const std::string &path, const char *data, size_t size, size_t &bytes, void *) {
    int rc = compile_unit(slot, path.c_str(), data, size, bytes);
    if (rc) host_log_sync("setup", "Compiler stopped for %s (%d)", path.c_str(), rc);
    return rc;
}

extern "C" int barrel_object_progress(size_t total) {
    if (!stream) return 0;
    expected_objects = total;
    return barrel_setup_cpu_progress("Building CPU objects", stream->done(), total);
}

static bool compiler_tick(size_t done, size_t submitted, void *) {
    if (done >= next_log || (draining && done == submitted)) {
        struct ps5_heap_stats heap{};
        ps5_heap_stats(&heap);
        host_log_sync("setup", "CPU compile %s: %zu complete, %zu submitted, heap peak %zu MiB",
                      module_name.c_str(), done, submitted, heap.peak_bytes >> 20);
        next_log = done + 128;
    }
    if (expected_objects)
        return barrel_setup_cpu_progress("Building CPU objects", done, expected_objects) != 0;
    return draining ? barrel_setup_cpu_progress("Finishing CPU objects", done, submitted) != 0
                    : barrel_setup_poll_input() != 0;
}

extern "C" void barrel_reset_queue() {
    stream.reset();
    checkpoint.reset();
    checkpoint_error = false;
    job_dir.clear();
    reused = 0;
    module_name.clear();
    next_log = expected_objects = 0;
    draining = false;
    lld_mem_clear();
}

extern "C" void barrel_checkpoint_module(const void *data, size_t size) {
    if (!checkpoint.begin(job_dir, BRPS64_CPU_RECIPE, data, size)) {
        checkpoint_error = true;
        host_log_sync("setup", "Could not open CPU checkpoint for %s", module_name.c_str());
    }
}

extern "C" int barrel_reuse_unit(const char *path) {
    if (!stream) return -1;
    size_t bytes = checkpoint.lookup(stream->next_slot(), path);
    if (!bytes) return 0;
    if (stream->reuse(path, bytes)) return -1;
    ++reused;
    if (reused == 1 || reused % 512 == 0)
        host_log_sync("setup", "Resumed %zu verified CPU objects for %s", reused, module_name.c_str());
    return 1;
}

extern "C" void barrel_begin_compile(const char *name, const char *outdir) {
    job_dir = outdir;
    module_name = name;
    int64_t offset = 0;
    size_t available = 0;
    uint64_t affinity = 0;
    if (sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), PS5_KERNEL_DIRECT_ALIGNMENT,
                                           &offset, &available) != 0) available = 0;
    const unsigned cpus = scePthreadGetaffinity(pthread_self(), &affinity) == 0
                              ? unsigned(__builtin_popcountll(affinity)) : 1;
    const unsigned requested = barrel_setup::compiler_workers(cpus, available);
    stream = std::make_unique<barrel_setup::CompileStream>();
    const unsigned started = stream->start(requested, compile_source, nullptr);
    host_log_sync("setup", "CPU pipeline %s: %u compiler workers, %u allowed CPUs, %zu MiB direct headroom",
                  name, std::max(1u, started), cpus, available >> 20);
}

extern "C" int barrel_submit_source(const char *path, const char *data, size_t size) {
    if (!stream) return -1;
    // The tiny loader module uses write_stream rather than emit_batches.
    // It discovers extra entry points as it goes, so check its cache here.
    if (module_name == "rtld") {
        const int hit = barrel_reuse_unit(path);
        if (hit != 0) return hit > 0 ? 0 : -1;
    }
    return stream->submit(path, data, size, compiler_tick);
}

static bool valid_object_name(const std::string &name, const std::string &module) {
    return name.size() < 128 && name.size() > module.size() + 6 && name.rfind(module+"_", 0) == 0
        && name.compare(name.size()-6, 6, ".cpp.o") == 0
        && name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_.") == std::string::npos;
}

static bool publish_objects(const char *outdir, const char *module) {
    const auto &results = stream->results();
    if (results.size() < 2) return false;
    std::string target = std::string(outdir)+"/objects.v1";
    std::string temporary = target+".part";
    int fd = open(temporary.c_str(), O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    FILE *file = fdopen(fd, "w");
    if (!file) { close(fd); return false; }
    bool ok = fprintf(file, "BRCPU1 %zu\n", results.size()) > 0;
    for (const auto &item : results) {
        std::string name = item.path.substr(item.path.rfind('/')+1);
        if (!ok || !item.bytes || !valid_object_name(name,module) ||
            fprintf(file, "%zu %s\n", item.bytes, name.c_str()) <= 0) { ok = false; break; }
    }
    if (ok) ok = fflush(file) == 0 && fsync(fd) == 0;
    if (fclose(file) != 0) ok = false;
    return ok && rename(temporary.c_str(), target.c_str()) == 0;
}

extern "C" int barrel_compile_queued(const char *outdir, const char *module) {
    if (!stream) return -2;
    draining = true;
    int status = stream->finish(compiler_tick);
    if (status != 0) return status;
    if (expected_objects && stream->results().size() != expected_objects) return -3;
    if (!publish_objects(outdir, module)) return -3;
    checkpoint.reset();
    // Keep the small checkpoint for local repairs if one completed file is lost.
    host_log_sync("setup", "Prepared %zu PS5 objects for %s (%zu reused)", stream->results().size(), module, reused);
    return 0;
}

#include "guest-support.h"
#include "../runtime/include/runtime.h"
#include <algorithm>
#include <dirent.h>

static uint16_t elf16(const unsigned char *p) { uint16_t v; memcpy(&v,p,sizeof v); return v; }
static uint32_t elf32(const unsigned char *p) { uint32_t v; memcpy(&v,p,sizeof v); return v; }
static uint64_t elf64(const unsigned char *p) { uint64_t v; memcpy(&v,p,sizeof v); return v; }
static bool inside_image(uint64_t off, uint64_t n, size_t size) {
    return off <= size && n <= size - off;
}

static bool valid_game_elf(const unsigned char *data, size_t size) {
    if (!data || size < 64 || memcmp(data,"\177ELF",4) || data[4] != 2 || data[5] != 1
        || elf16(data+16) != 3 || elf16(data+18) != 62) return false;
    uint64_t ph=elf64(data+32), sh=elf64(data+40);
    uint16_t pstride=elf16(data+54), pn=elf16(data+56), stride=elf16(data+58), count=elf16(data+60);
    if (pstride < 56 || stride < 64 || !count || !inside_image(ph,uint64_t(pn)*pstride,size)
        || !inside_image(sh,uint64_t(count)*stride,size)) return false;
    bool has_code=false, dynamic=false, symbols=false;
    unsigned unresolved=0;
    for (uint16_t i=0;i<pn;++i) {
        const unsigned char *p=data+ph+uint64_t(i)*pstride;
        if (!inside_image(elf64(p+8),elf64(p+32),size)) return false;
        if (elf32(p)==1 && (elf32(p+4)&1u) && elf64(p+32)>0) has_code=true;
        if (elf32(p)==2) dynamic=true;
    }
    for (uint16_t si=0;si<count;++si) {
        const unsigned char *s=data+sh+uint64_t(si)*stride;
        if (elf32(s+4)!=11) continue;
        symbols=true;
        uint64_t start=elf64(s+24), bytes=elf64(s+32), step=elf64(s+56);
        unsigned strings=elf32(s+40);
        if (step!=24 || bytes%step || strings>=count || !inside_image(start,bytes,size)) return false;
        const unsigned char *str=data+sh+uint64_t(strings)*stride;
        uint64_t off=elf64(str+24), len=elf64(str+32);
        if (elf32(str+4)!=3 || !inside_image(off,len,size)) return false;
        for (uint64_t i=0;i<bytes;i+=step) {
            const unsigned char *sym=data+start+i;
            if (elf16(sym+6) || sym[4]>>4!=1 || !elf32(sym)) continue;
            unsigned idx=elf32(sym);
            if (idx>=len || !memchr(data+off+idx,0,len-idx)) return false;
            const char *name=reinterpret_cast<const char*>(data+off+idx);
            if (!guest_blob_resolve_import(name)) {
                if (unresolved < 24) host_log_sync("setup","Game link has unresolved import %.160s",name);
                ++unresolved;
            }
        }
    }
    return has_code && dynamic && symbols && unresolved == 0;
}

struct ObjectRef {
    std::string path;
    size_t bytes; // Zero only for a legacy directory with no size inventory.
    bool operator<(const ObjectRef &other) const { return path < other.path; }
    bool operator==(const ObjectRef &other) const { return path == other.path; }
};

static bool module_object_names(const std::string &dir, const std::string &module,
                                std::vector<ObjectRef> &out, bool check_files, bool subset = false) {
    const std::string inventory = dir+"/objects.v1";
    int inventory_fd = open(inventory.c_str(), O_RDONLY|O_NOFOLLOW);
    if (inventory_fd >= 0) {
        FILE *file = fdopen(inventory_fd, "r");
        if (!file) { close(inventory_fd); return false; }
        size_t count = 0;
        bool ok = fscanf(file, "BRCPU1 %zu", &count) == 1 && count >= 2 && count <= 200000;
        bool dispatch = false;
        std::vector<ObjectRef> paths;
        if (ok) paths.reserve(count);
        for (size_t i=0; ok && i<count; ++i) {
            size_t bytes = 0;
            char name[128]{};
            ok = fscanf(file, "%zu %127s", &bytes, name) == 2 && bytes >= 64 && bytes <= (256u << 20)
                 && valid_object_name(name,module);
            if (!ok) break;
            const std::string path = dir+"/"+name;
            // On a relink the object reader checks size and format together.
            // Only open here when testing whether a module is still complete.
            if (check_files) {
                int fd = open(path.c_str(), O_RDONLY|O_NOFOLLOW);
                if (fd < 0) { ok = false; break; }
                ok = lseek(fd,0,SEEK_END) == static_cast<off_t>(bytes);
                close(fd);
            }
            if (name == module+"_dispatch.cpp.o") dispatch = true;
            paths.push_back({path, bytes});
        }
        char extra = 0;
        if (ok && fscanf(file, " %c", &extra) != EOF) ok = false;
        if (ferror(file)) ok = false;
        fclose(file);
        std::sort(paths.begin(),paths.end());
        if (!ok || dispatch == subset || std::adjacent_find(paths.begin(),paths.end()) != paths.end()) return false;
        out = std::move(paths);
        return true;
    }
    if (subset || errno != ENOENT) return false;
    std::string filename=dir+"/"+module+".elf";
    // The atomically published module ELF is the completion marker. Only read the header here.
    int marker=open(filename.c_str(),O_RDONLY|O_NOFOLLOW);
    unsigned char h[64];
    if (marker<0) return false;
    ssize_t n=read(marker,h,sizeof h);
    close(marker);
    if (n!=sizeof h || memcmp(h,"\177ELF",4)!=0 || h[4]!=2 || h[5]!=1 || elf16(h+16)!=3 || elf16(h+18)!=62) return false;
    DIR *folder=opendir(dir.c_str());
    if (!folder) return false;
    const std::string prefix=module+"_";
    bool dispatch=false;
    while (dirent *x=readdir(folder)) {
        std::string name=x->d_name;
        if (name.rfind(prefix,0)!=0 || name.size()<7 || name.compare(name.size()-6,6,".cpp.o")!=0) continue;
        if (name==module+"_dispatch.cpp.o") dispatch=true;
        out.push_back({dir+"/"+name, 0});
    }
    closedir(folder);
    std::sort(out.begin(), out.end());
    return dispatch && out.size()>=2;
}

extern "C" int barrel_module_complete(const char *working,const char *name) {
    if (!working || !name) return 0;
    std::vector<ObjectRef> old;
    return module_object_names(std::string(working)+"/cpu-"+name,name,old,true) ? 1 : 0;
}


// Only a successful atomic link can mark the cached executable current.
// A different input has its own build directory. A changed CPU recipe
// invalidates this marker as well as the resumable partial-object records.
static bool physics_marker(const std::string &build, bool publish) {
    struct stat info{};
    if (stat((build + "/guest.elf").c_str(), &info) || info.st_size <= 0) return false;
    const std::string key = std::string(BRPS64_CPU_RECIPE) + " " +
                            std::to_string(static_cast<unsigned long long>(info.st_size)) + "\n";
    const auto path = build + "/physics-v1.ready";
    if (!publish) {
        int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW);
        if (fd < 0) return false;
        char data[128];
        const auto n = read(fd, data, sizeof data);
        close(fd);
        return n == static_cast<ssize_t>(key.size()) && !memcmp(data, key.data(), key.size());
    }
    const auto tmp = path + ".part";
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    bool ok = write(fd, key.data(), key.size()) == static_cast<ssize_t>(key.size()) && !fsync(fd);
    if (close(fd)) ok = false;
    return ok && !rename(tmp.c_str(), path.c_str());
}

extern "C" int barrel_physics_pending(const char *working) {
    const std::string build(working);
    if (physics_marker(build, false)) return 0;
    std::vector<ObjectRef> old;
    return module_object_names(build + "/cpu-main", "main", old, false) &&
           old.size() == 8029 && old.front().bytes != 0;
}

extern "C" int barrel_link_game(const char *working, const char *output, int refresh, int fresh_main) {
    const char *modules[]={"main","sdk","subsdk0","subsdk1","subsdk2","subsdk3"};
    std::vector<ObjectRef> paths;
    for (const char *m:modules) {
        std::vector<ObjectRef> batch;
        if (!module_object_names(std::string(working)+"/cpu-"+m,m,batch,false)) {
            host_log_sync("setup","Incomplete game module: %s",m);
            return -1;
        }
        if (refresh && !strcmp(m, "main")) {
            std::vector<ObjectRef> updates;
            if (!module_object_names(std::string(working) + "/cpu-physics-v1", m, updates, false, true) ||
                !barrel_setup::use_physics_objects(batch, updates)) {
                host_log_sync("setup","Physics update inventory does not match the installed main module");
                return -2;
            }
            host_log_sync("setup","Physics update: %zu optimized objects, %zu original objects reused",
                          updates.size(), batch.size() - updates.size());
        }
        for (auto &item : batch) paths.push_back(std::move(item));
    }
    barrel_setup::LinkObjects objects;
    host_log_sync("setup","Reserving input storage for %zu compiled objects",paths.size());
    if (!objects.prepare(paths)) {
        host_log_sync("setup","Input reservation failed before linking, errno %d",errno);
        return -5;
    }
    host_log_sync("setup","Loading %zu compiled objects, %zu CPU blocks ready",paths.size(),objects.count());
    const char *image="/br/guest.elf";
    std::vector<const char *> flags={"-m","elf_x86_64","-shared","-z","max-page-size=0x4000","-z","notext",
                    "--eh-frame-hdr","--threads=1","--unresolved-symbols=ignore-all","-o",image};
    for (auto a:guest_wraps) flags.push_back(a);
    lld_mem_clear();
    for (const auto &o:support_objects) {
        lld_mem_input(o.path,o.data,o.length);
        if (strcmp(o.path,"/br/builtins.a")!=0) flags.push_back(o.path);
    }
    std::vector<std::string> arguments;
    arguments.reserve(paths.size());
    for (size_t i=0;i<paths.size();++i) {
        if (i && i%512==0)
            host_log_sync("setup","Object read %zu/%zu, %zu MiB in %zu blocks",
                          i,paths.size(),objects.bytes()>>20,objects.count());
        if ((i%32)==0 && !barrel_setup_cpu_progress("Reading compiled objects",i,paths.size())) {
            lld_mem_clear();return -1;
        }
        size_t length=0;
        const auto *data=objects.read_object(paths[i].path,paths[i].bytes,length);
        if (!data) {
            host_log_sync("setup","Object read failed at %zu/%zu, errno %d", i+1,paths.size(),errno);
            lld_mem_clear();return -2;
        }
        arguments.push_back("/br/object_"+std::to_string(i)+".o");
        lld_mem_input(arguments.back().c_str(),data,length);
        flags.push_back(arguments.back().c_str());
    }
    host_log_sync("setup","Object read %zu/%zu, %zu MiB in %zu blocks",
                  paths.size(),paths.size(),objects.bytes()>>20,objects.count());
    flags.push_back("/br/builtins.a");
    lld_mem_output(image);
    if (!barrel_setup_cpu_progress("Linking the game",0,1)) { lld_mem_clear();return -1; }
    host_log_sync("setup","Linking %zu console-generated objects into guest.elf",paths.size());
    char *diag=nullptr;int rc=lld_link(flags.data(),int(flags.size()),&diag);
    if (diag) {
        if (rc || *diag) host_log_sync("setup","Final linker: %.220s",diag);
        free(diag);
    }
    size_t bytes=0;
    auto *raw=static_cast<unsigned char*>(lld_take_output(image,&bytes));
    lld_mem_clear();
    objects.clear();
    std::unique_ptr<void,decltype(&free)> owned(raw,free);
    if (rc || !valid_game_elf(raw,bytes)) return -3;
    const std::string tmp=std::string(output)+".part";
    int fd=open(tmp.c_str(),O_WRONLY|O_TRUNC|O_CREAT|O_NOFOLLOW,0600);
    if (fd<0) return -4;
    size_t pos=0, log_at=0;
    bool cancelled=false;
    while (pos<bytes) {
        if (!barrel_setup_cpu_progress("Writing linked game",pos,bytes)) {cancelled=true;break;}
        if (pos>=log_at) {
            host_log_sync("setup","Linked game write %zu/%zu MiB",pos>>20,bytes>>20);
            log_at=pos+(128u<<20);
        }
        size_t chunk=std::min(bytes-pos,size_t(2u<<20));
        ssize_t n=write(fd,raw+pos,chunk);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) break;
        pos+=static_cast<size_t>(n);
    }
    bool ok=pos==bytes && !cancelled && fsync(fd)==0;
    if (close(fd)!=0) ok=false;
    if (!ok || rename(tmp.c_str(),output)!=0) return -4;
    if (refresh || fresh_main) {
        if (!physics_marker(working, true))
            host_log_sync("setup", "Could not record the completed physics update");
    } else {
        unlink((std::string(working) + "/physics-v1.ready").c_str());
    }
    host_log_sync("setup","Validated and wrote the linked game: %zu bytes",bytes);
    return 0;
}
