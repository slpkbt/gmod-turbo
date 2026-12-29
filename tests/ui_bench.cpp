// CPU-only UI cost, with the same 6.3.0 source archive as the release baseline.
#ifdef TURBO_UI_LEGACY
#include <turbo_menu.cpp>
TurboConfig g_cfg;
void TurboSaveConfig() {}
#else
#include "../src/turbo_menu.cpp"
wchar_t g_moduleDir[MAX_PATH]{};
void TurboLog(const char*,...) {}
#endif
#include <array>
#include <vector>
#include <algorithm>
#include <cstdlib>

TurboStats g_stats;
void EnginePatch_RequestApplyCVars() {}

static long long counterTick() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}
static double frequency;

template<class F>
void measure(const char* name,int n,F action) {
    std::vector<double> elapsed(n);
    for(int i=0;i<10;i++)action(i);
    double total=0;
    for(int i=0;i<n;i++) {
        auto a=counterTick();
        action(i);
        elapsed[i]=1.0e6*(counterTick()-a)/frequency;
        total+=elapsed[i];
    }
    std::sort(elapsed.begin(),elapsed.end());
    std::printf("%s,%d,%.4f,%.4f,%.4f\n",name,n,total/n,elapsed[n/2],elapsed[95*n/100]);
}

// A function pointer keeps the same external call boundary in both builds.
static void (*volatile menuEntry)(void*,HWND)=TurboMenu_Render;
int main() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    frequency=double(f.QuadPart);
    g_stats.last_avg_fps=142;
    g_stats.last_low1_fps=98;
#ifdef TURBO_UI_LEGACY
    measure("v63_4M_closed",9,[](int){
        for(int i=0;i<4000000;i++)menuEntry(reinterpret_cast<void*>(1),nullptr);
    });
    g_menu.canvas.InitGdi();
    measure("v63_full_paint",200,[](int i){
        g_menu.selectedIdx=i%29;g_menu.Paint(250*i);
    });
    g_menu.Shutdown();
#else
    wchar_t temp[MAX_PATH]{};
    swprintf(temp,MAX_PATH,L"dist/ui/bench-%lu-%llu",GetCurrentProcessId(),GetTickCount64());
    if(!CreateDirectoryW(temp,nullptr) || !GetFullPathNameW(temp,MAX_PATH,g_moduleDir,nullptr) ||
       !TurboReloadConfig()) return 1;
    measure("v7_4M_closed",9,[](int){
        for(int i=0;i<4000000;i++)menuEntry(reinterpret_cast<void*>(1),nullptr);
    });
    ui::Canvas canvas;
    ui::History history;
    ui::Controls controls;
    for(int i=0;i<100;i++)history.append(7.f+float(i%4));
    for(float scale:{1.f,2.f}) {
        if(!canvas.init(scale))return 2;
        controls.go(ui::Overview);
        measure(scale==1?"v7_overview_1080":"v7_overview_2160",200,[&](int i) {
            controls.hover=i%4;
            ui::View{canvas,controls,history,g_cfg,false}.paint();
        });
        controls.go(ui::Graphics);
        measure(scale==1?"v7_options_1080":"v7_options_2160",200,[&](int i) {
            controls.hover=i%6;
            ui::View{canvas,controls,history,g_cfg,false}.paint();
        });
        std::vector<uint32_t> pixels(size_t(canvas.w)*canvas.h);
        measure(scale==1?"v7_copy_1080":"v7_copy_2160",200,[&](int) {
            canvas.copy(pixels.data(),canvas.w*4);
        });
        if(pixels[pixels.size()/2]!=(0xff000000|ui::rail))return 3;
        canvas.release();
    }
#endif
}
