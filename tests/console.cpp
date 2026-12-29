#include "../src/console.cpp"
#include <cstdio>
TurboConfig g_cfg;
bool TurboMenu_Input(HWND, UINT, WPARAM, LPARAM) { return false; }
void TurboLog(const char* msg,...) { puts(msg); }
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s error %lu\n",__LINE__,#x,GetLastError()); return 1; } } while(0)
int main(int argc,char** argv) {
    using namespace console;
    // Never change the user's clipboard. Test the selection passed to WM_COPY.
    auto desktop=CreateDesktopW(L"ConsoleTests",nullptr,nullptr,0,GENERIC_ALL,nullptr);
    CHECK(desktop && SetThreadDesktop(desktop));
    if (argc==2) {
        CHECK(SetDllDirectoryA(argv[1]));
        CHECK(LoadLibraryA("vstdlib.dll"));
        CHECK(LoadLibraryA("engine.dll"));
        CHECK(connect());
        display.colorPrint(nullptr,"");
        reinterpret_cast<void(*)(void*,const char*,...)>(slot(vars,24))(vars,"Turbo test\n");
        CHECK(!pending.empty() && pending.back().text==L"Turbo test\n");
        reinterpret_cast<void(*)(void*,Display*)>(slot(vars,22))(vars,&display);
        pending.clear();
        pendingBytes=0;
        puts("PASS local engine ABI and vstdlib observer");
    } else CHECK(!connect());
    HWND host=CreateWindowExW(0,L"STATIC",L"",WS_POPUP,0,0,1280,800,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    CHECK(host);
    attach(host);
    CHECK(game==host && !ready);
    SendMessageW(host,WM_KEYDOWN,VK_OEM_3,0);
    CHECK(!window);
    CHECK(create(host));
    CHECK(grave(VK_OEM_3,0) && grave(0,0x290000) && !grave('A',0x1e0000));
    display.print("Первый текст\nLua ");
    flush();
    display.print("error: пример\n");
    flush();
    auto t=read(logBox);
    printf("Log: %s\n",utf8(t).c_str());
    CHECK(t.find(L"Первый текст")!=Text::npos && t.find(L"Lua error: пример")!=Text::npos);
    SendMessageW(logBox,EM_SETSEL,3,17);
    wchar_t before[512]{},after[512]{};
    SendMessageW(logBox,EM_GETSELTEXT,0,LPARAM(before));
    CHECK(Text(before).find(L"вый текст")!=Text::npos && Text(before).find(L"Lua")!=Text::npos);
    display.print("Next line\n");
    flush();
    SendMessageW(logBox,EM_GETSELTEXT,0,LPARAM(after));
    CHECK(Text(after)==before);
    static Text copied;
    CHECK(SetWindowSubclass(logBox,[](HWND h,UINT m,WPARAM w,LPARAM l,UINT_PTR,DWORD_PTR)->LRESULT {
        if (m==WM_COPY) {
            wchar_t data[512]{};
            SendMessageW(h,EM_GETSELTEXT,0,LPARAM(data));
            copied=data;
            return 0;
        }
        return DefSubclassProc(h,m,w,l);
    },2,0));
    SendMessageW(buttons[4],BM_CLICK,0,0);
    CHECK(copied==before);
    SetWindowTextW(search,L"ПРИМЕР");
    CHECK(read(logBox).find(L"Первый")==Text::npos && read(logBox).find(L"Lua")!=Text::npos);
    SetWindowTextW(search,L"");
    SendMessageW(buttons[1],BM_CLICK,0,0);
    CHECK(read(logBox).find(L"Next")==Text::npos && read(logBox).find(L"Lua")!=Text::npos);
    names={L"status",L"addon_test"};
    SetWindowTextW(input,L"add");
    CHECK(choices.size()==1);
    SendMessageW(input,WM_KEYDOWN,VK_TAB,0);
    CHECK(read(input)==L"addon_test ");
    SetWindowTextW(input,L"echo тест");
    SendMessageW(input,WM_KEYDOWN,VK_RETURN,0);
    CHECK(commands.size()==1 && commands.front()=="echo тест\n");
    SendMessageW(input,WM_KEYDOWN,VK_UP,0);
    CHECK(read(input)==L"echo тест");
    SendMessageW(input,WM_KEYDOWN,VK_DOWN,0);
    CHECK(read(input).empty());
    clear();
    CHECK(read(logBox).empty() && commands.back()=="clear\n");
    CHECK(!IsWindowVisible(host));
    ready=true;
    commands.clear();
    submit=[](void*,const char* msg) { display.push(msg); };
    queue(L"echo проверка");
    cycle(nullptr,false,nullptr);
    CHECK(pending.size()==1 && pending.back().text==L"echo проверка\n");
    SetWindowTextW(input,L"addon arg");
    CHECK(request==L"addon arg");
    CHECK(!visible);
    SetWindowTextW(input,L"");
    SendMessageW(host,WM_KEYDOWN,VK_OEM_3,1<<30);
    CHECK(!visible);
    SendMessageW(host,WM_KEYDOWN,VK_OEM_3,0);
    CHECK(visible && IsWindowVisible(window));
    SendMessageW(input,WM_KEYDOWN,VK_OEM_3,0);
    CHECK(!visible);
    BYTE state[256]{};
    state[VK_CONTROL]=0x80;
    CHECK(SetKeyboardState(state));
    SendMessageW(host,WM_KEYDOWN,VK_OEM_3,0);
    CHECK(!visible && commands.back()=="showconsole\n");
    DestroyWindow(host);
    puts("PASS fallback, hotkeys, multiline selection, search, filters, completion, queue, history and clear");
}
