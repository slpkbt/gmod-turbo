// Compile the production gate and hook bodies with isolated engine callbacks.
#define TURBO_UI_TEST
#include "../src/loading_hud.cpp"
#include "../src/turbo_menu.cpp"
#include "../src/frame_profile.h"
#include <mutex>
#include <thread>
#include <cstdlib>
#define CHECK(x) do { if(!(x)){fprintf(stderr,"failed %d: %s\n",__LINE__,#x);std::_Exit(2);} } while(0)
#define HR(x) CHECK(SUCCEEDED(x))
TurboStats g_stats;
wchar_t g_moduleDir[MAX_PATH]{};
void TurboLog(const char*,...) {}
void EnginePatch_RequestApplyCVars() {}
void EnginePatch_OnPresent(DWORD) {}
void SurfaceTurbo_OnReset() {}
struct MaterialCommand { explicit MaterialCommand(IDirect3DDevice9*) {} };
struct { void invalidate(){} } g_materialEpoch;
struct { void flush(TurboStats&){} } g_calls;
struct { void InvalidatePerFrameResources(){} } g_cache;
void PrepareBorderlessPresentParams(HWND,const D3DPRESENT_PARAMETERS* p,D3DPRESENT_PARAMETERS& out,D3DDISPLAYMODEEX*&,const char*) {out=*p;}
namespace console { void attach(HWND); }
HRESULT g_origPresent(IDirect3DDevice9* d,const RECT*,const RECT*,HWND,const RGNDATA*);
HRESULT g_origReset(IDirect3DDevice9* d,D3DPRESENT_PARAMETERS* p);
HRESULT g_origPresentEx(IDirect3DDevice9Ex*,const RECT*,const RECT*,HWND,const RGNDATA*,DWORD){return E_FAIL;}
HRESULT g_origResetEx(IDirect3DDevice9Ex*,D3DPRESENT_PARAMETERS*,D3DDISPLAYMODEEX*){return E_FAIL;}
#include "gate.inc"

struct Signal {
    HANDLE h=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    void send(){CHECK(SetEvent(h));}
    void wait(){CHECK(WaitForSingleObject(h,5000)==WAIT_OBJECT_0);}
    ~Signal(){CloseHandle(h);}
} drawing,skipped,drawDone,resetting,retried,done,finished;
thread_local IDirect3DDevice9* dev;
thread_local int draws;
thread_local bool holdDraw,holdReset,expectDraw,checkMenu;
constexpr DWORD clearColor=0xfffe00fe;
void verifyPixels(IDirect3DDevice9* d) {
    IDirect3DSurface9 *back=nullptr,*copy=nullptr;
    D3DSURFACE_DESC desc{};
    HR(d->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,&back));
    HR(back->GetDesc(&desc));
    HR(d->CreateOffscreenPlainSurface(desc.Width,desc.Height,desc.Format,D3DPOOL_SYSTEMMEM,&copy,nullptr));
    HR(d->GetRenderTargetData(back,copy));
    D3DLOCKED_RECT lock{};
    HR(copy->LockRect(&lock,nullptr,D3DLOCK_READONLY));
    auto changed=[&](int x,int y){
        auto row=reinterpret_cast<DWORD*>(static_cast<char*>(lock.pBits)+lock.Pitch*y);
        return ((row[x]^clearColor)&0xffffff)!=0;
    };
    // The right-hand strip is outside F11 even at maximum fitted scale.
    CHECK(changed(desc.Width-25,desc.Height-130)==expectDraw);
    if(checkMenu) CHECK(changed(desc.Width/2,desc.Height/2)==expectDraw);
    CHECK(!changed(1,1));
    HR(copy->UnlockRect());
    copy->Release();back->Release();
}
void console::attach(HWND) {
    CHECK(g_overlayBusy && g_renderer.device==dev && g_renderer.tex);
    ++draws;
    if(holdDraw){
        holdDraw=false;
        int before=draws;
        RenderOverlays(dev,nullptr);
        CHECK(draws==before);
        drawing.send();
        skipped.wait();
    }
}
HRESULT g_origPresent(IDirect3DDevice9* d,const RECT*,const RECT*,HWND,const RGNDATA*) {
    CHECK(!g_overlayBusy);
    verifyPixels(d);
    return d->Present(nullptr,nullptr,nullptr,nullptr);
}
HRESULT g_origReset(IDirect3DDevice9* d,D3DPRESENT_PARAMETERS* p) {
    CHECK(g_overlayBusy && !overlay.tex && !overlay.stateBlock && !g_renderer.tex && !g_renderer.stateBlock);
    if(holdReset){
        resetting.send();
        retried.wait();
    }
    return d->Reset(p);
}
void present(bool expected){
    expectDraw=expected;
    HR(dev->Clear(0,nullptr,D3DCLEAR_TARGET,clearColor,1,0));
    int start=draws;
    HR(Hook_Present(dev,nullptr,nullptr,nullptr,nullptr));
    CHECK(draws==start+int(expected) && TurboMenu_IsOpen());
    if(expected) CHECK(overlay.device==dev && overlay.tex && overlay.stateBlock && !overlay.needsUpload &&
                       g_renderer.device==dev && g_renderer.stateBlock && g_renderer.lastPaintMs);
}
void worker(bool first) {
    HWND h=CreateWindowW(L"STATIC",L"dual",WS_POPUP,0,0,960,640,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    CHECK(h && !IsWindowVisible(h));
    auto api=Direct3DCreate9(D3D_SDK_VERSION);
    CHECK(api);
    D3DPRESENT_PARAMETERS p{};
    p.Windowed=TRUE;p.hDeviceWindow=h;p.SwapEffect=D3DSWAPEFFECT_DISCARD;
    p.BackBufferFormat=D3DFMT_X8R8G8B8;
    p.BackBufferWidth=960;p.BackBufferHeight=640;p.PresentationInterval=D3DPRESENT_INTERVAL_IMMEDIATE;
    HR(api->CreateDevice(0,D3DDEVTYPE_HAL,h,D3DCREATE_HARDWARE_VERTEXPROCESSING|D3DCREATE_MULTITHREADED,&p,&dev));
    if(first) {
        present(true);
        // Skip the initial fade by advancing the fixture animation clock.
        overlay.transition-=200;
        checkMenu=true;
        holdDraw=true;
        present(true);
        drawDone.send();
        resetting.wait();
        present(false);
        retried.send();
        done.wait();
        present(true);
        p.BackBufferWidth=984;
        HR(Hook_Reset(dev,&p));
        present(true);
        TurboMenu_Shutdown();
        LoadingHud_Shutdown();
        finished.send();
    } else {
        drawing.wait();
        checkMenu=true;
        present(false);
        skipped.send();
        drawDone.wait();
        holdReset=true;
        HR(Hook_Reset(dev,&p));
        present(true);
        done.send();
        finished.wait();
    }
    CHECK(dev->Release()==0);
    api->Release();
    CHECK(DestroyWindow(h));
}
int main(){
    g_hud.pinned_visible=true;
    TurboMenu_Toggle();
    std::thread b(worker,false);
    worker(true);
    b.join();
    puts("PASS native D3D9 dual device, 5 renders, 2 skips, recursive skip, 2 resets, F11+HUD restored");
}
