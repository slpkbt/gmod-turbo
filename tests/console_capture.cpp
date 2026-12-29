#include "../src/console.cpp"
#include <wincodec.h>
#include <vector>
#include <cstdlib>

TurboStats g_stats;
wchar_t g_moduleDir[MAX_PATH]{};

TurboConfig g_cfg;
bool TurboMenu_Input(HWND, UINT, WPARAM, LPARAM) { return false; }
void TurboLog(const char*,...) {}
#define CHECK(x) do{if(!(x)){std::printf("FAILED line %d: %s\n",__LINE__,#x);std::fflush(stdout);std::exit(2);}}while(false)
#define HR(x) do{HRESULT hres=(x);if(FAILED(hres)){std::printf("HRESULT %08lx line %d: %s\n",hres,__LINE__,#x);std::exit(3);}}while(false)

namespace {
const char* directory;
void png(const char* name,int w,int h,const void* bits,int pitch,bool alpha) {
    if(!directory)return;
    wchar_t path[MAX_PATH]{};
    swprintf(path,MAX_PATH,L"%hs/%hs.png",directory,name);
    IWICImagingFactory* factory=nullptr;
    HR(CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&factory)));
    IWICStream* out=nullptr;
    HR(factory->CreateStream(&out));
    HR(out->InitializeFromFilename(path,GENERIC_WRITE));
    IWICBitmapEncoder* enc=nullptr;
    HR(factory->CreateEncoder(GUID_ContainerFormatPng,nullptr,&enc));
    HR(enc->Initialize(out,WICBitmapEncoderNoCache));
    IWICBitmapFrameEncode* frame=nullptr;
    HR(enc->CreateNewFrame(&frame,nullptr));HR(frame->Initialize(nullptr));
    HR(frame->SetSize(w,h));
    WICPixelFormatGUID format=GUID_WICPixelFormat32bppBGRA;
    HR(frame->SetPixelFormat(&format));
    CHECK(format==GUID_WICPixelFormat32bppBGRA);
    std::vector<uint32_t> row(w);
    for(int y=0;y<h;y++) {
        auto src=reinterpret_cast<const uint32_t*>(static_cast<const char*>(bits)+y*pitch);
        for(int x=0;x<w;x++)row[x]=src[x]|(alpha?0:0xFF000000u);
        HR(frame->WritePixels(1,w*4,w*4,reinterpret_cast<BYTE*>(row.data())));
    }
    HR(frame->Commit());HR(enc->Commit());
    frame->Release();enc->Release();out->Release();factory->Release();
}


void capture(const char* name) {
    using namespace console;
    RedrawWindow(window,nullptr,nullptr,RDW_UPDATENOW|RDW_ALLCHILDREN|RDW_INVALIDATE);
    RECT r{};
    CHECK(GetClientRect(window,&r));
    auto dc=CreateCompatibleDC(nullptr);
    CHECK(dc);
    BITMAPINFO info{};
    info.bmiHeader={sizeof(BITMAPINFOHEADER),r.right,-r.bottom,1,32,BI_RGB};
    void* bits=nullptr;
    auto bmp=CreateDIBSection(dc,&info,DIB_RGB_COLORS,&bits,nullptr,0);
    CHECK(bmp && bits);
    auto old=SelectObject(dc,bmp);
    CHECK(PrintWindow(window,dc,PW_CLIENTONLY));
    GdiFlush();
    png(name,r.right,r.bottom,bits,r.right*4,false);
    SelectObject(dc,old);
    DeleteObject(bmp);
    DeleteDC(dc);
}
} // namespace

int main(int argc,char** argv) {
    using namespace console;
    CHECK(argc==2);
    directory=argv[1];
    auto desktop=CreateDesktopW(L"TurboConsoleCapture",nullptr,nullptr,0,GENERIC_ALL,nullptr);
    CHECK(desktop && SetThreadDesktop(desktop));
    HR(CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED));
    HWND host=CreateWindowExW(0,L"STATIC",L"",WS_POPUP,0,0,1280,900,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    CHECK(host && create(host));
    ShowWindow(window,SW_SHOWNOACTIVATE);
    SetFocus(input);
    g_stats.dxvk_active=true;
    g_stats.last_avg_fps=142;
    BYTE success[]={116,224,188};
    display.push("[Turbo] DXVK    Frames: 24 612    Draw calls: 5 408 260\n",mint);
    display.colorPrint(success,"Connected to local server\n");
    display.print("Map: gm_construct\n");
    display.print("Loading workshop content...\n");
    for (int i=0;i<17;++i) display.print("Warning: missing texture 'demo/brick_01'\n");
    display.debug("  materials/demo/wall.vmt:56\n");
    display.print("Loaded 358 workshop items\n");
    display.push("› lua_openscript_cl demo.lua\n",mint);
    display.print("Lua error: demo.lua:42: attempt to index a nil value\n");
    display.debug("  1. DrawPanel - demo.lua:42\n  2. unknown - demo.lua:96\n");
    display.push("› echo Привет, мир!\n",mint);
    display.print("Привет, мир!\n");
    display.print("Workshop files ready\n");
    display.colorPrint(success,"Client initialized\n");
    flush();
    capture("console-en");
    g_cfg.ui_russian=true;
    SendMessageW(window,WM_TIMER,1,0);
    SetWindowTextW(input,L"/s");
    capture("console-ru");
    SetWindowTextW(input,L"");
    SendMessageW(buttons[ShowErrors],BM_CLICK,0,0);
    SetWindowTextW(search,L"demo");
    SetFocus(search);
    SetWindowPos(window,nullptr,0,0,px(minWidth),px(minHeight),SWP_NOACTIVATE|SWP_NOZORDER);
    capture("console-compact");
    SetWindowTextW(search,L"");
    SendMessageW(buttons[ShowAll],BM_CLICK,0,0);
    RECT bounds{0,0,1620,1095};
    SendMessageW(window,WM_DPICHANGED,MAKELONG(144,144),LPARAM(&bounds));
    SetWindowTextW(input,L"/");
    capture("console-dpi");
    DestroyWindow(host);
    CoUninitialize();
    puts("PASS hidden desktop client captures with synthetic diagnostics");
}
