#include "../src/console.cpp"
#include <cassert>
#include <chrono>
#include <cstdio>

TurboConfig g_cfg;
TurboStats g_stats;
wchar_t g_moduleDir[MAX_PATH];
bool TurboMenu_Input(HWND,UINT,WPARAM,LPARAM){return false;}
void TurboLog(const char*,...){}

// Stable fake ICvar list exercises the real index and prefix match paths,
// without starting the game or sending any command.
int main() {
    using namespace console;
    auto desktop=CreateDesktopW(L"TurboConsolePressure",nullptr,nullptr,0,GENERIC_ALL,nullptr);
    assert(desktop && SetThreadDesktop(desktop));
    HWND host=CreateWindowExW(0,L"STATIC",L"",WS_POPUP,0,0,1280,800,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    assert(host && create(host));
    constexpr int total=6000;
    static std::vector<Entry> entries(total);
    static std::vector<std::string> keys(total);
    for (int i=0;i<total;++i) {
        keys[i]="test_console_"+std::to_string((313*i)%total);
        entries[i].name=keys[i].c_str();
        entries[i].next=i+1==total?nullptr:&entries[i+1];
    }
    void* table[17]{};
    table[16]=reinterpret_cast<void*>(+[](void*)->Entry* {return &entries[0];});
    void** object=table;
    vars=&object;
    using Clock=std::chrono::steady_clock;
    auto time=[](auto fn,int n) {
        auto start=Clock::now();
        for (int i=0;i<n;++i) fn();
        return std::chrono::duration<double,std::micro>(Clock::now()-start).count()/n;
    };
    puts("trial,changed_index_us,stable_index_us,miss_us,idle_poll_us");
    for(int i=0;i<6;++i) {
        entries[0].name=i%2?"echo":"events";
        auto build=time([]{indexCommands();},1);
        auto stable=time([]{indexCommands();},20);
        SetWindowTextW(input,L"ZZmiss");
        auto miss=time([]{updateChoices(true);},100);
        assert(choices.empty());
        auto idle=time([]{updateChoices(false);},100);
        SetWindowTextW(input,L"TEST_CONSOLE_111");
        assert(choices.size()>=7);
        SetWindowTextW(input,L"E");
        assert(choices.size()==1 && choices.front()==(i%2?L"echo":L"events"));
        printf("%d,%.3f,%.3f,%.3f,%.3f\n",i,build,stable,miss,idle);
    }
    DestroyWindow(host);
}
