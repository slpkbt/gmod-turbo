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
    using Clock=std::chrono::steady_clock;
    // No controls, renderer, game or calls to UpdateWindow. Steady state includes
    // eviction as the closed console continues to receive engine callbacks.
    assert(!window && !visible);
    std::vector<std::string> data;
    for (int i=0;i<10000;++i)
        data.emplace_back((i%10==0 ? "Lua error: пример " : "Loaded resource /example/path/")+std::to_string(i)+"\n");
    puts("trial,ns_per_print");
    for (int pass=0;pass<=5;++pass) {
        auto start=Clock::now();
        for(int i=0;i<25;++i) for(const auto& s:data) display.print(s.c_str());
        double ns=std::chrono::duration<double,std::nano>(Clock::now()-start).count();
        assert(pending.size()==12000 && pending.back().text==wide(data.back().c_str()));
        printf("%d,%.4f\n",pass,ns/(25*data.size()));
    }
}
