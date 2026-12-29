// Offscreen integration test. No game, user INI, foreground window or system audio.
#define TURBO_UI_TEST
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// Only ui::Input sees these stand-ins. No real mouse, capture or focus changes.
namespace ui {
struct MouseFixture {
    HWND foreground=nullptr,capture=nullptr;
    POINT pos{};
    bool visible=true,pressed=false,deny=false;
    int sets=0,releases=0;
} mouse;
auto GetForegroundWindow=[] {return mouse.foreground;};
auto GetCapture=[] {return mouse.capture;};
auto SetCapture=[](HWND h){++mouse.sets;if(!mouse.deny)mouse.capture=h;};
void ReleaseCapture();
auto GetCursorInfo=[](CURSORINFO* c){c->flags=mouse.visible?CURSOR_SHOWING:0;return true;};
auto GetCursorPos=[](POINT* p){*p=mouse.pos;return true;};
auto ScreenToClient=[](HWND,POINT*){return true;};
auto GetClientRect=[](HWND,RECT* r){*r={0,0,1920,1080};return true;};
auto GetAsyncKeyState=[](int vk){return vk==VK_LBUTTON && mouse.pressed?-32768:0;};
auto GetKeyState=GetAsyncKeyState;
}
#include "../src/turbo_menu.cpp"
#include <wincodec.h>
#include <vector>
#include <cstdlib>

TurboStats g_stats;
wchar_t g_moduleDir[MAX_PATH]{};
void EnginePatch_RequestApplyCVars() {}
void TurboLog(const char*,...) {}

// Deterministic backend. Linking the UI fixture never starts a downloader.
namespace updates {
View fixture;
bool visible=false, accept=true;
uint64_t epoch=0;
int sent=0;
Action last{};
bool notify() noexcept {return visible;}
uint64_t revision() noexcept {return epoch;}
View view() noexcept {return fixture;}
bool request(Action a) noexcept {++sent;last=a;return accept;}
}

#define CHECK(x) do{if(!(x)){std::printf("FAILED line %d: %s\n",__LINE__,#x);std::fflush(stdout);std::exit(2);}}while(false)
#define HR(x) do{HRESULT hres=(x);if(FAILED(hres)){std::printf("HRESULT %08lx line %d: %s\n",hres,__LINE__,#x);std::exit(3);}}while(false)

void ui::ReleaseCapture() {
    auto h=mouse.capture;
    CHECK(h);
    mouse.capture=nullptr;++mouse.releases;
    CHECK(!TurboMenu_Input(h,WM_CAPTURECHANGED,0,0));
}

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
    g_stats.dxvk_active=g_cfg.use_dxvk;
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
    in.drain(u,l,1920,1080,1280,720);CHECK(wcslen(u.query)==std::size(u.query)-1);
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

void mouseRelay() {
    using namespace ui;
    auto h=reinterpret_cast<HWND>(1);
    auto other=reinterpret_cast<HWND>(2);
    auto layout=fit(1920,1080,96);
    auto& u=overlay.controls;
    auto poll=[&]{input.poll(u,h,layout,1920,1080);};
    auto send=[&](UINT m,WPARAM k=0){return TurboMenu_Input(h,m,k,MAKELPARAM(mouse.pos.x,mouse.pos.y));};
    mouse.foreground=h;
    mouse.pos={layout.x+trackX,layout.y+row(2).y+24};
    CHECK(!send(WM_LBUTTONDOWN,MK_LBUTTON));
    TurboMenu_Toggle();
    CHECK(overlay.update(true,0));
    u.go(Preferences);
    CHECK(!send(WM_LBUTTONUP) && !mouse.sets);
    mouse.visible=false;
    CHECK(!send(WM_LBUTTONDOWN,MK_LBUTTON) && !mouse.sets);
    mouse.visible=true;
    CHECK(!send(WM_LBUTTONUP));
    auto begin=[&](UINT m=WM_LBUTTONDOWN) {
        mouse.pressed=true;
        mouse.pos.x=layout.x+trackX;
        CHECK(send(m,MK_LBUTTON));
        poll();
        CHECK(input.held && u.drag==2 && u.preview==0);
    };
    auto cancelled=[&] {
        poll();
        CHECK(!input.held && u.held==None && u.drag==None);
    };
    begin();
    CHECK(mouse.capture==h && mouse.sets==1);
    mouse.pos.x=2000;mouse.pressed=false;
    poll(); // physical release slightly ahead of the queued Windows message
    CHECK(u.preview==0);
    mouse.visible=false;
    CHECK(send(WM_LBUTTONUP) && !mouse.capture && mouse.releases==1);
    mouse.visible=true;
    cancelled();
    CHECK(g_cfg.ui_volume==100 && !send(WM_LBUTTONUP));
    auto epoch=g_configEpoch.load();
    begin(WM_LBUTTONDBLCLK);
    mouse.capture=other;
    CHECK(!send(WM_CAPTURECHANGED) && mouse.capture==other && mouse.releases==1);
    cancelled();
    CHECK(!send(WM_LBUTTONDOWN,MK_LBUTTON) && !send(WM_LBUTTONUP));
    mouse.capture=h; // existing engine capture
    begin();
    CHECK(!send(WM_CANCELMODE) && mouse.capture==h && mouse.releases==1);
    cancelled();
    mouse.capture=nullptr;
    for(UINT msg:{WM_CANCELMODE,WM_KILLFOCUS,WM_NCDESTROY}) {
        begin();
        for(int i=0;i<100;++i)input.send({WM_CHAR,'x',false,false});
        CHECK(!send(msg) && !mouse.capture);
        cancelled();
    }
    mouse.deny=true;
    begin();
    mouse.pos.x+=trackW;mouse.pressed=false;
    poll();cancelled();
    CHECK(!mouse.capture && g_configEpoch.load()==epoch);
    CHECK(send(WM_LBUTTONUP));poll();
    CHECK(g_configEpoch.load()==epoch);
    mouse.deny=false;
    begin();
    mouse.pressed=false;
    CHECK(send(WM_KEYDOWN,VK_TAB) && !mouse.capture);
    cancelled();
    CHECK(u.page!=Preferences);
    u.go(Preferences);
    begin();
    mouse.pressed=false;
    CHECK(!send(WM_MOUSEMOVE) && !mouse.capture);
    cancelled();
    begin();
    TurboMenu_Toggle();
    CHECK(send(WM_LBUTTONUP) && !mouse.capture && !send(WM_LBUTTONUP));
    TurboMenu_Shutdown();
    CHECK(!input.held && u.drag==None && g_configEpoch.load()==epoch);
    mouse={};
    CHECK(TurboResetConfig());
    std::puts("Mouse relay: paired capture, outside release, lost button, cancel, overflow and closed F11 passed");
}

void catalog() {
    using namespace ui;
    Controls u;
    auto find=[&](const wchar_t* key) -> const Entry& {
        u.go(Overview);u.go(Search);
        for(auto ch:std::wstring(key))u.edit(ch);
        CHECK(u.count && !std::wcscmp(entries[u.list[0]].meta().key,key));
        return entries[u.list[0]];
    };
    struct Field {BoolField toggle;IntField number;};
    constexpr Field fields[]={
#define BOOL_FIELD(section,key,id,policy) {&TurboConfig::id,nullptr},
#define INT_FIELD(section,key,id,policy,lo,hi) {nullptr,&TurboConfig::id},
#include "../src/settings.def"
#undef INT_FIELD
#undef BOOL_FIELD
    };
    CHECK(entryCount==std::size(fields)+3);
    for(auto field:fields) {
        int found=0;
        for(auto& e:entries) {
            if(field.toggle!=e.toggle || field.number!=e.number)continue;
            ++found;
            auto meta=e.meta();
            CHECK(*meta.key && *meta.section && *e.title.en && *e.title.ru && *e.desc.en && *e.desc.ru);
            CHECK(&find(meta.key)==&e);
            u.go(e.page);
            int seen=0;
            for(int i=0;i<u.count;++i)seen+=(&entries[u.list[i]]==&e);
            CHECK(seen==1);
            if(slider(e)) {
                int last=meta.lo;
                for(int x=-5;x<=trackW+5;++x) {
                    int v=valueFor(e,trackX+x);
                    CHECK(v>=last && v<=meta.hi);
                    CHECK(positionFor(e,v)>=0 && positionFor(e,v)<=trackW);
                    last=v;
                }
                CHECK(valueFor(e,trackX)==meta.lo && last==meta.hi);
            }
        }
        CHECK(found==1);
    }
    for(auto p:{TurboPreset::Balanced,TurboPreset::MaxFPS,TurboPreset::Custom,TurboPreset::Quality}) {
        CHECK(TurboSelectPreset(p));
        u.go(Active);CHECK(!u.conflicts && u.count==u.enabled);
        for(auto& e:entries) {
            if(p==TurboPreset::Quality && (e.flags&Visual))CHECK(!e.enabled(g_cfg) && e.customRequired(g_cfg));
            if(e.flags&CustomOnly)CHECK(e.customRequired(g_cfg)==(p!=TurboPreset::Custom));
        }
    }
    auto cfg=g_cfg;
    cfg.enable_server_browser_turbo=cfg.modernConsole=cfg.enable_hotkeys=false;
    CHECK(TurboApplyConfig(cfg));
    const auto& dep=find(L"PopulatedFirst");
    CHECK(!u.conflicts && dep.issue(g_cfg).status==Entry::Idle && !dep.active(g_cfg));
    u.key(VK_RETURN,true);
    CHECK(u.page==Network && entries[u.list[u.cursor]].toggle==&TurboConfig::enable_server_browser_turbo);
    find(L"PopulatedFirst");
    u.pointer(834,row(0).y+20,true,false);u.pointer(834,row(0).y+20,false,true);
    CHECK(u.page==Network && entries[u.list[u.cursor]].toggle==&TurboConfig::enable_server_browser_turbo);
    CHECK(g_cfg.server_browser_populated_first && !g_cfg.enable_server_browser_turbo);
    find(L"EnableHotkeys");u.key(VK_RETURN);CHECK(g_cfg.enable_hotkeys);
    u.key(VK_RETURN);CHECK(u.prompt==Prompt::Hotkeys);
    u.key(VK_RETURN);CHECK(g_cfg.enable_hotkeys);
    u.key(VK_RETURN);u.key(VK_RIGHT);u.key(VK_RETURN);CHECK(!g_cfg.enable_hotkeys);
    CHECK(TurboResetConfig() && TurboSelectPreset(TurboPreset::Balanced));
    find(L"ParallelProjection");u.key(VK_LEFT);
    CHECK(g_cfg.parallel_projection==0 && u.conflicts==1);
    u.go(Active);
    CHECK(entries[u.list[0]].toggle==&TurboConfig::native_prop_commands);
    u.pointer(892,562,true,false);u.pointer(892,562,false,true);
    CHECK(u.page==Graphics && entries[u.list[u.cursor]].kind==Kind::Projection);
    auto pos=u.cursor;
    u.key('F',true);u.edit(L'Я');u.key(VK_ESCAPE);CHECK(u.page==Graphics && u.cursor==pos);
    u.key(VK_RIGHT);CHECK(!u.conflicts && g_cfg.parallel_projection==1);
    CHECK(TurboResetConfig());
    const auto& trim=find(L"TrimMaterialUploads");
    auto gfx=g_cfg;gfx.use_dxvk=true;
    g_stats.dxvk_active=false;
    CHECK(trim.issue(gfx).status==Entry::Idle);
    g_stats.dxvk_active=true;
    CHECK(trim.active(gfx));
    gfx.enable_shader_const_cache=false;
    CHECK(trim.issue(gfx).parent==&TurboConfig::enable_shader_const_cache && !trim.active(gfx));
    g_stats.dxvk_active=g_cfg.use_dxvk;
    find(L"ThreadPoolMaxThreads");
    u.key(VK_RIGHT);CHECK(g_cfg.threadpool_max_threads==4 && TurboRestartPending());
    u.key(VK_LEFT);CHECK(!g_cfg.threadpool_max_threads && !TurboRestartPending());
    u.key(VK_RETURN);u.edit('2');u.key(VK_RETURN);CHECK(u.entering && u.invalid);
    u.key(VK_ESCAPE);CHECK(!u.entering && !g_cfg.threadpool_max_threads);
    find(L"NetRate");
    auto epoch=g_configEpoch.load();
    int y=row(0).y+24;
    u.pointer(890,y,true,false);u.pointer(890,y,false,true);
    CHECK(u.entering && u.drag==None);
    for(auto ch:std::wstring(L"9999999"))u.edit(ch);
    u.key(VK_RETURN);CHECK(u.entering && u.invalid && g_configEpoch.load()==epoch);
    u.edit(VK_BACK);u.key(VK_RETURN);
    CHECK(!u.entering && g_cfg.net_rate==999999 && g_configEpoch.load()==epoch+1);
    CHECK(g_cfg.net_splitpacket_maxrate==524288 && TurboReloadConfig() && g_cfg.net_rate==999999);
    find(L"FpsMax");u.key(VK_RETURN);u.edit('-');u.edit('2');u.key(VK_RETURN);
    CHECK(g_cfg.fps_max==-2 && !TurboRestartPending());
    CHECK(TurboResetConfig());
    History h;
    h.sample(100);h.sample(225);h.sample(350);h.sample(600);
    CHECK(h.count==2 && h.duration()==.5f);
    h.sample(3000);CHECK(h.count==0);
    std::printf("Catalog: %zu schema fields, exact search, page reachability, dependencies, ranges, persistent numeric entry and F11 guard passed\n",std::size(fields));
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
    u.go(ui::Engine);u.move(10);capture(c,u,history,"engine-ru");
    u.go(ui::Cpu);u.move(1);capture(c,u,history,"processor-ru");
    u.go(ui::Lua);u.move(7);capture(c,u,history,"lua-ru");
    u.go(ui::Network);u.move(13);u.key(VK_RETURN);
    for(auto ch:std::wstring(L"1048576"))u.edit(ch);
    capture(c,u,history,"exact-ru");
    CHECK(TurboSelectPreset(TurboPreset::Balanced));
    u.go(ui::Graphics);u.move(13);u.key(VK_LEFT);
    u.go(ui::Active);capture(c,u,history,"conflict-ru",true);
    CHECK(TurboResetConfig());locale(true);
    auto cfg=g_cfg;
    cfg.enable_server_browser_turbo=cfg.modernConsole=cfg.enable_hotkeys=cfg.log_stats=false;
    CHECK(TurboApplyConfig(cfg));
    u.go(ui::Overview);u.notice=ui::Notice::No;
    history={};history.append(1.25f);history.append(1.05f);
    capture(c,u,history,"overview-start-ru");
    CHECK(TurboResetConfig());locale(true);
    u.go(ui::Active);capture(c,u,history,"enabled-ru");
    c.release();
}

void mockRelease(ui::Phase phase,bool ru);
constexpr int phaseCount=1+int(ui::Phase::Cancelled);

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
                if(!u.general() && page<ui::PageCount) {
                    for(int i=0;i<u.count;i++) {
                        u.cursor=i;u.offset=i/ui::rows*ui::rows;
                        u.focus=true;
                        show();
                        auto& e=ui::entries[u.list[i]];
                        if(ui::slider(e)) {
                            u.beginEntry();u.edit('9');u.invalid=true;show();
                            u.key(VK_ESCAPE);
                        }
                    }
                } else show();
            }
            u.go(ui::Updates);
            for(int i=0;i<phaseCount;++i) {
                mockRelease(ui::Phase(i),ru);
                updates::fixture.experimental=true;
                u.syncUpdates();
                show();
                if(i==int(ui::Phase::Ready)) {
                    u.activate(u.update.index(ui::UpdateAction::Restart));
                    show();u.key(VK_ESCAPE);
                }
            }
            u.go(ui::Search);
            for(int i=0;i<69;i++) u.edit(L'W');
            CHECK(!u.count && wcslen(u.query)==std::size(u.query)-1);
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
            u.go(ui::Preferences);u.activate(9);show();u.key(VK_ESCAPE);
            overflow+=c.overflow;shrunk+=c.shrunk;
            c.release();
        }
    }
    std::printf("Copy matrix: %u screens, %u overflow, %u compact font\n",checks,overflow,shrunk);
    return overflow;
}

void mockRelease(ui::Phase phase,bool ru) {
    using P=ui::Phase;
    auto& v=updates::fixture;
    v={};v.phase=phase;
    if(phase==P::Available || phase==P::Ready || phase==P::Downloading || phase==P::Later ||
       phase==P::Skipped || phase==P::Scheduled) {
        std::strcpy(v.version,"7.0.1");
        std::strcpy(v.date,"2026-12-29");
        v.size=12540000;
        std::strcpy(v.notes,ru?
            "• Обновлён график времени кадра.\r\n"
            "• Добавлено переключение языка прямо в меню.\n"
            "• Изменения профиля сохраняются при переустановке. Профили из старых версий можно импортировать через меню настроек.\n"
            "• Исправлена отрисовка коротких серий на графике.\n\nПодробности в журнале."
            :
            "• Revised the frame time chart.\r\n"
            "• Switch languages without leaving the menu.\n"
            "• Keep profile changes across reinstalls. You can also import profiles from older versions through Preferences.\n"
            "• Fixed rendering of short sequences in the frame time chart.\n\nSee the log for details.");
    }
    ++updates::epoch;
}

void updateMatrix() {
    using namespace ui;
    using A=UpdateAction;
    using P=Phase;
    int screens=0,buttons=0;
    auto& v=updates::fixture;
    for(bool ru:{false,true})for(int h:{1080,1440}) {
        int w=h*16/9;
        auto layout=fit(w,h,h==1080?96:120);
        locale(ru);
        auto configEpoch=g_configEpoch.load();
        Canvas c;
        Controls u;
        History frames;
        Input in;
        CHECK(c.init(layout.scale));
        auto click=[&](Rect box) {
            int x=layout.x+c.p(box.x+box.w/2),y=layout.y+c.p(box.y+box.h/2);
            for(UINT m:{WM_LBUTTONDOWN,WM_LBUTTONUP})in.send({m,int(MAKELONG(x,y)),false,false});
            in.drain(u,layout,w,h,w,h);
        };
        u.go(Overview);click(side(Updates));CHECK(u.page==Updates);
        u.key(VK_TAB);CHECK(u.page==Overview);
        u.key(VK_TAB,false,true);CHECK(u.page==Updates);
        u.key('F',true);CHECK(u.page==Search);
        u.key(VK_ESCAPE);CHECK(u.page==Updates);
        for(int i=0;i<phaseCount;i++) {
            mockRelease(P(i),ru);
            bool available=v.phase==P::Available,ready=v.phase==P::Ready;
            bool busy=v.phase==P::Checking || v.phase==P::Downloading || v.phase==P::Scheduled ||
                      v.phase==P::Unmanaged || v.phase==P::Recovering;
            if(i%2)v.experimental=true;
            if(i%3==0)v.automatic=false;
            u.syncUpdates();
            CHECK(u.count==(available?6:busy?0:3));
            CHECK((u.update.index(A::Check)!=None)==(!ready && !busy));
            CHECK((u.update.index(A::Download)!=None)==available);
            CHECK((u.update.index(A::Restart)!=None)==ready);
            CHECK((u.update.index(A::AfterExit)!=None)==ready);
            auto render=[&](const char* suffix=nullptr) {
                if(suffix) {
                    char name[128]{};
                    std::snprintf(name,sizeof(name),"update-%s-%d-%s",ru?"ru":"en",h,suffix);
                    capture(c,u,frames,name);
                } else View{c,u,frames,g_cfg,true}.paint();
                ++screens;
            };
            render(available?"available":ready?"ready":v.phase==P::Offline?"offline":
                   v.phase==P::Recovering?"recovering":v.phase==P::Cancelled?"cancelled":nullptr);
            if(available || ready || v.phase==P::Downloading) {
                CHECK(u.update.lines.size()>=7 && u.update.lines[0].starts_with(L"• "));
                CHECK(u.update.lines.back()==(ru?L"Подробности в журнале.":L"See the log for details."));
                CHECK(u.update.first==0 && u.update.more());
                click(notesNext);CHECK(u.update.first==5);render();
                click(notesPrev);CHECK(!u.update.first);
                in.send({WM_MOUSEWHEEL,-120,false,false});
                in.drain(u,layout,w,h,w,h);
                CHECK(u.update.first==5);
                u.key(VK_PRIOR);CHECK(!u.update.first);
                u.key(VK_NEXT);CHECK(u.update.first==5);
                u.key(VK_PRIOR);
            }
            for(int id=0;id<u.count;id++) {
                auto [action,r]=u.update.buttons[id];
                CHECK(u.hit(r.x+1,r.y+1)==id && u.hit(r.x+r.w-1,r.y+r.h-1)==id);
                int before=updates::sent;
                click(r);
                if(action==A::Restart) {
                    CHECK(u.prompt==Prompt::Restart && !u.confirm && updates::sent==before);
                    render("restart");
                    u.key(VK_RETURN);CHECK(u.prompt==Prompt::No && updates::sent==before);
                    click(r);u.key(VK_ESCAPE);CHECK(updates::sent==before);
                    click(r);click(yesBox);
                }
                CHECK(updates::sent==before+1 && updates::last==action);
                ++buttons;
                u.key(VK_RIGHT);u.key(VK_LEFT);
                CHECK(u.cursor==id);
                render();
                u.key(VK_RETURN);
                if(action==A::Restart){u.key(VK_RIGHT);u.key(VK_RETURN);}
                CHECK(updates::sent==before+2 && updates::last==action);
            }
        }
        mockRelease(P::Available,ru);
        updates::accept=false;
        u.syncUpdates();u.activate(u.update.index(A::Download));
        CHECK(u.notice==Notice::FailedRequest);
        View{c,u,frames,g_cfg,true}.paint();
        updates::accept=true;
        int before=updates::sent;
        auto r=u.update.buttons[u.update.index(A::Skip)].box;
        u.pointer(r.x+1,r.y+1,true,false);
        mockRelease(P::Ready,ru);u.syncUpdates();
        u.pointer(r.x+1,r.y+1,false,true);
        CHECK(updates::sent==before);
        u.pointer(0,0,false,false);
        u.key(VK_RETURN);
        CHECK(u.focus && updates::sent==before);
        u.activate(u.update.index(A::Restart));
        CHECK(u.prompt==Prompt::Restart);
        mockRelease(P::Checking,ru);
        u.activate(Accept);CHECK(updates::sent==before);
        u.syncUpdates();CHECK(!u.count);
        u.key(VK_RETURN);CHECK(updates::sent==before);
        mockRelease(P::Available,ru);
        std::memset(v.version,'W',sizeof(v.version)-1);
        std::memset(v.notes,'W',sizeof(v.notes)-1);
        u.syncUpdates();
        View{c,u,frames,g_cfg,false}.paint();
        size_t letters=0;
        for(auto& s:u.update.lines)letters+=s.size();
        CHECK(letters==8192 && u.update.more());
        while(u.update.more()) {
            u.key(VK_NEXT);
            View{c,u,frames,g_cfg,false}.paint();
        }
        CHECK(u.update.first+5>=int(u.update.lines.size()));
        *v.notes=0;++updates::epoch;
        u.syncUpdates();
        View{c,u,frames,g_cfg,false}.paint();
        CHECK(!u.update.first && !u.update.more() && u.update.lines.empty());
        CHECK(g_configEpoch==configEpoch);
        CHECK(!c.overflow && !c.shrunk);
        c.release();
    }
    mockRelease(P::Idle,false);
    std::printf("Updates: %d phases x RU/EN x 1080/1440, %d layouts and %d button pairs (mouse + keys), wrapping, paging, stale and rejected requests passed\n",
                phaseCount,screens,buttons);
}

void updateOverlay(HWND wnd,IDirect3DDevice9* dev,D3DPRESENT_PARAMETERS& pp) {
    using namespace ui;
    constexpr D3DCOLOR base=0xFF293446;
    int notices=0;
    CHECK(!TurboMenu_IsOpen() && !overlay.tex);
    auto cfg=g_cfg;
    cfg.enable_hotkeys=false;CHECK(TurboApplyConfig(cfg));
    mockRelease(Phase::Available,false);
    updates::visible=true;
    TurboMenu_Render(reinterpret_cast<void*>(1),wnd);
    CHECK(!overlay.toast && !overlay.tex);
    cfg.enable_hotkeys=true;CHECK(TurboApplyConfig(cfg));
    for(int h:{1080,1440}) {
        int w=h*16/9, dpi=h==1080?96:120;
        pp.BackBufferWidth=w;pp.BackBufferHeight=h;
        TurboMenu_OnReset();HR(dev->Reset(&pp));
        for(bool ru:{false,true})for(auto phase:{Phase::Available,Phase::Ready}) {
            locale(ru);
            mockRelease(phase,ru);
            overlay.controls.go(Overview);
            HR(dev->Clear(0,nullptr,D3DCLEAR_TARGET,base,1,0));
            int sent=updates::sent;
            auto layout=fit(w,h,dpi),box=toastFit(w,h,layout.scale);
            auto render=[&]() {
                overlay.dpi=dpi;overlay.nextDpi=GetTickCount64()+30000;
                TurboMenu_Render(dev,wnd);
            };
            updates::visible=true;
            render();
            CHECK(!TurboMenu_IsOpen() && !overlay.shown && overlay.toast);
            CHECK(!TurboMenu_Input(wnd,WM_KEYDOWN,VK_RETURN,0));
            CHECK(!TurboMenu_Input(wnd,WM_MOUSEWHEEL,MAKEWPARAM(0,WHEEL_DELTA),0));
            CHECK(!TurboMenu_Input(wnd,WM_LBUTTONDOWN,MK_LBUTTON,0));
            CHECK(!input.pressWindow && !input.held && !input.ready);
            CHECK(overlay.canvas.w==box.w && overlay.canvas.h==box.h);
            CHECK(!overlay.canvas.overflow && !overlay.canvas.shrunk);
            auto paint=overlay.lastPaint;
            overlay.transition=GetTickCount64()-300;
            render();CHECK(overlay.lastPaint==paint);
            IDirect3DSurface9 *surface=nullptr,*copy=nullptr;
            HR(dev->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,&surface));
            HR(dev->CreateOffscreenPlainSurface(w,h,pp.BackBufferFormat,D3DPOOL_SYSTEMMEM,&copy,nullptr));
            HR(dev->GetRenderTargetData(surface,copy));
            D3DLOCKED_RECT pixels{};
            HR(copy->LockRect(&pixels,nullptr,D3DLOCK_READONLY));
            auto row=[&](int y){return reinterpret_cast<uint32_t*>(static_cast<char*>(pixels.pBits)+pixels.Pitch*y);};
            CHECK((row(h/2)[w/2]&0xFFFFFF)==(base&0xFFFFFF));
            CHECK((row(box.y+10)[box.x+box.w/2]&0xFFFFFF)==rail);
            CHECK((row(box.y+box.h)[box.x+box.w/2]&0xFFFFFF)==(base&0xFFFFFF));
            char name[120]{};
            std::snprintf(name,sizeof(name),"toast-%s-%d-%s",ru?"ru":"en",h,phase==Phase::Available?"available":"ready");
            png(name,box.w,box.h,row(box.y)+box.x,pixels.Pitch,false);
            HR(copy->UnlockRect());copy->Release();surface->Release();
            ++notices;
            // An expired card must free the texture without opening F11.
            updates::visible=false;render();CHECK(!overlay.tex && !overlay.canvas.dc && !overlay.toast);
            updates::visible=true;render();CHECK(overlay.toast);
            TurboMenu_Toggle();render();
            CHECK(TurboMenu_IsOpen() && !overlay.toast && overlay.controls.page==Updates);
            CHECK(overlay.canvas.w==layout.w && overlay.canvas.h==layout.h);
            CHECK(overlay.controls.update.data.phase==phase);
            CHECK(!overlay.canvas.overflow && !overlay.canvas.shrunk);
            TurboMenu_Toggle();render();
            overlay.transition=GetTickCount64()-300;
            render();CHECK(!overlay.shown && !overlay.tex);
            render();CHECK(!overlay.toast && !overlay.tex && !TurboMenu_IsOpen());
            CHECK(updates::sent==sent);
        }
    }
    updates::visible=false;
    mockRelease(Phase::Idle,false);
    std::printf("Updates: %d D3D9 notice readbacks, no input capture, expiry, F11 details, duplicate suppression and disabled F11 passed\n",notices);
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
    updateOverlay(wnd,dev,pp);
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
    actions();mouseRelay();catalog();screens();updateMatrix();d3d();CHECK(!measureCopy());
    CoUninitialize();
    std::puts("UI tests passed");
}
