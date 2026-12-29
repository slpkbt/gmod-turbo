// Compiled only into the disposable visual probe by overlay_build.ps1.
// The release build never includes this file.
#include <wincodec.h>
#include <vector>
namespace lab {
static bool png(const char* name, UINT w,UINT h,const D3DLOCKED_RECT& pixels) {
    wchar_t path[MAX_PATH]{};
    swprintf(path,MAX_PATH,L"%ls\\%hs.png",g_moduleDir,name);
    if (GetFileAttributesW(path)!=INVALID_FILE_ATTRIBUTES) return false;
    IWICImagingFactory* factory=nullptr;
    IWICStream* out=nullptr;
    IWICBitmapEncoder* enc=nullptr;
    IWICBitmapFrameEncode* frame=nullptr;
    HRESULT init=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    auto encode=[&] {
        WICPixelFormatGUID format=GUID_WICPixelFormat32bppBGRA;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&factory))) ||
            FAILED(factory->CreateStream(&out)) || FAILED(out->InitializeFromFilename(path,GENERIC_WRITE)) ||
            FAILED(factory->CreateEncoder(GUID_ContainerFormatPng,nullptr,&enc)) ||
            FAILED(enc->Initialize(out,WICBitmapEncoderNoCache)) || FAILED(enc->CreateNewFrame(&frame,nullptr)) ||
            FAILED(frame->Initialize(nullptr)) || FAILED(frame->SetSize(w,h)) ||
            FAILED(frame->SetPixelFormat(&format)) || format!=GUID_WICPixelFormat32bppBGRA) return false;
        std::vector<uint32_t> row(w);
        for(UINT y=0;y<h;y++) {
            auto src=reinterpret_cast<const uint32_t*>(static_cast<const char*>(pixels.pBits)+size_t(y)*pixels.Pitch);
            for(UINT x=0;x<w;x++) row[x]=src[x]|0xff000000;
            if (FAILED(frame->WritePixels(1,w*4,w*4,reinterpret_cast<BYTE*>(row.data())))) return false;
        }
        return SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
    };
    bool saved=encode();
    if(frame)frame->Release();
    if(enc)enc->Release();
    if(out)out->Release();
    if(factory)factory->Release();
    if(SUCCEEDED(init))CoUninitialize();
    return saved;
}
static bool capture(IDirect3DDevice9* d,const char* name) {
    IDirect3DSurface9 *bb=nullptr,*cpu=nullptr;
    D3DSURFACE_DESC s{};
    if(FAILED(d->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,&bb)))return false;
    bool ok=false;
    if(SUCCEEDED(bb->GetDesc(&s)) && (s.Format==D3DFMT_X8R8G8B8 || s.Format==D3DFMT_A8R8G8B8)
       && SUCCEEDED(d->CreateOffscreenPlainSurface(s.Width,s.Height,s.Format,D3DPOOL_SYSTEMMEM,&cpu,nullptr))) {
        D3DLOCKED_RECT p{};
        if(SUCCEEDED(d->GetRenderTargetData(bb,cpu)) && SUCCEEDED(cpu->LockRect(&p,nullptr,D3DLOCK_READONLY))) {
            ok=png(name,s.Width,s.Height,p);
            cpu->UnlockRect();
        }
        cpu->Release();
    }
    bb->Release();
    return ok;
}
static void test(IDirect3DDevice9* d,HWND focus) {
    static int step=0;
    if(step>13 || !g_hud.in_world.load())return;
    static auto next=GetTickCount64()+2200;
    if(GetTickCount64()<next)return;
    bool ok=true;
    auto c=g_cfg;
    switch(step) {
        case 0: c.ui_russian=true; c.ui_sounds=false; ok=TurboApplyConfig(c)&&TurboExportConfig(); TurboMenu_Toggle();break;
        case 1: ok=TurboMenu_IsOpen() && capture(d,"lab-overview-ru");break;
        case 2: c.ui_russian=false;ok=TurboApplyConfig(c);break;
        case 3: ok=!g_cfg.ui_russian && capture(d,"lab-overview-en");TurboMenu_Toggle();break;
        case 4: ok=!TurboMenu_IsOpen() && TurboSelectPreset(TurboPreset::Balanced);break;
        case 5: ok=g_cfg.preset==TurboPreset::Balanced && TurboSelectPreset(TurboPreset::MaxFPS);break;
        case 6: ok=g_cfg.preset==TurboPreset::MaxFPS && TurboSelectPreset(TurboPreset::Custom);break;
        case 7: ok=g_cfg.preset==TurboPreset::Custom && TurboResetConfig();break;
        case 8: ok=g_cfg.preset==TurboPreset::Quality && TurboImportConfig();TurboMenu_Toggle();break;
        case 9: ok=g_cfg.ui_russian && TurboMenu_IsOpen();TurboMenu_Toggle();break;
        case 10: ok=!TurboMenu_IsOpen(); g_hud.pinned_visible.store(true);break;
        case 11: ok=capture(d,"lab-loading-ru"); g_hud.pinned_visible.store(false);break;
        case 12:
            // This build can test an F11 press shorter than one tick.
            c.enable_hotkeys=true;
            ok=TurboApplyConfig(c) && focus && GetForegroundWindow()==focus &&
               PostMessageW(focus,WM_KEYDOWN,VK_F11,1) &&
               PostMessageW(focus,WM_KEYUP,VK_F11,LPARAM(0xc0000001));
            break;
        case 13: ok=TurboMenu_IsOpen(); TurboMenu_Toggle(); break;
    }
    TurboLog("[LabOverlay] step=%d passed=%d preset=%s open=%d",step,int(ok),TurboPresetName(g_cfg.preset),int(TurboMenu_IsOpen()));
    ++step;
    next=GetTickCount64()+620;
}
}
