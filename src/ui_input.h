#pragma once
#include "ui_controls.h"
#include <atomic>
#include <mmsystem.h>

namespace ui {

// Synthetic, non-musical mechanical click. One immutable PCM buffer per level.
// SND_NOSTOP never interrupts another PlaySound effect in the game process.
struct ClickSound {
    struct Wave {
        char riff[4]={'R','I','F','F'};
        uint32_t total=36+882*2;
        char wave[8]={'W','A','V','E','f','m','t',' '};
        uint32_t size=16;
        uint16_t format=1, channels=1;
        uint32_t rate=44100,bytes=88200;
        uint16_t align=2,bits=16;
        char data[4]={'d','a','t','a'};
        uint32_t samples=882*2;
        int16_t pcm[882]{};
    };
    static_assert(sizeof(Wave)==44+882*2);
    static void generate(Wave& w,int level,bool down) {
        uint32_t seed=45731;
        float smooth=0;
        for(int i=0;i<882;i++) {
            seed=seed*1664525u+1013904223u;
            float x=float(seed>>16)-32768;
            smooth+=(x-smooth)*(down?.18f:.33f);
            float tail=1.f-float(i)/882;
            w.pcm[i]=int16_t(smooth*tail*tail*tail*float(level)*.045f);
        }
    }
    static void play(bool down=false) {
        auto& cfg=g_cfg;
        if(!cfg.ui_sounds || cfg.ui_volume<=0)return;
        int level=std::clamp((cfg.ui_volume+2)/5,1,20);
        static Wave bank[2][21];
        auto& w=bank[int(down)][level];
        if(!w.pcm[0])generate(w,level,down);
#ifndef TURBO_UI_TEST
        PlaySoundW(reinterpret_cast<LPCWSTR>(&w),nullptr,SND_MEMORY|SND_ASYNC|SND_NOSTOP|SND_NODEFAULT);
#endif
    }
};

// Single game window producer, Present consumer. Never paint or write files
// while the engine is dispatching a window message. Ignore overflow safely.
struct Input {
    struct Event {UINT msg; int key; bool ctrl,shift;};
    std::atomic<unsigned> read{0},write{0};
    std::atomic<bool> routed{false};
    Event queue[64]{};
    int mouseX=-1,mouseY=-1;
    bool held=false,missingUp=false;
    bool previous[256]{};
    bool ready=false;

    // WndProc only. The game may already own capture on the same HWND.
    HWND pressWindow=nullptr;
    bool ownCapture=false;

    void send(Event e) {
        auto w=write.load(std::memory_order_relaxed);
        // Reserve room for the matching release/cancel, even under key repeat.
        if (w-read.load(std::memory_order_acquire)>=std::size(queue)-(pressWindow?1:0)) return;
        queue[w%std::size(queue)]=e;
        write.store(w+1,std::memory_order_release);
    }
    void endPress(UINT reason,LPARAM pos=0) {
        HWND h=pressWindow;
        bool release=ownCapture && reason!=WM_CAPTURECHANGED && GetCapture()==h;
        // ReleaseCapture synchronously re-enters WndProc with WM_CAPTURECHANGED.
        pressWindow=nullptr;ownCapture=false;
        send({reason,int(pos),false,false});
        if(release)ReleaseCapture();
    }
    __declspec(noinline) bool message(HWND h,UINT m,WPARAM k,LPARAM l,bool open) {
        if(m==WM_NCDESTROY)routed.store(false);
        else if(open)routed.store(true,std::memory_order_relaxed);
        if(pressWindow && pressWindow==h) {
            if(m==WM_LBUTTONUP) {
                endPress(open?WM_LBUTTONUP:WM_CANCELMODE,l);
                return true;
            }
            // GetKeyState follows this thread's queue. Cancel before dispatching
            // the first key if the button went up without an observed release.
            bool lost=(m==WM_MOUSEMOVE && !(k&MK_LBUTTON)) ||
                      (m==WM_KEYDOWN && GetKeyState(VK_LBUTTON)>=0);
            if(lost || m==WM_CAPTURECHANGED || m==WM_CANCELMODE || m==WM_KILLFOCUS ||
               m==WM_NCDESTROY || m==WM_LBUTTONDOWN || m==WM_LBUTTONDBLCLK)
                endPress(m==WM_CAPTURECHANGED?WM_CAPTURECHANGED:WM_CANCELMODE);
        }
        if(!open)return false;
        if(m==WM_MOUSEWHEEL) {
            send({m,GET_WHEEL_DELTA_WPARAM(k),false,false});return true;
        }
        if(m==WM_LBUTTONDOWN || m==WM_LBUTTONDBLCLK) {
            CURSORINFO ci{};ci.cbSize=sizeof(ci);
            if(!h || h!=GetForegroundWindow() || !GetCursorInfo(&ci) || !(ci.flags&CURSOR_SHOWING))return false;
            HWND prior=GetCapture();
            if(prior && prior!=h)return false;
            if(!prior)SetCapture(h);
            ownCapture=!prior && GetCapture()==h;
            pressWindow=h;
            send({WM_LBUTTONDOWN,int(l),false,false});
            return true;
        }
        if(m!=WM_KEYDOWN && m!=WM_KEYUP && m!=WM_CHAR)return false;
        if(m!=WM_CHAR && (k==VK_F11 || k==VK_F12 || k==VK_LWIN || k==VK_RWIN ||
            k==VK_MENU || k==VK_CONTROL || k==VK_SHIFT))return false;
        if(m==WM_KEYUP) return false; // Allow release of keys already held before F11.
        // Do not let keyboard repeat trigger synchronous INI writes every few ms.
        if(m==WM_KEYDOWN && (l&(1<<30)) && k!=VK_UP && k!=VK_DOWN)return true;
        if(m==WM_CHAR && (k<32 && k!=VK_BACK))return true;
        if(h!=GetForegroundWindow())return false;
        send({m,int(k),GetKeyState(VK_CONTROL)<0,GetKeyState(VK_SHIFT)<0});
        return true;
    }
    void reset(Controls& u) {
        read.store(write.load(std::memory_order_acquire),std::memory_order_release);
        held=ready=missingUp=false;mouseX=mouseY=-1;u.cancelPointer();
    }

    static int scaled(int a,int extent,int target) { return MulDiv(a,target,extent); }

    void drain(Controls& u,const Layout& layout,int w,int h,int clientW,int clientH) {
        auto r=read.load(std::memory_order_relaxed);
        auto end=write.load(std::memory_order_acquire);
        while(r!=end) {
            Event e=queue[r++%std::size(queue)];
            if(u.closing)continue;
            if(e.msg==WM_KEYDOWN)u.key(e.key,e.ctrl,e.shift);
            if(e.msg==WM_CHAR && !e.ctrl)u.edit(wchar_t(e.key));
            if(e.msg==WM_MOUSEWHEEL && e.key)u.step(e.key>0?-1:1);
            if(e.msg==WM_CANCELMODE || e.msg==WM_CAPTURECHANGED) {u.cancelPointer();held=missingUp=false;}
            if(e.msg==WM_LBUTTONDOWN || e.msg==WM_LBUTTONUP) {
                if(e.msg==WM_LBUTTONUP && !held)continue;
                missingUp=false;
                held=e.msg==WM_LBUTTONDOWN;
                mouseX=layout.localX(scaled(short(LOWORD(e.key)),clientW,w));
                mouseY=layout.localY(scaled(short(HIWORD(e.key)),clientH,h));
                u.pointer(mouseX,mouseY,held,!held);
            }
        }
        read.store(r,std::memory_order_release);
    }

    // The game may keep its native console. In that case its WndProc has no
    // menu relay. Use only focused game controls and the active search layout.
    void fallback(Controls& u,HWND h) {
        auto down=[](int key){return (GetAsyncKeyState(key)&0x8000)!=0;};
        bool ctrl=down(VK_CONTROL),shift=down(VK_SHIFT);
        auto edge=[&](int vk) {
            bool value=down(vk);
            bool changed=ready && value && !previous[vk];
            previous[vk]=value;
            return changed;
        };
        for(int key:{VK_UP,VK_DOWN,VK_LEFT,VK_RIGHT,VK_RETURN,VK_TAB,VK_ESCAPE,VK_PRIOR,VK_NEXT,VK_SPACE})
            if(edge(key)) {
                if(key==VK_SPACE && u.typing)u.edit(L' ');
                else u.key(key,ctrl,shift);
            }
        if(ctrl) {
            for(int key:{'F','L'})if(edge(key))u.key(key,true,shift);
        } else if(u.typing || u.entering) {
            if(edge(VK_BACK))u.edit(VK_BACK);
            if(u.entering) {
                for(int vk=VK_NUMPAD0;vk<=VK_NUMPAD9;++vk)
                    if(edge(vk))u.edit(wchar_t(L'0'+vk-VK_NUMPAD0));
                if(edge(VK_SUBTRACT))u.edit(L'-');
            }
            HKL layout=GetKeyboardLayout(GetWindowThreadProcessId(h,nullptr));
            for(int vk='0';vk<=VK_OEM_7;vk++) {
                if(!((vk>='0' && vk<='9') || (vk>='A' && vk<='Z') ||
                    (vk>=VK_OEM_1 && vk<=VK_OEM_3) || vk>=VK_OEM_4) || !edge(vk))continue;
                BYTE state[256]{};
                state[VK_SHIFT]=shift?0x80:0;
                wchar_t ch[4]{};
                if(ToUnicodeEx(vk,MapVirtualKeyExW(vk,MAPVK_VK_TO_VSC,layout),state,ch,4,4,layout)==1)
                    u.edit(ch[0]);
            }
        } else previous['F']=previous['L']=false;
    }
    void poll(Controls& u,HWND h,const Layout& layout,int w,int height) {
        RECT r{};
        if(!h || h!=GetForegroundWindow() || !GetClientRect(h,&r) || !r.right || !r.bottom) {
            reset(u);return;
        }
        bool relay=routed.load(std::memory_order_relaxed);
        drain(u,layout,w,height,r.right,r.bottom);
        if(!relay)fallback(u,h);
        CURSORINFO ci{};ci.cbSize=sizeof(ci);
        POINT pt{};
        if(GetCursorInfo(&ci) && (ci.flags&CURSOR_SHOWING) && GetCursorPos(&pt) && ScreenToClient(h,&pt)) {
            int x=layout.localX(scaled(pt.x,r.right,w)),y=layout.localY(scaled(pt.y,r.bottom,height));
            bool pressed=(GetAsyncKeyState(VK_LBUTTON)&0x8000)!=0;
            // Physical state can lead the window queue by a frame. Freeze the
            // preview first, then cancel a lost release without committing it.
            if(relay && held && !pressed) {
                if(missingUp) {u.cancelPointer();held=false;}
                missingUp=true;
                return;
            }
            missingUp=false;
            if(!ready && !relay) held=pressed;
            if(mouseX!=x || mouseY!=y || (!relay && pressed!=held)) {
                bool change=!relay && pressed!=held;
                u.pointer(x,y,change && pressed,change && !pressed);
                mouseX=x;mouseY=y;
                if(!relay)held=pressed;
            }
        } else {u.cancelPointer();held=false;mouseX=mouseY=-1;}
        ready=true;
    }
};
} // namespace ui
