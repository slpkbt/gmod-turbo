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
    frame::Distribution d;
    assert(d.summarize(5)==5 && d.percentile(95)==0);
    d.ms.assign(3960,2.0);
    d.ms.insert(d.ms.end(),40,10.0);
    assert(d.summarize(0)==100 && d.percentile(99)==2 && d.percentile(100)==10);
    void* vt[]{(void*)readFile,nullptr,(void*)openFile,(void*)closeFile,(void*)seekFile};
    void* fs[]{nullptr,vt};
    g_pFileSystem = fs;
    g_hiz.w=256; g_hiz.h=144; g_hiz.mipW=64; g_hiz.mipH=36; g_hiz.maxTris=4096;
    g_hiz.useAVX2=EnginePatch_HasAVX2() && argc < 4;
    assert(!LoadBspOccluders(nullptr));
    if (argc < 2 || !LoadBspOccluders(argv[1])) return 2;
    unsigned workers = argc > 2 ? unsigned(atoi(argv[2])) : 4;
    if (workers>4) return 3;
    g_jobPool.Start(workers,0);
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    frame::enabled=true;
    d.ms.clear();
    size_t active=0;
    for (int i=0;i<1800;++i) {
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
        frame::totals[frame::Project].load()*1e6/freq.QuadPart/1800,
        frame::totals[frame::Join].load()*1e6/freq.QuadPart/1800);
    g_jobPool.Shutdown();
}
