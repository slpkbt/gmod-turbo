#include "../src/console.cpp"
#include <cassert>
#include <chrono>
#include <cstdio>

TurboConfig g_cfg;
TurboStats g_stats;
wchar_t g_moduleDir[MAX_PATH];
bool TurboMenu_Input(HWND,UINT,WPARAM,LPARAM){return false;}
void TurboLog(const char*,...){}

int main() {
    using namespace console;
    auto desktop=CreateDesktopW(L"TurboConsoleDelta",nullptr,nullptr,0,GENERIC_ALL,nullptr);
    assert(desktop && SetThreadDesktop(desktop));
    HWND host=CreateWindowExW(0,L"STATIC",L"",WS_POPUP,0,0,1280,900,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    assert(host && create(host));
    ShowWindow(window,SW_SHOWNOACTIVATE);
    for (int i=0;i<10000;++i) display.print(("line "+std::to_string(i)+"\n").c_str());
    flush();
    UpdateWindow(logBox);
    using Clock=std::chrono::steady_clock;
    puts("trial,single_append_ms");
    for (int trial=0;trial<=5;++trial) {
        double total=0;
        for (int n=0;n<50;++n) {
            display.print(("message "+std::to_string(n)+"\n").c_str());
            auto start=Clock::now();
            flush();
            UpdateWindow(logBox);
            total+=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
        }
        assert(read(logBox).find(L"message 49")!=Text::npos);
        printf("%d,%.4f\n",trial,total/50);
        fflush(stdout);
    }
    DestroyWindow(host);
}
