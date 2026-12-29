#include "link_objects.hpp"
#include <cassert>
#include <cstdio>
#include <sys/resource.h>

int main(int argc, char **argv) {
    assert(argc==2 || argc==3);
    const std::string filename=std::string(argv[1])+"/link-test.o";
    barrel_setup::LinkObjects objects;
    size_t length=1;
    assert(!objects.read_object(filename,0,length) && !length);
    std::vector<unsigned char> payload(4093,0x54);
    std::memcpy(payload.data(),"\177ELF\2\1",6);
    payload[16]=1; payload[17]=0; payload[18]=62; payload[19]=0;
    auto write_file=[&]() {
        FILE *f=fopen(filename.c_str(),"wb");
        assert(f && fwrite(payload.data(),1,payload.size(),f)==payload.size() && !fclose(f));
    };
    write_file();
    assert(!objects.read_object(filename,192,length) && !length);
    payload[16]=3; write_file();
    assert(!objects.read_object(filename,0,length) && !length && !objects.bytes());
    objects.clear(); // Discard scratch space from the malformed-header test.
    payload[16]=1; write_file();
    const std::string alt=filename+".link";
    assert(symlink(filename.c_str(),alt.c_str())==0);
    assert(!objects.read_object(alt,0,length));
    // Exercise the migration from file-backed mappings with a very small
    // descriptor limit. Pointers retained by the linker must stay valid.
    rlimit lim{};
    assert(!getrlimit(RLIMIT_NOFILE,&lim));
    lim.rlim_cur=std::min<rlim_t>(lim.rlim_cur,32);
    assert(!setrlimit(RLIMIT_NOFILE,&lim));
    std::vector<size_t> sizes;
    if (argc==3) {
        FILE *manifest=fopen(argv[2],"r");
        assert(manifest);
        size_t n;
        while (fscanf(manifest,"%zu",&n)==1) { assert(n>=64 && n<16777216); sizes.push_back(n); }
        fclose(manifest);
    } else sizes.assign(8555,payload.size());
    assert(sizes.size()==8555);
    struct Input { size_t bytes; };
    std::vector<Input> manifest;
    for (size_t n : sizes) manifest.push_back({n});
    assert(!objects.prepare(std::vector<Input>{{64},{63}}));
    assert(!objects.prepare(std::vector<Input>{{SIZE_MAX}}));
    assert(objects.prepare(std::vector<Input>{{0}}) && objects.count()==0);
    assert(objects.prepare(manifest) && objects.count()==1);
    assert(!objects.prepare(manifest));
    std::vector<const unsigned char*> retained;
    size_t total=0;
    for (const size_t n : sizes) {
        if (n!=payload.size()) {
            payload.resize(n,0x54);
            write_file();
        }
        const auto *p=objects.read_object(filename,retained.empty()?0:n,length);
        assert(p && length==n && !(reinterpret_cast<uintptr_t>(p)&15));
        assert(!std::memcmp(p,payload.data(),n) && p[n]==0);
        retained.push_back(p);
        total+=n;
    }
    assert(objects.bytes()==total);
    assert(objects.count()==1);
    for (size_t k=0;k<retained.size();++k) {
        auto *p=retained[k];
        assert(!std::memcmp(p,"\177ELF",4) && p[sizes[k]-1]==0x54 && p[sizes[k]]==0);
    }
    printf("Read %zu inputs, %zu bytes, memory blocks: %zu\n",sizes.size(),objects.bytes(),objects.count());
    objects.clear();
    assert(!objects.bytes() && objects.count()==0);
    // Legacy object directories without inventories still grow in blocks.
    assert(objects.prepare(std::vector<Input>{{0}}));
    payload.resize(1024*1024,0x54); write_file();
    for (unsigned i=0;i<20;++i)
        assert(objects.read_object(filename,0,length) && length==payload.size());
    assert(objects.count()==2);
    objects.clear();
    payload.resize(57); write_file();
    assert(!objects.read_object(filename,0,length) && !length);
    return 0;
}
