// Clock the real cache hook with fixed input. A cheap stand-in isolates
// Turbo's own CPU costs. No game, graphics device or upload latency.
#include "../src/surface_turbo.cpp"
#include <algorithm>
#include <cassert>
#include <vector>
TurboConfig g_cfg;
TurboStats g_stats;
void TurboLog(const char*, ...) {}
static unsigned misses;
static unsigned long long checksum;
static void measure(void*, uint32_t font, const wchar_t* label, int& wide, int& tall) {
    ++misses;
    wide = label[0] + font;
    tall = 12;
}
template<class Work>
static void timed(const char* kind, unsigned length, int count, Work work) {
    LARGE_INTEGER freq, a, b;
    QueryPerformanceFrequency(&freq);
    std::vector<double> ns;
    ns.reserve(101);
    for (int sample=-8; sample<101; ++sample) {
        if (!sample) misses=0;
        QueryPerformanceCounter(&a);
        unsigned long long total=0;
        for (int i=0; i<count; ++i) total+=work(i);
        QueryPerformanceCounter(&b);
        checksum+=total;
        if (sample>=0) ns.push_back((b.QuadPart-a.QuadPart)*1e9/(freq.QuadPart*count));
    }
    std::sort(ns.begin(), ns.end());
    printf("%s size=%u n=%d p50=%.3fns p95=%.3fns p99=%.3fns misses=%u\n",
           kind, length, count*101, ns[50], ns[95], ns[99], misses);
}
int main() {
    g_cfg.enable_surface_turbo=true;
    g_cfg.preset=TurboPreset::Quality;
    g_origGetTextSize=measure;
    for(unsigned len : {8u,32u,96u,128u,1024u}) {
        std::vector<std::wstring> labels;
        for (unsigned i=0; i<256; ++i) {
            auto& s=labels.emplace_back(len,L'я');
            s[0]=wchar_t(0x410+i%32);
            s[len/2]=wchar_t(0x410+i);
            s[len-1]=wchar_t('0'+i%10);
        }
        timed("label",len,len>128 ? 1024 : 8192,[&](int i) {
            int w,h;
            Hook_GetTextSize(nullptr, 1+i%4, labels[i%256].c_str(), w,h);
            return w+h;
        });
        timed("same",len,len>128 ? 1024 : 8192,[&](int) {
            int w,h;
            Hook_GetTextSize(nullptr, 1, labels[0].c_str(), w,h);
            return w+h;
        });
    }
    g_cfg.preset=TurboPreset::Balanced;
    for (int width : {32,256,512}) {
        std::vector<uint8_t> pixels(4*width*width+1,0xA5);
        for (bool change : {false, true}) {
            timed(change ? "update" : "reuse",width, 1048576/(width*width),[&](int) {
                if (change) ++pixels.back();
                bool skip=ShouldSkipRgbaUpload(5,pixels.data()+1,width,width,0,false,1,false);
                if (!skip) ++misses;
                return skip;
            });
        }
    }
    printf("checksum=%llu\n",checksum);
}
