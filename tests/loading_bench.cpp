// Compile with -I <src> so both versions run exactly the same fixture.
// This is a local microbenchmark. No Steam, HTTP, engine hooks or game files.
#include "filesystem_turbo.cpp"
#include "fastdl_turbo.cpp"
#include "prewarm_plan.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <cstdlib>

namespace fs=std::filesystem;
TurboConfig g_cfg;
TurboStats g_stats;
wchar_t g_moduleDir[MAX_PATH]{};
void TurboLog(const char*,...) {}
static std::atomic<bool> joined{false};
bool EnginePatch_ClientActive() { return joined.load(std::memory_order_relaxed); }
bool FastJoin_IsInProgress() { return false; }
static unsigned probes;
static bool absent(void*, const char*, const char*) {++probes; return false;}
static void require(bool test) { if (!test) std::abort(); }

template<class Task>
void measure(const char* name,unsigned rounds,Task run) {
    const auto expected=run();
    uint64_t signature=0;
    auto t=std::chrono::steady_clock::now();
    for(unsigned i=0;i<rounds;++i) signature+=run();
    auto dt=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-t).count();
    require(signature==rounds*expected);
    std::printf("%s,%u,%.3f,%llu\n",name,rounds,dt/rounds,(unsigned long long)expected);
}

int main() {
    std::string tree;
    std::unordered_set<std::string> wanted;
    auto token=[&](std::string s){tree+=s;tree+='\0';};
    for(auto ext:{"vmt","vtf","mdl","png"}) {
        token(ext);
        for (int folder=0;folder<128;++folder) {
            auto dir="materials/models/test"+std::to_string(folder);
            token(dir);
            for(int i=0;i<128;++i) {
                auto leaf="tex_"+std::to_string(i);
                token(leaf);
                char entry[18]{};
                entry[6]=2;
                entry[8]=char(i);
                entry[12]=11;
                entry[16]=entry[17]=char(255);
                tree.append(entry,sizeof(entry));
                if (folder%16==0 && i%16==0) wanted.insert(dir+"/"+leaf+"."+ext);
            }
            token("");
        }
        token("");
    }
    token("");
    measure("vpk_tree_65536",12,[&]{
        std::vector<boot4::Part> parts;
        require(boot4::parseTree(tree,wanted,parts) && parts.size()==256);
        uint64_t sum=0;
        for (auto p:parts) sum+=p.start+p.end+p.index;
        return sum;
    });

    auto dir=fs::absolute("dist/loading/fixture");
    auto root=dir.wstring();
    fs::create_directories(dir/"garrysmod/materials/models/test");
    std::vector<std::string> names;
    {
        std::ofstream out(fs::path(boot4::manifest(root)),std::ios::binary);
        for(unsigned i=0;i<512;++i) {
            names.emplace_back("materials/models/test/sprite_"+std::to_string(i)+".vmt");
            out<<names.back()<<'\n';
        }
        require(bool(out));
    }
    measure("manifest_512_missing",6,[&]{
        boot4::Plan p(root);
        p.load(root);
        require(p.jobs.empty() && p.packed.size()==512);
        return p.packed.size();
    });
    measure("notes_64k_duplicate",3,[&]{
        boot4::recording=true;
        for (unsigned round=0;round<256;++round)
            for (unsigned i=0;i<256;++i) boot4::note(names[i].c_str());
        boot4::finish();
        require(boot4::order.size()==256);
        return boot4::order.size();
    });
    measure("notes_64k_saturated",3,[&]{
        boot4::recording=true;
        for (unsigned round=0;round<128;++round)
            for (const auto& s:names) boot4::note(s.c_str());
        boot4::finish();
        require(boot4::order.size()==512);
        return boot4::order.size();
    });
    g_origFileExists=absent;
    g_cfg.enable_filesystem_cache=true;
    for(bool client:{false,true}) {
        joined=client;
        measure(client?"fs_active_bypass_64k":"fs_menu_64k",4,[&]{
            FileSystemTurbo_Invalidate();
            probes=0;
            for (unsigned round=0;round<128;++round)
                for (const auto& s:names) require(!Hook_FileExists(nullptr,s.c_str(),"GAME"));
            require(client?probes==65536:probes>=512 && probes<8192);
            return uint64_t(probes);
        });
    }

    std::vector<prewarm::Priority> priorities(256);
    std::vector<uint64_t> sizes(256,512*ahead::MiB);
    for (unsigned i=0;i<256;++i) {
        auto& p=priorities[i];
        p.valid=true;
        for (unsigned j=0;j<64;++j) p.scores[j]=(i*17+j*13)%91;
    }
    measure("early_dense_256",24,[&] {
        auto work=prewarm::earlyAssets(priorities,sizes,704*ahead::MiB,4*ahead::MiB);
        uint64_t sum=0;
        for(auto r:work) sum=33*sum+r.index+r.offset+r.bytes;
        return sum;
    });
    for (size_t i=0;i<sizes.size();++i) sizes[i]=(1+(i*3)%40)*ahead::MiB;
    measure("early_mixed_256",100,[&] {
        auto work=prewarm::earlyAssets(priorities,sizes,192*ahead::MiB,4*ahead::MiB);
        uint64_t sum=0;
        for(auto r:work) sum=33*sum+r.index+r.offset+r.bytes;
        return sum;
    });
    std::vector<uint8_t> header{'G','M','A','D',3};
    header.resize(29);
    for (unsigned i=1;i<=4096;++i) {
        auto add=[&](unsigned n){for (unsigned j=0;j<4;++j) header.push_back(uint8_t(n>>(8*j)));};
        add(i);
        auto& name=names[i%names.size()];
        header.insert(header.end(),name.begin(),name.end());
        header.push_back(0);
        add(65536); add(0); add(0);
    }
    header.resize(header.size()+4);
    measure("gma_index_4096",192,[&]{
        auto h=prewarm::inspect(header.data(),header.size(),512*ahead::MiB,4*ahead::MiB);
        require(h.valid);
        uint64_t sum=0;
        for(auto score:h.scores) sum=33*sum+score;
        return sum;
    });
    auto path=(dir/"garrysmod/materials/models/test/sample.vtf").wstring();
    measure("fastdl_dirs_existing_256",4,[&]{
        for (unsigned i=0;i<256;++i) EnsureParentDirsW(path);
        return uint64_t(fs::is_directory(dir/"garrysmod/materials/models/test"));
    });
    return 0;
}
