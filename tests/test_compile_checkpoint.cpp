#include "compile_checkpoint.hpp"
#include "compile_jobs.hpp"
#include <atomic>
#include <cassert>
#include <chrono>
#include <fstream>
#include <thread>
#include <vector>

using namespace barrel_setup;

struct Build {
    CompileCheckpoint checkpoint;
    std::atomic<unsigned> compiled{0};
};

static int build(size_t index, const std::string &path, const char *src, size_t length,
                 size_t &bytes, void *opaque) {
    auto &state = *static_cast<Build *>(opaque);
    assert(length == 1 && src[0] == 'x');
    if (!(index & 1)) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    std::string contents(65537 + index, char(index + 1));
    std::ofstream(path + ".o", std::ios::binary).write(contents.data(), contents.size());
    bytes = contents.size();
    assert(state.checkpoint.record(index, path, contents.data(), bytes));
    ++state.compiled;
    return 0;
}
static bool tick(size_t, size_t, void *) { return true; }
static std::string unit(const std::string &root, size_t i) {
    return root + "/main_" + std::to_string(i) + "_0000.cpp";
}
static unsigned pass(const std::string &dir, size_t count) {
    Build state;
    std::string version(64, 'a');
    assert(state.checkpoint.begin(dir,version.c_str(),"input",5));
    CompileStream stream;
    assert(stream.start(4,build,&state) == 4);
    for (size_t i=0; i<count; ++i) {
        auto path = unit(dir,i);
        assert(stream.next_slot() == i);
        size_t bytes = state.checkpoint.lookup(i,path);
        if (bytes) assert(!stream.reuse(path,bytes));
        else assert(!stream.submit(path,"x",1,tick));
    }
    assert(!stream.finish(tick));
    assert(stream.done() == count);
    for (size_t i=0; i<count; ++i) {
        auto &item = stream.results()[i];
        assert(item.bytes == 65537 + i && item.path == unit(dir,i) + ".o");
    }
    return state.compiled.load();
}
int main(int argc, char **argv) {
    assert(argc == 2);
    const std::string dir(argv[1]), recipe(64,'a');
    // Emulate an interruption with the last job still outstanding, no final inventory.
    assert(pass(dir,99) == 99);
    assert(pass(dir,100) == 1);
    assert(pass(dir,100) == 0);
    CompileCheckpoint c;
    assert(c.begin(dir,recipe.c_str(),"input",5));
    assert(c.lookup(1,unit(dir,1)) == 65538);
    assert(!c.lookup(1,unit(dir,2)));
    assert(!c.lookup(2,unit(dir,1)));
    assert(c.begin(dir,recipe.c_str(),"Input",5));
    assert(!c.lookup(1,unit(dir,1)));
    assert(c.begin(dir,std::string(64,'b').c_str(),"input",5));
    assert(!c.lookup(1,unit(dir,1)));
    c.reset();
    std::ofstream(unit(dir,7)+".o",std::ios::binary) << std::string(65544,'z');
    assert(unlink((unit(dir,12)+".o").c_str()) == 0);
    std::ofstream(unit(dir,52)+".o",std::ios::binary) << "incomplete";
    assert(truncate((dir+"/objects.partial-v1").c_str(), 99*72+4) == 0);
    assert(pass(dir,100) == 4);
    assert(pass(dir,100) == 0);
    assert(unlink((dir+"/objects.partial-v1").c_str()) == 0);
    assert(symlink("main_1_0000.cpp.o",(dir+"/objects.partial-v1").c_str()) == 0);
    assert(!c.begin(dir,recipe.c_str(),"input",5));
    assert(!c.lookup(1,unit(dir,1)));
}
