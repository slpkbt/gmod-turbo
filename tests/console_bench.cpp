#include "../src/console.cpp"
#include <chrono>
#include <cassert>
#include <cstdio>

TurboConfig g_cfg;
TurboStats g_stats;
wchar_t g_moduleDir[MAX_PATH];
bool TurboMenu_Input(HWND,UINT,WPARAM,LPARAM) { return false; }
void TurboLog(const char*,...) {}

int main() {
    using namespace console;
    using Clock=std::chrono::steady_clock;
    auto desktop=CreateDesktopW(L"TurboConsoleBench",nullptr,nullptr,0,GENERIC_ALL,nullptr);
    assert(desktop && SetThreadDesktop(desktop));
    HWND host=CreateWindowExW(0,L"STATIC",L"",WS_POPUP,0,0,1280,800,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    assert(host && create(host));
    ShowWindow(window,SW_SHOWNOACTIVATE);
    std::vector<std::string> data;
    for(int i=0;i<11000;++i)
        data.emplace_back((i%10==0 ? "Lua error: пример " : "Loaded resource /example/path/")+std::to_string(i)+"\n");
    auto time=[](auto fn) {
        auto t=Clock::now();
        fn();
        UpdateWindow(logBox);
        return std::chrono::duration<double,std::milli>(Clock::now()-t).count();
    };
    puts("trial,mode,enqueue10000_ms,flush10000_ms,search_ms,reset_ms,roll1000_ms");
    for(int round=0;round<6;++round) for(int repeat=0;repeat<2;++repeat) {
        clear();
        double enqueue=time([&]{for(int i=0;i<10000;++i) display.print(data[repeat?0:i].c_str());});
        double render=time([&]{flush();});
        double searchMs=time([&]{SetWindowTextW(search,L"ПРИМЕР");});
        double reset=time([&]{SetWindowTextW(search,L"");});
        for(int i=10000;i<11000;++i) display.print(data[repeat?0:i].c_str());
        double rolling=time([&]{flush();});
        assert(!read(logBox).empty());
        printf("%d,%s,%.4f,%.4f,%.4f,%.4f,%.4f\n",round,repeat?"repeat":"unique",enqueue,render,searchMs,reset,rolling);
        fflush(stdout);
    }
    DestroyWindow(host);
}
