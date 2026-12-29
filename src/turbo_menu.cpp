#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include "ui_view.h"
#include "ui_input.h"

namespace {
// The game thread only publishes requests. The render thread owns all GDI and
// D3D state. A completed close has exactly one atomic read in Present.
enum class Visibility : unsigned char { Hidden, Visible, Closing };
std::atomic<Visibility> requested{Visibility::Hidden};
ui::Input input;

struct MenuVertex {
    float x,y,z,rhw;
    D3DCOLOR color;
    float u,v;
};
constexpr DWORD kMenuFvf=D3DFVF_XYZRHW|D3DFVF_DIFFUSE|D3DFVF_TEX1;

struct Overlay {
    IDirect3DDevice9* device=nullptr;
    IDirect3DTexture9* tex=nullptr;
    IDirect3DStateBlock9* stateBlock=nullptr;
    ui::Controls controls;
    ui::Canvas canvas;
    ui::History frames;
    bool shown=false,leaving=false;
    uint64_t transition=0,lastPaint=0,nextCounter=0;
    int dpi=96;
    uint64_t nextDpi=0;
    bool needsUpload=false;
#ifdef TURBO_RUNTIME
    uint64_t lastEpoch=0;
#endif

    void reset() {
        if(tex) {tex->Release();tex=nullptr;}
        if(stateBlock) {stateBlock->Release();stateBlock=nullptr;}
        device=nullptr;
        nextDpi=lastPaint=nextCounter=0;
        needsUpload=false;
        controls.dirty=true;
    }
    void finish() {
        shown=leaving=false;
        input.reset(controls);
        controls.closing=false;
        controls.prompt=ui::Prompt::No;
        controls.notice=ui::Notice::No;
        controls.feedback=ui::None;
        frames={};
        // Captured state blocks retain the game's texture and buffer references.
        reset();
        canvas.release();
        auto was=Visibility::Closing;
        requested.compare_exchange_strong(was,Visibility::Hidden,std::memory_order_release);
    }
    bool update(bool open,uint64_t tick) {
        if(open && (!shown || leaving)) {
            transition=tick;shown=true;leaving=false;
            controls.go(controls.page==ui::Search?controls.beforeSearch:controls.page);
            input.reset(controls);
            ui::ClickSound::play();
        } else if(!open && !leaving) {
            leaving=true;transition=tick;
            input.reset(controls);
            ui::ClickSound::play(true);
        }
        if(leaving && (tick-transition>=110 || !tex)) {finish();return false;}
        return true;
    }

    bool prepare(IDirect3DDevice9* dev,const ui::Layout& layout) {
        if(device!=dev || layout.scale!=canvas.s) {reset();device=dev;}
        if(!canvas.init(layout.scale)) return false;
        if(!tex) {
            if(FAILED(dev->CreateTexture(canvas.w,canvas.h,1,D3DUSAGE_DYNAMIC,
                D3DFMT_A8R8G8B8,D3DPOOL_DEFAULT,&tex,nullptr)) || !tex)return false;
            controls.dirty=true;
        }
        if(!stateBlock && FAILED(dev->CreateStateBlock(D3DSBT_ALL,&stateBlock)))return false;
        return stateBlock!=nullptr;
    }
    bool paint(uint64_t tick) {
#ifdef TURBO_RUNTIME
        auto epoch=g_configEpoch.load(std::memory_order_acquire);
        if(lastEpoch!=epoch) {
            lastEpoch=epoch;controls.refresh(g_cfg);controls.dirty=true;
        }
#endif
        if(controls.notice!=ui::Notice::No && tick>=controls.deadline) {
            controls.notice=ui::Notice::No;controls.dirty=true;
        }
        if(controls.feedback!=ui::None && tick>=controls.feedbackUntil) {
            controls.feedback=ui::None;controls.dirty=true;
        }
        if(controls.moving!=ui::None && !leaving && (tick>=controls.slideEnd || tick-lastPaint>=24)) {
            if(tick>=controls.slideEnd)controls.moving=ui::None;
            controls.dirty=true;
        }
        if(controls.page==ui::Overview && !leaving) {
            if(frames.sample(tick))controls.dirty=true;
        } else if(frames.count || frames.start) frames={};

        if(!controls.dirty && !leaving && !controls.general() && controls.count && tick>=nextCounter &&
           controls.prompt==ui::Prompt::No) {
            nextCounter=tick+1000;
            wchar_t measured[96]{};
            if(ui::counter(ui::entries[controls.list[controls.cursor]],measured))controls.dirty=true;
        }
        if(controls.dirty && (tick-lastPaint>=16 || controls.drag==ui::None || !lastPaint)) {
            ui::View{canvas,controls,frames,g_cfg,TurboRestartPending()}.paint();
            controls.dirty=false;lastPaint=tick;nextCounter=tick+1000;needsUpload=true;
        }
        if(needsUpload) {
            D3DLOCKED_RECT lock{};
            if(FAILED(tex->LockRect(0,&lock,nullptr,D3DLOCK_DISCARD)))return false;
            canvas.copy(lock.pBits,lock.Pitch);
            if(FAILED(tex->UnlockRect(0)))return false;
            needsUpload=false;
        }
        return true;
    }

    void draw(IDirect3DDevice9* dev,IDirect3DSurface9* backBuf,const D3DSURFACE_DESC& bb,const ui::Layout& layout,uint64_t tick) {
        float t=std::min(1.f,float(tick-transition)/(leaving?110.f:160.f));
        float progress=leaving?1-t*t:1-(1-t)*(1-t)*(1-t);
        int dstX=layout.x,dstY=layout.y+int((1-progress)*8*layout.scale);
        int alpha=int(255*progress);
        float x0 = float(dstX) - 0.5f;
        float y0 = float(dstY) - 0.5f;
        float x1 = x0 + float(layout.w);
        float y1 = y0 + float(layout.h);
        D3DCOLOR col = D3DCOLOR_ARGB(alpha, 255, 255, 255);
        MenuVertex verts[4] = {
            { x0, y0, 0.0f, 1.0f, col, 0.0f, 0.0f },
            { x1, y0, 0.0f, 1.0f, col, 1.0f, 0.0f },
            { x0, y1, 0.0f, 1.0f, col, 0.0f, 1.0f },
            { x1, y1, 0.0f, 1.0f, col, 1.0f, 1.0f },
        };

        IDirect3DSurface9* oldRT = nullptr;
        if(FAILED(dev->GetRenderTarget(0,&oldRT)) || !oldRT) return;
        if(FAILED(stateBlock->Capture())) {oldRT->Release();return;}

        if (SUCCEEDED(dev->BeginScene())) {
            if (FAILED(dev->SetRenderTarget(0,backBuf))) {
                dev->EndScene();oldRT->Release();stateBlock->Apply();return;
            }
            D3DVIEWPORT9 vp{ 0, 0, bb.Width, bb.Height, 0.0f, 1.0f };
            dev->SetViewport(&vp);

            dev->SetVertexShader(nullptr);
            dev->SetPixelShader(nullptr);
            dev->SetFVF(kMenuFvf);
            dev->SetTexture(0, tex);
            dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
            dev->SetRenderState(D3DRS_BLENDOP,D3DBLENDOP_ADD);
            dev->SetRenderState(D3DRS_FILLMODE,D3DFILL_SOLID);
            dev->SetRenderState(D3DRS_CLIPPLANEENABLE,0);
            dev->SetRenderState(D3DRS_WRAP0,0);
            dev->SetRenderState(D3DRS_MULTISAMPLEMASK,0xFFFFFFFFu);
            dev->SetTextureStageState(0,D3DTSS_RESULTARG,D3DTA_CURRENT);
            dev->SetRenderState(D3DRS_STENCILENABLE,FALSE);
            dev->SetTextureStageState(0,D3DTSS_TEXCOORDINDEX,0);
            dev->SetTextureStageState(0,D3DTSS_TEXTURETRANSFORMFLAGS,D3DTTFF_DISABLE);
            dev->SetSamplerState(0,D3DSAMP_SRGBTEXTURE,FALSE);

            dev->SetRenderState(D3DRS_ZENABLE, FALSE);
            dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
            dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
            dev->SetRenderState(D3DRS_LIGHTING, FALSE);
            dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
            dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
            dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
            dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
            dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
            dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
            dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);

            dev->SetTextureStageState(0, D3DTSS_COLOROP,   D3DTOP_MODULATE);
            dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
            dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
            dev->SetTextureStageState(0, D3DTSS_ALPHAOP,   D3DTOP_MODULATE);
            dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
            dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
            dev->SetTextureStageState(1, D3DTSS_COLOROP,   D3DTOP_DISABLE);
            dev->SetTextureStageState(1, D3DTSS_ALPHAOP,   D3DTOP_DISABLE);

            dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
            dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
            dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSU,  D3DTADDRESS_CLAMP);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSV,  D3DTADDRESS_CLAMP);

            dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, verts, sizeof(MenuVertex));
            dev->EndScene();
        }

        if (oldRT) {
            dev->SetRenderTarget(0, oldRT);
            oldRT->Release();
        }
        stateBlock->Apply();

    }
    // Keep the D3D call frame out of Present while F11 is closed.
    __declspec(noinline) void render(IDirect3DDevice9* dev,HWND hWnd,bool open) {
        uint64_t tick=GetTickCount64();
        if(!update(open,tick))return;
        IDirect3DSurface9* surface=nullptr;
        if(FAILED(dev->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,&surface)) || !surface)return;
        D3DSURFACE_DESC bb{};
        if(SUCCEEDED(surface->GetDesc(&bb)) && bb.Width>=496 && bb.Height>=340) {
            if(tick>=nextDpi) {
                dpi=hWnd?int(GetDpiForWindow(hWnd)):96;
                if(!dpi)dpi=96;
                nextDpi=tick+1000;
            }
            auto layout=ui::fit(int(bb.Width),int(bb.Height),dpi);
            controls.now=tick;
            if(!leaving) {
                input.poll(controls,hWnd,layout,int(bb.Width),int(bb.Height));
                if(controls.closing) {
                    controls.closing=false;
                    requested.store(Visibility::Closing,std::memory_order_release);
                }
                if(controls.click) {ui::ClickSound::play();controls.click=false;}
            }
            if(prepare(dev,layout) && paint(tick))draw(dev,surface,bb,layout,tick);
        }
        surface->Release();
    }
};

Overlay overlay;
} // namespace

void TurboMenu_Toggle() {
    auto state=requested.load(std::memory_order_relaxed);
    requested.store(state==Visibility::Visible?Visibility::Closing:Visibility::Visible,
                    std::memory_order_release);
}
bool TurboMenu_IsOpen() {
    return requested.load(std::memory_order_acquire)==Visibility::Visible;
}
bool TurboMenu_Input(HWND window,UINT msg,WPARAM key,LPARAM flags) {
    // A press intercepted before F11 closed still owns its matching release.
    bool open=TurboMenu_IsOpen();
    if(!open && !input.pressWindow && msg!=WM_NCDESTROY)return false;
    return input.message(window,msg,key,flags,open);
}
void TurboMenu_Render(void* device,HWND window) {
    const auto state=requested.load(std::memory_order_acquire);
    if(state==Visibility::Hidden)return;
    if(device)overlay.render(static_cast<IDirect3DDevice9*>(device),window,state==Visibility::Visible);
}
void TurboMenu_OnReset() {overlay.reset();}
void TurboMenu_Shutdown() {
    requested.store(Visibility::Hidden,std::memory_order_release);
    overlay.finish();
}
