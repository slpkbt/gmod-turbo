// Offscreen integration test. No game, user INI, foreground window or system audio.
#define TURBO_UI_TEST
#include "../src/turbo_menu.cpp"
#include <wincodec.h>
#include <vector>
#include <cstdlib>

TurboStats g_stats;
wchar_t g_moduleDir[MAX_PATH]{};
void EnginePatch_RequestApplyCVars() {}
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

void locale(bool ru) {
    auto cfg=g_cfg;cfg.ui_russian=ru;CHECK(TurboApplyConfig(cfg));
}
void telemetry(ui::History& stream) {
    g_stats.state_calls_filtered=129324;
    g_stats.res_calls_filtered=1320245;
    g_stats.last_avg_fps=142;
    g_stats.last_low1_fps=98;
    g_stats.fastjoin_last_sec=9.41;
    g_stats.dxvk_active=true;
    stream={};
    for(int i=0;i<100;++i) stream.append(7.f+std::cos(float(i)*.18f)*1.3f+(i*13%17)*.085f+
                                        (i==29?6.3f:i==74?4.15f:0.f));
}

void capture(ui::Canvas& canvas,ui::Controls& u,ui::History& history,const char* name,bool restart=false) {
    ui::View{canvas,u,history,g_cfg,restart}.paint();
    std::vector<uint32_t> dst(size_t(canvas.w)*canvas.h);
    canvas.copy(dst.data(),canvas.w*4);
    CHECK(!(dst.front()>>24) && !(dst.back()>>24));
    CHECK((dst[canvas.w*20+20]>>24)==255);
    png(name,canvas.w,canvas.h,dst.data(),canvas.w*4,true);
}

void actions() {
    using namespace ui;
    locale(false);
    auto epoch=[](){return g_configEpoch.load();};
    CHECK(!TurboMenu_IsOpen());
    for(auto fg:{ui::text,ui::muted,ui::good,ui::warn,ui::accent,ui::error}) {
        auto lum=[](uint32_t c) {
            auto gamma=[](int x){float s=x/255.f;return s<=.04045f?s/12.92f:std::pow((s+.055f)/1.055f,2.4f);};
            return .2126f*gamma(c>>16)+.7152f*gamma((c>>8)&255)+.0722f*gamma(c&255);
        };
        for(auto back:{ui::bg,ui::rail,ui::panel,ui::selected,ui::hover})CHECK((lum(fg)+.05f)/(lum(back)+.05f)>=4.5f);
    }
    CHECK(!TurboMenu_Input(nullptr,WM_KEYDOWN,VK_RETURN,0));
    CHECK(!std::wcscmp(tr(L"fallback",L"",true),L"fallback"));
    CHECK(!std::strcmp(tr("fallback","",true),"fallback"));
    CHECK(!std::strcmp(tr("en","ru",true),"ru"));
    Controls u;
    u.go(Overview);
    u.key(VK_TAB);CHECK(u.page==Profiles);
    u.key(VK_DOWN);u.key(VK_RETURN);
    CHECK(g_cfg.preset==TurboPreset::Balanced && TurboRestartPending());
    u.key(VK_DOWN);u.key(VK_RETURN);CHECK(g_cfg.preset==TurboPreset::MaxFPS);
    u.key(VK_DOWN);u.key(VK_RETURN);CHECK(g_cfg.preset==TurboPreset::Custom);
    u.key(VK_DOWN);u.key(VK_RETURN);CHECK(g_cfg.preset==TurboPreset::Quality && !TurboRestartPending());
    u.key(VK_TAB);CHECK(u.page==Graphics);
    u.key(VK_NEXT);CHECK(u.offset==6);
    u.key(VK_RETURN);CHECK(u.prompt==Prompt::Custom);
    u.key(VK_RETURN);CHECK(g_cfg.preset==TurboPreset::Quality && !g_cfg.enable_bone_cache);
    u.key(VK_RETURN);u.key(VK_RIGHT);u.key(VK_RETURN);
    CHECK(g_cfg.preset==TurboPreset::Custom && g_cfg.enable_bone_cache && TurboRestartPending());
    u.key(VK_TAB,false,true);CHECK(u.page==Profiles);
    u.key(VK_RETURN);CHECK(!g_cfg.enable_bone_cache && g_cfg.preset==TurboPreset::Quality);
    u.key('F',true);
    for(auto ch:std::wstring(L"КэШ"))u.edit(ch);
    CHECK(u.count>1 && u.page==Search);
    u.key(VK_ESCAPE);CHECK(u.page==Profiles);
    u.key('F',true);
    for(auto ch:std::wstring(L"EnableShaderConstCache"))u.edit(ch);
    CHECK(u.count==1);
    bool was=g_cfg.enable_shader_const_cache;
    u.key(VK_RETURN);
    CHECK(g_cfg.enable_shader_const_cache!=was && g_cfg.enable_state_cache);
    u.key(VK_RETURN);CHECK(g_cfg.enable_shader_const_cache==was);
    u.edit('X');CHECK(u.count==0);
    auto from=epoch();u.key(VK_RETURN);CHECK(epoch()==from);
    u.edit(VK_BACK);CHECK(u.count==1);
    u.key('L',true);CHECK(g_cfg.ui_russian && u.count==1);
    u.go(Preferences);
    u.activate(4);u.finish(true);CHECK(u.notice==Notice::FailedImport);
    from=epoch();
    u.activate(5);CHECK(u.prompt==Prompt::Reset);u.key(VK_ESCAPE);CHECK(epoch()==from);
    u.activate(3);u.finish(true);CHECK(u.notice==Notice::Exported);
    u.activate(0);CHECK(!g_cfg.ui_russian);
    u.activate(4);u.finish(true);CHECK(u.notice==Notice::Imported && g_cfg.ui_russian);
    int y=row(2).y+24;
    from=epoch();
    u.pointer(trackX,y,true,false);
    for(int x=trackX;x<=trackX+trackW;x++)u.pointer(x,y,false,false);
    CHECK(u.preview==100 && epoch()==from);
    u.pointer(trackX+trackW,y,false,true);CHECK(g_cfg.ui_volume==100 && epoch()==from+1);
    u.pointer(trackX,y,true,false);u.key(VK_ESCAPE);CHECK(u.drag==None && !u.closing);
    u.pointer(trackX,y,false,true);CHECK(g_cfg.ui_volume==100);
    u.key(VK_LEFT,false,true);CHECK(g_cfg.ui_volume==50);
    u.pointer(trackX,y,true,false);u.pointer(trackX,y,false,true);CHECK(g_cfg.ui_volume==0);
    u.activate(1);CHECK(!g_cfg.ui_sounds && entries[u.list[2]].conflict(g_cfg));
    u.activate(5);u.finish(true);CHECK(u.notice==Notice::Reset && g_cfg.ui_volume==25);
    CHECK(!TurboRestartPending());
    u.go(Graphics);
    u.activate(3);CHECK(TurboRestartPending());u.activate(3);CHECK(!TurboRestartPending());
    u.key('F',true);
    for(auto ch:std::wstring(L"EnableFastJoin"))u.edit(ch);
    CHECK(u.count==1 && g_cfg.enable_fast_join);
    u.activate(0);
    CHECK(!g_cfg.enable_fast_join && u.conflicts>0);
    u.activate(0);CHECK(g_cfg.enable_fast_join);
    u.go(Active);
    CHECK(u.count==u.enabled && !u.conflicts);
    auto first=entries[u.list[0]].toggle;
    int count=u.count;u.activate(0);
    CHECK(u.count==count-1 && !(g_cfg.*first));
    CHECK(TurboResetConfig());
    u.go(Overview);
    auto nav=side(Network);
    auto l=fit(1920,1080,96);
    Input in;
    // Coordinates in a 1280x720 client over a 1920x1080 back buffer.
    int mx=(l.x+nav.x+20)*2/3,my=(l.y+nav.y+20)*2/3;
    in.send({WM_LBUTTONDOWN,int(MAKELONG(mx,my)),false,false});
    in.send({WM_LBUTTONUP,int(MAKELONG(mx,my)),false,false});
    in.drain(u,l,1920,1080,1280,720);CHECK(u.page==Network);
    in.send({WM_MOUSEWHEEL,-120,false,false});
    in.drain(u,l,1920,1080,1280,720);CHECK(u.offset==6);
    in.send({WM_KEYDOWN,'F',true,false});
    in.send({WM_CHAR,L'я',false,false});
    in.drain(u,l,1920,1080,1280,720);
    CHECK(u.page==Search && u.query[0]==L'я');
    for(int i=0;i<10000;i++)in.send({WM_CHAR,L'x',false,false});
    CHECK(in.write-in.read==64);
    in.drain(u,l,1920,1080,1280,720);CHECK(wcslen(u.query)==24);
    u.key(VK_ESCAPE);u.key(VK_ESCAPE);CHECK(u.closing);
    ClickSound::Wave empty,quiet,loud,close;
    ClickSound::generate(empty,0,false);ClickSound::generate(quiet,5,false);
    ClickSound::generate(loud,20,false);ClickSound::generate(close,20,true);
    int low=0,high=0;
    for(int i=0;i<882;i++) {
        CHECK(!empty.pcm[i]);low+=std::abs(quiet.pcm[i]);high+=std::abs(loud.pcm[i]);
    }
    CHECK(low>0 && high>3*low && std::memcmp(loud.pcm,close.pcm,sizeof(close.pcm)));
    CHECK(loud.pcm[0] && close.pcm[0] && quiet.pcm[0]);
    CHECK(!loud.pcm[881] && !close.pcm[881]);
    wchar_t real[MAX_PATH]{};
    std::wcscpy(real,g_moduleDir);
    // The INI cannot be saved to a nonexistent subdirectory.
    std::wcscat(g_moduleDir,L"\\missing");
    u={};u.go(Preferences);
    from=epoch();u.activate(0);CHECK(u.notice==Notice::FailedSave && epoch()==from);
    u.activate(3);u.finish(true);CHECK(u.notice==Notice::FailedExport);
    std::wcscpy(g_moduleDir,real);
    std::puts("Keyboard, scaled mouse, profiles, confirmation, conflict, import/export/reset, errors, locale and PCM passed");
}

void screens() {
    ui::Canvas c;
    ui::Controls u;
    ui::History history;
    telemetry(history);
    CHECK(c.init(1));
    locale(false);
    u.go(ui::Overview);capture(c,u,history,"overview");
    u.go(ui::Profiles);capture(c,u,history,"profiles");
    u.go(ui::Graphics);capture(c,u,history,"graphics");
    u.key('F',true);
    for(auto ch:std::wstring(L"cache"))u.edit(ch);
    capture(c,u,history,"search");
    locale(true);
    u.go(ui::Overview);capture(c,u,history,"overview-ru");
    u.go(ui::Preferences);u.move(2);capture(c,u,history,"preferences-ru");
    u.go(ui::Graphics);u.move(6);capture(c,u,history,"graphics-ru",true);
    u.key(VK_RETURN);capture(c,u,history,"confirm-ru");
    u.key(VK_ESCAPE);u.go(ui::Loading);capture(c,u,history,"loading-ru");
    u.go(ui::Network);capture(c,u,history,"network-ru");
    u.go(ui::Search);
    for(auto ch:std::wstring(L"Кэш"))u.edit(ch);
    capture(c,u,history,"search-ru");
    u.go(ui::Preferences);
    u.activate(4);capture(c,u,history,"import-ru");
    u.finish(false);
    u.go(ui::Engine);u.move(11);capture(c,u,history,"engine-ru");
    u.go(ui::Active);capture(c,u,history,"enabled-ru");
    c.release();
}

unsigned measureCopy() {
    unsigned overflow=0,shrunk=0,checks=0;
    ui::Canvas c;
    ui::Controls u;
    ui::History history;
    telemetry(history);
    for(bool ru:{false,true}) {
        locale(ru);
        for(float scale:{.5f,.625f,.75f,.875f,1.f,1.125f,1.25f,1.375f,1.5f,1.625f,1.75f,1.875f,2.f}) {
            CHECK(c.init(scale));
            for(auto font:c.fonts) {
                auto prev=SelectObject(c.dc,font);
                constexpr wchar_t chars[]=L"ЁёЯяЩщйЪъАаZz";
                WORD glyphs[std::size(chars)-1]{};
                CHECK(GetGlyphIndicesW(c.dc,chars,int(std::size(glyphs)),glyphs,GGI_MARK_NONEXISTING_GLYPHS)!=GDI_ERROR);
                for(auto glyph:glyphs)CHECK(glyph!=0xFFFF);
                SelectObject(c.dc,prev);
            }
            auto show=[&]() {
                ui::View{c,u,history,g_cfg,true}.paint();
                ++checks;
            };
            for(int page=0;page<=int(ui::Active);++page) {
                u.go(ui::Page(page));
                if(page>ui::Profiles && page<ui::PageCount) {
                    for(int i=0;i<u.count;i++) {
                        u.cursor=i;u.offset=i/ui::rows*ui::rows;
                        u.focus=true;
                        show();
                    }
                } else show();
            }
            u.go(ui::Search);
            for(int i=0;i<29;i++) u.edit(L'W');
            CHECK(!u.count && wcslen(u.query)==24);
            show();
            u.go(ui::Preferences);
            for(int i=3;i<=5;i++) {
                u.activate(i);show();u.key(VK_ESCAPE);
            }
            for(auto n:{ui::Notice::FailedSave,ui::Notice::FailedImport,ui::Notice::FailedExport,ui::Notice::Exported}) {
                u.notice=n;u.deadline=1;show();
            }
            u.notice=ui::Notice::No;
            u.go(ui::Graphics);
            u.activate(6);show();u.key(VK_ESCAPE);
            overflow+=c.overflow;shrunk+=c.shrunk;
            c.release();
        }
    }
    std::printf("Copy matrix: %u screens, %u overflow, %u compact font\n",checks,overflow,shrunk);
    return overflow;
}

void d3d() {
    auto* api=Direct3DCreate9(D3D_SDK_VERSION);CHECK(api);
    HWND wnd=CreateWindowExW(0,L"STATIC",L"Turbo offscreen",WS_POPUP,0,0,800,600,nullptr,nullptr,
        GetModuleHandleW(nullptr),nullptr);
    CHECK(wnd && !IsWindowVisible(wnd));
    IDirect3DDevice9* dev=nullptr;
    D3DPRESENT_PARAMETERS pp{};
    pp.BackBufferFormat=D3DFMT_X8R8G8B8;
    pp.BackBufferCount=1;pp.Windowed=TRUE;
    pp.SwapEffect=D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow=wnd;
    pp.PresentationInterval=D3DPRESENT_INTERVAL_IMMEDIATE;
    struct Case {int w,h,dpi;ui::Page page;bool ru;const char* name;};
    for(auto& t:std::initializer_list<Case>{
        {1920,1080,96,ui::Overview,false,"d3d-1080"},
        {2560,1440,120,ui::Graphics,true,"d3d-1440"},
        {3840,2160,192,ui::Profiles,true,"d3d-2160"},
        {1280,720,144,ui::Preferences,true,"d3d-720"},
        {3440,1440,144,ui::Network,false,"d3d-wide"},
        {1024,768,120,ui::Loading,false,"d3d-4x3"}}) {
        pp.BackBufferWidth=t.w;pp.BackBufferHeight=t.h;
        if(!dev) {
            HR(api->CreateDevice(D3DADAPTER_DEFAULT,D3DDEVTYPE_HAL,wnd,
                D3DCREATE_SOFTWARE_VERTEXPROCESSING,&pp,&dev));
            TurboMenu_Toggle();CHECK(TurboMenu_IsOpen());
        } else {
            TurboMenu_OnReset();CHECK(!overlay.tex && !overlay.stateBlock);
            HR(dev->Reset(&pp));
        }
        locale(t.ru);
        constexpr D3DCOLOR base=0xFF293446;
        HR(dev->Clear(0,nullptr,D3DCLEAR_TARGET,base,1,0));
        HR(dev->SetRenderState(D3DRS_ALPHABLENDENABLE,FALSE));
        HR(dev->SetRenderState(D3DRS_STENCILENABLE,TRUE));
        HR(dev->SetRenderState(D3DRS_FILLMODE,D3DFILL_WIREFRAME));
        TurboMenu_Render(dev,wnd);
        overlay.controls.go(t.page);
        telemetry(overlay.frames);
        overlay.transition=GetTickCount64()-500;
        overlay.dpi=t.dpi;overlay.nextDpi=GetTickCount64()+30000;
        TurboMenu_Render(dev,wnd);
        auto layout=ui::fit(t.w,t.h,t.dpi);
        CHECK(overlay.canvas.w==layout.w && overlay.canvas.h==layout.h);
        DWORD old=0;HR(dev->GetRenderState(D3DRS_ALPHABLENDENABLE,&old));CHECK(old==FALSE);
        HR(dev->GetRenderState(D3DRS_STENCILENABLE,&old));CHECK(old==TRUE);
        HR(dev->GetRenderState(D3DRS_FILLMODE,&old));CHECK(old==D3DFILL_WIREFRAME);
        IDirect3DSurface9 *surface=nullptr,*copy=nullptr;
        HR(dev->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,&surface));
        HR(dev->CreateOffscreenPlainSurface(t.w,t.h,pp.BackBufferFormat,D3DPOOL_SYSTEMMEM,&copy,nullptr));
        HR(dev->GetRenderTargetData(surface,copy));
        D3DLOCKED_RECT pixels{};
        HR(copy->LockRect(&pixels,nullptr,D3DLOCK_READONLY));
        auto at=[&](int x,int y){return ((uint32_t*)((char*)pixels.pBits+y*pixels.Pitch))[x]&0xFFFFFF;};
        CHECK(at(0,0)==(base&0xFFFFFF));
        CHECK(at(layout.x+layout.w/2,layout.y+12)==ui::bg);
        CHECK(at(layout.x+10,layout.y+layout.h/2)==ui::rail);
        png(t.name,t.w,t.h,pixels.pBits,pixels.Pitch,false);
        HR(copy->UnlockRect());
        copy->Release();surface->Release();
        std::printf("D3D9 %dx%d dpi %d texture %dx%d state restore + readback passed\n",
            t.w,t.h,t.dpi,layout.w,layout.h);
    }
    TurboMenu_Toggle();
    TurboMenu_Render(dev,wnd);CHECK(overlay.leaving);
    overlay.transition=GetTickCount64()-200;
    TurboMenu_Render(dev,wnd);CHECK(!overlay.shown);
    CHECK(!overlay.tex && !overlay.stateBlock && !overlay.canvas.dc);
    DWORD start=GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS);
    for(int i=0;i<40;i++) {
        TurboMenu_Toggle();
        TurboMenu_Render(dev,wnd);
        CHECK(overlay.tex && overlay.shown && !overlay.controls.dirty);
        overlay.controls.go(ui::Profiles);
        TurboMenu_Render(dev,wnd);
        auto before=overlay.lastPaint;
        for(int j=0;j<10;j++)TurboMenu_Render(dev,wnd);
        CHECK(overlay.lastPaint==before);
        TurboMenu_Toggle();TurboMenu_Render(dev,wnd);
        overlay.transition=GetTickCount64()-200;
        TurboMenu_Render(dev,wnd);
        CHECK(requested.load()==Visibility::Hidden && !overlay.tex && !overlay.stateBlock && !overlay.canvas.dc);
        TurboMenu_Render(reinterpret_cast<void*>(1),wnd);
    }
    DWORD end=GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS);
    std::printf("40 D3D9 open/close cycles, GDI handles %lu -> %lu\n",start,end);
    CHECK(end<=start+1);
    TurboMenu_Shutdown();
    dev->Release();api->Release();DestroyWindow(wnd);
}
} // namespace
int main(int argc,char** argv) {
    HR(CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED));
    directory=argc>1?argv[1]:nullptr;
    wchar_t temp[MAX_PATH];
    swprintf(temp,MAX_PATH,L"dist/ui/session-%lu-%llu",GetCurrentProcessId(),GetTickCount64());
    CHECK(CreateDirectoryW(temp,nullptr));
    auto n=GetFullPathNameW(temp,MAX_PATH,g_moduleDir,nullptr);CHECK(n && n<MAX_PATH);
    CHECK(TurboReloadConfig());
    actions();screens();d3d();CHECK(!measureCopy());
    CoUninitialize();
    std::puts("UI tests passed");
}
