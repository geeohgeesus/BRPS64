#include "compile_jobs.hpp"
#include "direct_target.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <thread>

using barrel_setup::CompileStream;
struct Trial {
    std::atomic<unsigned> running{0}, peak{0};
    std::thread::id owner = std::this_thread::get_id();
    bool cancel = false;
    std::string error_path;
    bool heavy = false;
};
static int compile(size_t, const std::string &path, const char *source, size_t size, size_t &bytes, void *raw) {
    auto &t = *static_cast<Trial *>(raw);
    unsigned running = ++t.running;
    unsigned peak = t.peak.load();
    while (running > peak && !t.peak.compare_exchange_weak(peak, running)) {}
    assert(size && source[0] == path[0]);
    if (size > (4u<<20)) assert(running == 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(path == "a" ? 15 : 3));
    bytes = 100 + static_cast<unsigned char>(path[0]);
    --t.running;
    return path == t.error_path ? -3 : 0;
}
static bool tick(size_t done, size_t total, void *raw) {
    auto &t = *static_cast<Trial *>(raw);
    assert(std::this_thread::get_id() == t.owner && done <= total);
    return !t.cancel;
}
int main() {
    using barrel_setup::compiler_workers;
    assert(compiler_workers(0,0) == 1);
    assert(compiler_workers(16,1536ull<<20) == 1);
    assert(compiler_workers(3,10ull<<30) == 2);
    assert(compiler_workers(16,(1536ull+2048ull)<<20) == 4);
    assert(compiler_workers(32,15ull<<30) == 12);
    uint32_t target = 0;
    assert(brps64_direct_target(0x94000000,4,0,16,40,&target) && target == 0x80000004);
    assert(brps64_direct_target(0x14000004,4,0,16,40,&target) && target == 20);
    assert(!brps64_direct_target(0x14000000,4,0,16,40,&target));
    assert(brps64_direct_target(0x54ffff80,20,16,32,48,&target) && target == 4);
    assert(!brps64_direct_target(0x55ffff80,20,16,32,48,&target));
    assert(brps64_direct_target(0xb4000100,0,0,8,48,&target) && target == 32);
    assert(brps64_direct_target(0x37000100,0,0,8,48,&target) && target == 32);
    assert(!brps64_direct_target(0x17ffffff,0,0,8,48,&target));
    assert(!brps64_direct_target(0xd61f0000,0,0,8,48,&target));
    Trial t;
    CompileStream pool;
    assert(pool.start(3,compile,&t) == 3);
    for (char c = 'a'; c <= 'g'; ++c) {
        std::string data(c == 'c' ? (4u<<20)+1 : 3, c), name(1,c);
        assert(pool.submit(name,data.data(),data.size(),tick) == 0);
        data[0] = 'x';
    }
    assert(pool.finish(tick) == 0);
    assert(t.peak.load() >= 2 && t.running.load() == 0);
    const auto &results = pool.results();
    assert(results.size() == 7);
    for (size_t i=0; i<results.size(); ++i) {
        char c=static_cast<char>('a'+i);
        assert(results[i].path == std::string(1,c)+".o" && results[i].bytes == 100u+unsigned(c));
    }
    Trial bad; bad.error_path = "b";
    CompileStream errors;
    assert(errors.start(2,compile,&bad) == 2);
    assert(errors.submit("a","a",1,tick) == 0 && errors.submit("b","b",1,tick)==0);
    assert(errors.finish(tick) == -3 && bad.running.load() == 0);
    Trial aborted;
    CompileStream cancel;
    assert(cancel.start(1,compile,&aborted) == 1);
    assert(cancel.submit("a","a",1,tick) == 0);
    aborted.cancel = true;
    assert(cancel.finish(tick) == -1 && aborted.running.load() == 0);
}
