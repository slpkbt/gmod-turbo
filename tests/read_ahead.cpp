#include "../src/read_ahead.h"
#include <cassert>
#include <cstdio>
#include <set>

int main(int argc,char** argv) {
    using namespace ahead;
    Reader reader;
    auto yes=[] {return true;};
    assert(!reader.read(L"missing_file.invalid",0,123,yes));
    assert(reader.read(L"tests/read_ahead.cpp",5,11,yes)==11);
    assert(!reader.read(L"tests/read_ahead.cpp",4*MiB,5,yes));
    assert(!reader.prefetch(L"missing_file.invalid",0,4*MiB,yes));
    assert(!reader.prefetch(L"tests/read_ahead.cpp",0,MiB,[]{return false;}));
    assert(reader.prefetch(L"tests/read_ahead.cpp",5,11,yes)==11);
    assert(reader.prefetch(L"tests/read_ahead.cpp",0,MiB,yes)==reader.read(L"tests/read_ahead.cpp",0,MiB,yes));
    assert(!reader.prefetch(L"tests/read_ahead.cpp",4*MiB,MiB,yes));
    Directory budget{L"",125,1};
    warmDirectory(reader,L"tests",budget,yes);
    assert(!budget.bytes && !budget.files);
    Directory stopped{L"",MiB,5};
    warmDirectory(reader,L"tests",stopped,[]{return false;});
    assert(stopped.bytes==MiB && stopped.files==5);
    assert(bootPlan(L"no_game_here").empty());
    assert(wardrobeBudget(2048*MiB-1)==0);
    assert(wardrobeBudget(3500*MiB)==32*MiB);
    assert(wardrobeBudget(4096*MiB)==192*MiB);
    std::atomic<unsigned> ticket{0};
    bool open=true;
    localQueue(ticket,[&]{return open;},[&]{open=false;},[](unsigned){assert(false);});
    assert(!open && ticket==1);
    ticket=0;
    std::atomic<unsigned> mask{0};
    workers(3,[&]{
        localQueue(ticket,yes,[&]{assert(!(mask.fetch_or(1)&1));},[&](unsigned i){
            const auto bit=2u<<i;
            assert(!(mask.fetch_or(bit)&bit));
        });
    });
    assert(mask==((2u<<std::size(localAssets))-1));
    if (argc!=2) return 0;
    std::wstring root;
    for (const char* p=argv[1];*p;++p) root+=wchar_t(*p);
    assert(wardrobeName(L"12345.dat") && !wardrobeName(L"../12.dat") && !wardrobeName(L"12345.txt"));
    assert(!warmWardrobe(reader,root,[]{return false;}));
    assert(!warmWardrobe(reader,root,yes,0));
    auto small=warmWardrobe(reader,root,yes,32*MiB);
    assert(small<=32*MiB);
    printf("limited wardrobe %llu bytes\n",small);
    auto total=warmWardrobe(reader,root,yes);
    assert(total<=192*MiB);
    printf("wardrobe %llu bytes\n",total);
    auto plan=bootPlan(root);
    std::set<std::wstring> games;
    uint64_t prev=0,sum=0;
    for (auto& job:plan) {
        assert(job.offset>=prev && job.bytes && job.bytes<=8*MiB);
        if (job.path.find(L"\\garrysmod\\bin\\win64\\")!=std::wstring::npos) games.insert(job.path);
        prev=job.offset;
        sum+=job.bytes;
    }
    assert(games.size()==5);
    int calls=0;
    assert(reader.read(root+L"\\bin\\win64\\libcef.dll",0,8*MiB,[&]{return ++calls<=2;})==chunk);
    std::atomic<unsigned> next{0};
    std::atomic<uint64_t> bytes{0};
    uint64_t start=GetTickCount64();
    auto n=workers(6,[&]{
        Reader input;
        for (;;) {
            unsigned i=next++;
            if (i>=plan.size()) return;
            auto& j=plan[i];
            bytes+=input.prefetch(j.path,j.offset,j.bytes,yes);
        }
    });
    assert(bytes.load()==sum);
    printf("boot requested %llu bytes %zu jobs %u threads in %llu ms\n",sum,plan.size(),n,GetTickCount64()-start);
    next=0;
    bytes=0;
    start=GetTickCount64();
    n=workers(3,[&]{
        Reader input;
        for (;;) {
            unsigned i=next++;
            if (i>=std::size(localAssets)) return;
            auto d=localAssets[i];
            warmDirectory(input,root+d.path,d,yes);
            bytes+=localAssets[i].bytes-d.bytes;
        }
    });
    assert(bytes.load()<=272*MiB);
    printf("local %llu bytes %u threads in %llu ms\n",bytes.load(),n,GetTickCount64()-start);
}
