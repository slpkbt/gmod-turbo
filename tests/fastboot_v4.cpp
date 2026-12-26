#undef NDEBUG
#include "../src/fastboot_v4.h"
#include <cassert>
#include <filesystem>
#include <fstream>
int main() {
    namespace fs=std::filesystem;
    using namespace boot4;
    assert(parallelism(1,20)==6 && parallelism(20,20)==3 && parallelism(95,20)==2);
    assert(parallelism(0,0)==1 && parallelism(0,2)==1);
    for (auto p:{"../resource/a.ttf","resource/../secret.txt","resource/x.dll",
                 "resource/c:/x.ttf","data/foo.txt","resource/a.txt:stream","/lua/a.lua"})
        assert(!valid(p));
    auto root=fs::path("dist")/("turbo-boot-test-"+std::to_string(GetCurrentProcessId()));
    if (!fs::create_directory(root)) return 1;
    fs::create_directories(root/"garrysmod/resource/fonts");
    std::ofstream(root/"garrysmod/resource/fonts/example.ttf")<<"example";
    const auto base=root.wstring();
    // Minimal version 2 tree with a preload byte and an external archive.
    std::string tree("vmt\0materials\0icon\0",19);
    tree+=std::string(18,'\0');
    tree[19+4]=1;
    tree[19+6]=2;
    tree[19+8]=67;
    tree[19+12]=11;
    tree[19+16]=tree[19+17]=char(255);
    tree+='x';
    tree+=std::string(3,'\0');
    const std::unordered_set<std::string> wanted{"materials/icon.vmt"};
    std::vector<Part> parts;
    assert(parseTree(tree,wanted,parts) && parts.size()==1);
    assert(parts[0].index==2 && parts[0].start==67 && parts[0].end==78);
    for (size_t i=0;i<tree.size();++i) {
        parts.clear();
        assert(!parseTree(std::string_view(tree).substr(0,i),wanted,parts));
    }
    uint32_t header[]={0x55aa1234,2,uint32_t(tree.size()),0,0,0,0};
    std::ofstream(root/"test_dir.vpk",std::ios::binary)
        .write(reinterpret_cast<const char*>(header),sizeof(header)).write(tree.data(),tree.size());
    std::ofstream(root/"test_002.vpk",std::ios::binary)<<std::string(100,'a');
    std::vector<ahead::Span> jobs;
    uint64_t budget=8;
    assert(archiveJobs(base+L"/test",wanted,jobs,budget)==1);
    assert(!budget && jobs.size()==1 && jobs.front().offset==67 && jobs.front().bytes==8);
    fs::remove(root/"test_dir.vpk");
    fs::remove(root/"test_002.vpk");
    Plan empty(base);
    empty.load(base);
    assert(empty.jobs.empty());
    note("lua/ignored.lua");
    recording=true;
    note("RESOURCE\\Fonts\\Example.TTF");
    note("resource/fonts/example.ttf");
    note("lua/missing.lua");
    note("resource/../../data/private.txt");
    finish();
    note("lua/late.lua");
    assert(pending && save(base)==2);
    Plan first(base);
    first.load(base);
    first.list("resource/fonts/",L"*.ttf");
    assert(first.jobs.size()==1 && first.jobs[0].bytes==7);
    std::ofstream(fs::path(manifest(base)))<<std::string(800,'x')<<"\n";
    Plan broken(base);
    broken.load(base);
    assert(broken.jobs.empty());
    fs::remove(fs::path(manifest(base)));
    fs::remove(root/"garrysmod/resource/fonts/example.ttf");
    fs::remove(root/"garrysmod/resource/fonts");
    fs::remove(root/"garrysmod/resource");
    fs::remove(root/"garrysmod");
    fs::remove(root);
    puts("FastBoot v4 tests passed");
}
