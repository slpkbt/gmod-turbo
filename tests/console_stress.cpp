#include "../src/console.cpp"
#include <cassert>
#include <chrono>
#include <thread>
#include <cstdio>
TurboConfig g_cfg;
TurboStats g_stats;
wchar_t g_moduleDir[MAX_PATH];
bool TurboMenu_Input(HWND,UINT,WPARAM,LPARAM){return false;}
void TurboLog(const char*,...){}

int main() {
    using namespace console;
    auto desktop=CreateDesktopW(L"TurboConsoleStress",nullptr,nullptr,0,GENERIC_ALL,nullptr);
    assert(desktop && SetThreadDesktop(desktop));
    HWND host=CreateWindowExW(0,L"STATIC",L"",WS_POPUP,0,0,1280,900,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    assert(host && create(host));
    ShowWindow(window,SW_SHOWNOACTIVATE);
    auto time=[](auto fn) {
        using Clock=std::chrono::steady_clock;
        auto start=Clock::now();
        fn();
        UpdateWindow(logBox);
        return std::chrono::duration<double,std::milli>(Clock::now()-start).count();
    };
    std::string blanks(limit-64,'\n');
    blanks+="Lua error: tail\n";
    std::string longLine(limit+4000,'x');
    longLine+=" Lua error: tail\n";
    puts("trial,blank_flood_ms,oversize_ms,parallel_push_ms,drain_ms,single_append_ms");
    for (int pass=0;pass<=5;++pass) {
        clear();
        display.print(blanks.c_str());
        double blank=time([]{flush();});
        assert(buffer.size()==maxLines && buffer.errorCount()==1 && buffer.expired==limit-64+1-maxLines);
        clear();
        display.print(longLine.c_str());
        double large=time([]{flush();});
        assert(buffer.lostPieces==1 && buffer.errorCount()==1 && read(logBox).find(L"Lua error: tail")!=Text::npos);
        clear();
        double parallel=time([]{
            std::thread workers[4];
            for (auto& worker:workers) worker=std::thread([]{
                for (int i=0;i<8000;++i) display.print("Lua error: repeated\n");
            });
            for (auto& worker:workers) worker.join();
        });
        double drain=time([]{flush();});
        assert(buffer.size()==maxLines && buffer.errorCount()==maxLines);
        assert(buffer.lostPieces+buffer.expired+buffer.size()==32000);
        clear();
        for (int i=0;i<10000;++i) display.print(("line "+std::to_string(i)+"\n").c_str());
        flush();
        double single=time([]{
            for (int i=0;i<25;++i) {
                display.print(("next "+std::to_string(i)+"\n").c_str());
                flush();
                UpdateWindow(logBox);
            }
        })/25;
        assert(following && read(logBox).find(L"next 24")!=Text::npos);
        printf("%d,%.4f,%.4f,%.4f,%.4f,%.4f\n",pass,blank,large,parallel,drain,single);
        fflush(stdout);
    }
    auto resources=GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS);
    for (int i=0;i<48;++i) {
        int scale=96+24*(i%5);
        RECT bounds{0,0,1080*scale/96,740*scale/96};
        SendMessageW(window,WM_DPICHANGED,MAKELONG(scale,scale),LPARAM(&bounds));
        g_cfg.ui_russian=i%2;
        SendMessageW(window,WM_TIMER,1,0);
        SetWindowTextW(input,L"/s");
        SetWindowTextW(input,L"");
        UpdateWindow(window);
    }
    auto after=GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS);
    assert(after<=resources+8);
    DestroyWindow(host);
}
