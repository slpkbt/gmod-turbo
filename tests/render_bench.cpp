// Uses production kernels and a file-backed substitute for Source's BSP reader.
#include "../src/render_turbo.cpp"
#include <cassert>
TurboConfig g_cfg;
TurboStats g_stats;
WorkshopHudState g_hud;
void TurboLog(const char*, ...) {}
bool FastJoin_IsInProgress() { return false; }
void FastJoin_OnFirstWorldFrame() {}
DWORD_PTR EnginePatch_GetHiZWorkerMask() { return 0; }
uint32_t EnginePatch_GetHiZWorkerCount() { return 4; }
bool EnginePatch_HasAVX2() {
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0), "c"(0));
    if (eax < 7) return false;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
    if (!(ecx & (1u << 12))) return false;
    if ((ecx & ((1u << 27) | (1u << 28))) != ((1u << 27) | (1u << 28))) return false;
    uint32_t xcr0Lo = 0, xcr0Hi = 0;
    __asm__ volatile("xgetbv" : "=a"(xcr0Lo), "=d"(xcr0Hi) : "c"(0));
    if ((xcr0Lo & 0x6u) != 0x6u) return false;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7), "c"(0));
    return (ebx & (1u << 5)) != 0;
}
static int readFile(void*, void* out, int size, void* f) { return int(fread(out,1,size,(FILE*)f)); }
static void* openFile(void*, const char* name, const char*, const char*) { return fopen(name,"rb"); }
static void closeFile(void*,void* f) { fclose((FILE*)f); }
static void seekFile(void*,void* f,int pos,int mode) { fseek((FILE*)f,pos,mode); }

static VMatrix view(int i) {
    float a = i * .035f, s = sinf(a), c = cosf(a);
    return {{{-s,c,0,0},{0,0,1.6f,-180},{0,0,1,0},{c,s,0,200}}};
}
int main(int argc, char** argv) {
    frame::Benchmark ab;
    ab.advance(false);
    assert(frame::experiment == -1);
    for(int mode:{0,1,1,0,1,0,0,1,-1,-1}) {
        ab.advance(true);
        assert(frame::experiment == mode);
    }
    frame::Distribution d;
    assert(d.summarize(5)==5 && d.percentile(95)==0);
    d.ms.assign(3960,2.0);
    d.ms.insert(d.ms.end(),40,10.0);
    assert(d.summarize(0)==100 && d.percentile(99)==2 && d.percentile(100)==10);
    void* vt[]{(void*)readFile,nullptr,(void*)openFile,(void*)closeFile,(void*)seekFile};
    void* fs[]{nullptr,vt};
    g_pFileSystem = fs;
    g_hiz.w=256; g_hiz.h=144; g_hiz.mipW=64; g_hiz.mipH=36; g_hiz.maxTris=4096;
    g_hiz.useAVX2=EnginePatch_HasAVX2() && (argc < 4 || strcmp(argv[3], "sse") != 0);
    assert(!LoadBspOccluders(nullptr));
    if (argc < 2 || !LoadBspOccluders(argv[1])) return 2;
    unsigned workers = argc > 2 ? unsigned(atoi(argv[2])) : 4;
    if (workers>4) return 3;
    // Optional inter-frame delay, worker mask and caller mask for testing
    // wakeup cost separately from throughput with a warm pool.
    const int delayUs = argc > 4 ? atoi(argv[4]) : 0;
    const auto mask = argc > 5 ? strtoull(argv[5],nullptr,16) : 0;
    const auto callerMask = argc > 6 ? strtoull(argv[6],nullptr,16) : 0;
    if (callerMask && !SetThreadAffinityMask(GetCurrentThread(),callerMask)) return 4;
    HANDLE timer = delayUs > 0 ? CreateWaitableTimerExW(nullptr,nullptr,2,TIMER_ALL_ACCESS) : nullptr;
    if (delayUs > 0 && !timer) return 5;
    const int iterations = timer ? 360 : 1800;
    g_jobPool.Start(workers,mask);
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    frame::enabled=true;
    ProjectionPolicy policy;
    for (int i=0;i<32;i++) policy.record(policy.choose(),policy.choose()?110:100);
    assert(!policy.choose());
    for (int i=32;i<512;i++) policy.record(false,100);
    for (int i=0;i<32;i++) policy.record(policy.choose(),policy.choose()?55:100);
    assert(policy.choose());
    for (int i=0; i<3; ++i) policy.record(true,300);
    assert(!policy.choose());
    for(int i=0;i<180;i++) {
        auto mat=view(i);
        frame::parallel=0;
        g_hiz.hasRasterMat=false;
        RasterizeHiZFrame(mat);
        auto depth=std::vector<float>(std::begin(g_hiz.invW),std::end(g_hiz.invW));
        auto mip=std::vector<float>(std::begin(g_hiz.mipMin),std::end(g_hiz.mipMin));
        frame::parallel=2;
        g_hiz.hasRasterMat=false;
        RasterizeHiZFrame(mat);
        assert(!memcmp(depth.data(),g_hiz.invW,sizeof(g_hiz.invW)));
        assert(!memcmp(mip.data(),g_hiz.mipMin,sizeof(g_hiz.mipMin)));
        assert(g_projectedCount==workers+1);
        auto before=frame::parallelFrames.load();
        RasterizeHiZFrame(mat);
        assert(frame::parallelFrames.load()==before);
    }
    for (size_t n : {0u, 1u, 1024u, 1031u, 4096u}) {
        const auto caller=GetCurrentThreadId();
        auto snapshot=[&](size_t lo, size_t hi) {
            assert(GetCurrentThreadId()==caller);
            for(size_t i=lo;i<hi;i++) {
                float x=float(i)*3;
                g_spWork[i]={{x,30,0},{-4,-4,-4},{4,4,4},i%9?x*x:-1.0f};
            }
        };
        for (bool depth : {false,true}) {
            g_spJobDoHiZ=depth;
            g_jobPool.PrepareProps(n,false,snapshot);
            auto orig=g_spKeep;
            for(int repeat=0;repeat<50;repeat++) {
                std::fill(g_spKeep.begin(),g_spKeep.end(),255);
                g_jobPool.PrepareProps(n,true,snapshot);
                assert(orig==g_spKeep);
            }
        }
    }
    for (int mode : {0,2,1}) {
        frame::parallel=mode;
        frame::parallelFrames=0;
        frame::bandFrames=0;
        for(auto& t : frame::totals) t=0;
        d.ms.clear();
        size_t active=0;
        for (int i=0;i<iterations;++i) {
            if (timer) {
                LARGE_INTEGER period;
                period.QuadPart = -10LL * delayUs;
                assert(SetWaitableTimer(timer,&period,0,nullptr,nullptr,FALSE));
                assert(WaitForSingleObject(timer,2000)==WAIT_OBJECT_0);
            }
            auto mat = view(i%180);
            auto start=frame::now();
            RasterizeHiZFrame(mat);
            d.ms.push_back((frame::now()-start)*1000.0/freq.QuadPart);
            assert(g_hiz.frameValid);
            if(i<180) for (float z:g_hiz.invW) active+=z>0;
        }
        assert(active>0);
        d.summarize(0);
        printf("tris=%zu workers=%u avx=%d pixels=%zu p50=%.2fus p95=%.2fus project=%.2fus join=%.2fus\n",
            g_hiz.tris.size(),workers,g_hiz.useAVX2,active,d.percentile(50)*1000,d.percentile(95)*1000,
            frame::totals[frame::Project].load()*1e6/freq.QuadPart/iterations,
            frame::totals[frame::Join].load()*1e6/freq.QuadPart/iterations);
        printf("mode=%d parallel frames=%u bands=%u\n",mode,frame::parallelFrames.load(),frame::bandFrames.load());
    }
    if (timer) CloseHandle(timer);
    g_jobPool.Shutdown();
}
