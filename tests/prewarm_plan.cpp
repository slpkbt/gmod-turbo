#include "../src/prewarm_plan.h"
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
int main(int argc,char** argv) {
    using namespace prewarm;
    assert(plan({},MiB).empty());
    assert(plan({0,0},MiB).empty());
    assert(plan({MiB},0).empty());
    std::vector<uint64_t> sizes(66,900*MiB);
    sizes[3]=333;
    sizes[14]=0;
    sizes[65]=MiB;
    for(auto limit:{256*MiB,2048*MiB,65536*MiB}) {
        auto ranges=plan(sizes,limit);
        std::vector<uint64_t> read(sizes.size());
        uint64_t sum=0;
        for(auto r:ranges) {
            assert(r.index<sizes.size() && r.bytes && r.offset==read[r.index]);
            if(r.offset) assert(read.back()==MiB);
            read[r.index]+=r.bytes;
            assert(read[r.index]<=sizes[r.index] && read[r.index]<=512*MiB);
            sum+=r.bytes;
        }
        assert(sum==std::min<uint64_t>(limit,63*512*MiB+333+MiB));
    }

    std::vector<uint8_t> header{'G','M','A','D',3};
    header.resize(29);
    auto add=[&](uint64_t v,unsigned n){while(n--){header.push_back(uint8_t(v)); v>>=8;}};
    auto entry=[&](unsigned id,const char* path,uint64_t size) {
        add(id,4);
        do {header.push_back(*path);} while(*path++);
        add(size,8);add(0,4);
    };
    entry(1,"sound/long.wav",80*MiB);
    entry(2,"materials/hud.png",8*MiB);
    entry(3,"models/player.mdl",MiB);
    add(0,4);
    for(size_t n=0;n<header.size();++n) assert(!inspect(header.data(),n,100*MiB,4*MiB).valid);
    assert(!inspect(header.data(),header.size(),40*MiB,4*MiB).valid);
    auto hint=inspect(header.data(),header.size(),100*MiB,4*MiB);
    assert(hint.valid && hint.scores[9]==4 && hint.scores[10]==1);
    auto jobs=plan({100*MiB},36*MiB);
    assert(prioritize(jobs,{100*MiB},{hint})==2);
    assert(jobs[3].offset==76*MiB && jobs[4].offset==84*MiB);
    assert(!prioritize(jobs=plan({100*MiB},36*MiB),{100*MiB},{{}}));
    Priority cold{},hot{},map{};
    cold.valid=hot.valid=map.valid=true;
    cold.scores[0]=3;
    hot.scores[1]=200;
    map.scores[1]=999;
    map.mapBytes=MiB;
    const auto prefix=256*1024;
    assert(earlyAssets({hot},{16*MiB},0).empty());
    assert(earlyAssets({map,{}},{20*MiB,8*MiB},32*MiB).empty());
    auto early=earlyAssets({cold,hot,map},{10*MiB,11*MiB,20*MiB},4*MiB);
    assert(early.size()==2 && early[0].index==1 && early[0].offset==prefix+8*MiB);
    assert(early[0].bytes==3*MiB-prefix && early[1].bytes==MiB+prefix);
    auto ordered=plan({21*MiB},21*MiB);
    firstAssets(ordered,1,{hot},4*MiB);
    assert(ordered[0].offset==0 && ordered[1].offset==12*MiB && ordered[2].offset==4*MiB);
    WarmBlock b{3,20*MiB,4*MiB,6*MiB};
    assert(b.covers(3,20*MiB,{0,4*MiB,6*MiB}));
    assert(!b.covers(4,20*MiB,{0,4*MiB,6*MiB}));
    assert(!b.covers(3,21*MiB,{0,4*MiB,6*MiB}));
    assert(!b.covers(3,20*MiB,{0,4*MiB,8*MiB}));
    assert(!b.covers(3,20*MiB,{0,12*MiB,6*MiB}));
    assert(earlyBudget(3000*MiB,0)==0 && earlyBudget(8192*MiB,MiB)==513*MiB);
    auto aligned=earlyAssets({hot},{21*MiB},8*MiB,4*MiB);
    assert(aligned.size()==1 && aligned[0].offset==12*MiB && aligned[0].bytes==8*MiB);
    if(argc==2) {
        unsigned valid=0, changed=0, checked=0;
        std::vector<uint8_t> buf(512*1024);
        for(auto& file:std::filesystem::directory_iterator(argv[1])) {
            if(file.path().extension()!=".gma" || file.file_size()<48*MiB) continue;
            uint64_t size=file.file_size();
            std::ifstream f(file.path(),std::ios::binary);
            f.read(reinterpret_cast<char*>(buf.data()),buf.size());
            auto h=inspect(buf.data(),f.gcount(),size,4*MiB);
            ++checked;
            valid+=h.valid;
            auto work=plan({size},36*MiB);
            changed+=prioritize(work,{size},{h});
            uint64_t sum=0;
            for(auto a:work) {
                assert(a.offset+a.bytes<=size);
                for(auto b:work) if(a.offset<b.offset) assert(a.offset+a.bytes<=b.offset);
                sum+=a.bytes;
            }
            assert(sum==36*MiB);
        }
        printf("large archives %u valid %u redirected %u\n",checked,valid,changed);
    }
}
