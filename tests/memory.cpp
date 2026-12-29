#include "../src/mem_turbo.cpp"
#include "../src/process_storage.h"
#include <cassert>
#include <thread>
#include <vector>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <malloc.h>
TurboStats g_stats;
TurboConfig g_cfg;
void TurboLog(const char*,...) {}
static ProcessStorage<std::vector<std::thread>> workers;
static std::atomic<unsigned> fallback{};
static void* original(void*, size_t n) { ++fallback; return n==SIZE_MAX ? nullptr : std::malloc(n); }
int main(int argc,char**) {
    g_origAlloc=original;
    g_origFree=[](void*,void* p){std::free(p);};
    g_origGetSize=[](void*,void* p){return _msize(p);};
    g_origRealloc=[](void*,void* p,size_t n){return std::realloc(p,n);};
    g_arenaBase=uintptr_t(VirtualAlloc(nullptr,kArenaBytes,MEM_RESERVE,PAGE_NOACCESS));
    assert(g_arenaBase);
    g_arenaEnd=g_arenaBase+kArenaBytes;
    auto prior=Hook_MemAlloc(nullptr,16);
    assert(!IsArenaPtr(prior));
    g_memActive.store(true);
    Hook_MemFree(nullptr,Hook_MemRealloc(nullptr,prior,100));
    for(size_t n=0;n<=8193;++n) {
        auto p=Hook_MemAlloc(nullptr,n);
        assert(p && !(uintptr_t(p)&15) && IsArenaPtr(p)==(n<=8192));
        assert(Hook_MemGetSize(nullptr,p)>=n);
        Hook_MemFree(nullptr,p);
    }
    auto& pool=workers.get();
    constexpr unsigned N=8, width=97;
    void* transfer[N][width]{};
    using Clock=std::chrono::steady_clock;
    auto start=Clock::now();
    for(unsigned tid=0;tid<N;++tid) pool.emplace_back([&,tid]{
        for(unsigned i=0;i<80000;++i) {
            auto size=(i*611+tid*127)%8192+1;
            auto* p=static_cast<unsigned char*>(Hook_MemAlloc(nullptr,size));
            assert(p);
            p[0]=static_cast<unsigned char>(i);
            if(i%7==0) {
                p=static_cast<unsigned char*>(Hook_MemRealloc(nullptr,p,size*2));
                assert(p && p[0]==static_cast<unsigned char>(i));
            }
            if(i<width) transfer[tid][i]=p;
            else Hook_MemFree(nullptr,p);
        }
    });
    for(auto& worker:pool) worker.join();
    pool.clear();
    auto elapsed=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
    for(auto& row:transfer) for(unsigned i=0;i<width;++i) {
        assert(static_cast<unsigned char*>(row[i])[0]==i);
        Hook_MemFree(nullptr,row[i]);
    }
    auto p=Hook_MemAlloc(nullptr,64);
    assert(!Hook_MemRealloc(nullptr,p,SIZE_MAX) && Hook_MemGetSize(nullptr,p)==64);
    auto pages=g_nextPage.exchange(kMaxPages);
    assert(!CommitNewSlab(1) && g_nextPage==kMaxPages);
    std::vector<void*> blocks;
    for(unsigned i=0;i<pages*8+1;++i) blocks.push_back(Hook_MemAlloc(nullptr,8192));
    assert(!IsArenaPtr(blocks.back()));
    for(auto b:blocks) Hook_MemFree(nullptr,b);
    MemTurbo_Shutdown();
    Hook_MemFree(nullptr,p);
    auto q=Hook_MemAlloc(nullptr,4);
    assert(!IsArenaPtr(q));
    Hook_MemFree(nullptr,q);
    printf("threads=8 operations=640000 pages=%u elapsed_ms=%.3f fallback=%u\n",pages,elapsed,fallback.load());
    // Completed but deliberately unjoined, simulates a missing host callback.
    if (argc==2) pool.emplace_back([]{});
}
