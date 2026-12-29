#pragma once
#include "ui_theme.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <windows.h>

namespace ui {

inline constexpr int width=960, height=648;

struct Rect {
    int x, y, w, h;
    bool contains(int px,int py) const { return px>=x && px<x+w && py>=y && py<y+h; }
    Rect inset(int n) const { return {x+n,y+n,w-2*n,h-2*n}; }
};

struct Layout {
    int x,y,w,h;
    float scale;
    int localX(int px) const { return px<x?-1:(px-x)*width/w; }
    int localY(int py) const { return py<y?-1:(py-y)*height/h; }
};

inline Layout fit(int w,int h,int dpi) {
    float available=std::min(float(w-16)/width,float(h-16)/height);
    float desired=std::max(float(dpi)/96.f,float(std::min(h,w))/1080.f);
    float scale=std::min({available,desired,2.f});
    // Quantize to 1/8 increments, with a single raster grid shared by input and paint.
    scale=std::max(0.5f,std::floor(scale*8)/8);
    int tw=int(width*scale), th=int(height*scale);
    return {(w-tw)/2,(h-th)/2,tw,th,scale};
}

inline uint32_t mix(uint32_t a,uint32_t b,float amount) {
    uint32_t t=uint32_t(std::clamp(amount*256,0.f,256.f));
    auto ch=[&](int n){return ((((a>>n)&255)*(256-t)+((b>>n)&255)*t)>>8)<<n;};
    return ch(16)|ch(8)|ch(0);
}

enum Font { Small, Tag, Body, Medium, Heading, Title, Metric, NumFonts };

struct Canvas {
    HDC dc{};
    HBITMAP bmp{}, old{};
    uint32_t* data{};
    HFONT fonts[NumFonts]{};
    int w{},h{};
    float s=1;
    // A rendering fixture can reject strings that need fitting or would clip.
#ifdef TURBO_UI_TEST
    unsigned shrunk=0, overflow=0;
#endif

    void release() {
        if (dc && old) SelectObject(dc,old);
        if (dc) DeleteDC(dc);
        if (bmp) DeleteObject(bmp);
        for (HFONT f:fonts) if (f) DeleteObject(f);
        *this={};
    }

    int p(float x) const {return int(x*s+0.5f);}
    bool init(float scale,int logicalWidth=width,int logicalHeight=height) {
        if (dc && s==scale && w==p(logicalWidth) && h==p(logicalHeight)) return true;
        release();
        s=scale;
        w=p(logicalWidth); h=p(logicalHeight);
        dc=CreateCompatibleDC(nullptr);
        if (!dc) { release(); return false; }
        BITMAPINFO info{};
        info.bmiHeader={sizeof(BITMAPINFOHEADER),w,-h,1,32,BI_RGB,0,0,0,0,0};
        bmp=CreateDIBSection(dc,&info,DIB_RGB_COLORS,reinterpret_cast<void**>(&data),nullptr,0);
        if (!bmp || !data) { release(); return false; }
        old=(HBITMAP)SelectObject(dc,bmp);
        if (!old) { release(); return false; }
        SetBkMode(dc,TRANSPARENT);
        constexpr int sizes[]={13,13,15,16,20,27,36};
        for (int i=0;i<NumFonts;i++) {
            bool bold=i!=Small && i!=Body;
            fonts[i]=CreateFontW(-p(sizes[i]),0,0,0,bold?FW_SEMIBOLD:FW_NORMAL,FALSE,FALSE,FALSE,
                DEFAULT_CHARSET,OUT_TT_PRECIS,CLIP_DEFAULT_PRECIS,ANTIALIASED_QUALITY,
                DEFAULT_PITCH|FF_SWISS,bold?L"Segoe UI Semibold":L"Segoe UI");
            if (!fonts[i]) {release();return false;}
        }
        return true;
    }

    // DIB is opaque within the menu. Only the four outer corners need alpha.
    void cornerAlpha(uint32_t* row,int y) const {
        int r=p(16), j=std::min(y,h-1-y);
        if (j>=r) return;
        for (int x=0;x<r;x++) {
            float a=r-(x+0.5f), b=r-(j+0.5f);
            uint32_t mask=0xFFFFFFu | (uint32_t(std::clamp(r+0.5f-std::sqrt(a*a+b*b),0.f,1.f)*255)<<24);
            row[x]&=mask; row[w-1-x]&=mask;
        }
    }
    void copy(void* dst,int pitch) const {
        for(int y=0;y<h;++y) {
            auto* __restrict row=reinterpret_cast<uint32_t*>(static_cast<char*>(dst)+pitch*y);
            const uint32_t* __restrict from=data+y*w;
            for(int x=0;x<w;++x) row[x]=from[x]|0xFF000000u;
            cornerAlpha(row,y);
        }
    }

    void box(Rect r,uint32_t color,float radius=0) {
        int x=p(r.x),y=p(r.y),x1=p(r.x+r.w),y1=p(r.y+r.h);
        if (x<0||y<0||x1>w||y1>h||x1<=x||y1<=y) return;
        int rad=std::min({p(radius),(x1-x)/2,(y1-y)/2});
        for(int j=y;j<y1;j++) {
            auto* row=data+j*w;
            int corner=rad-std::min(j-y,y1-1-j);
            int pad=0;
            if (corner>0) {
                float edge=rad-std::sqrt(rad*rad-(corner-.5f)*(corner-.5f));
                pad=int(std::ceil(edge));
                if(pad) {
                    auto i=x+pad-1,k=x1-pad;
                    row[i]=mix(row[i],color,pad-edge);
                    row[k]=mix(row[k],color,pad-edge);
                }
            }
            std::fill(row+x+pad,row+x1-pad,color);
        }
    }
    void panelBox(Rect r,uint32_t c,uint32_t stroke=line,int radius=12) {
        box(r,stroke,radius); box(r.inset(1),c,radius-1);
    }

    void segment(float ax,float ay,float bx,float by,uint32_t c,float weight=1.7f) {
        ax*=s; ay*=s; bx*=s; by*=s;
        float dx=bx-ax,dy=by-ay, inv=1.f/std::max(.0001f,dx*dx+dy*dy);
        float radius=weight*s*.5f+.5f;
        int x0=std::max(0,int(std::min(ax,bx)-radius)),x1=std::min(w,int(std::max(ax,bx)+radius+1));
        int y0=std::max(0,int(std::min(ay,by)-radius)),y1=std::min(h,int(std::max(ay,by)+radius+1));
        for(int y=y0;y<y1;++y) for(int x=x0;x<x1;++x) {
            float a=x+.5f-ax,b=y+.5f-ay, t=std::clamp((a*dx+b*dy)*inv,0.f,1.f);
            a-=dx*t; b-=dy*t;
            float k=radius-std::sqrt(a*a+b*b);
            if(k>0) data[y*w+x]=mix(data[y*w+x],c,k);
        }
    }
    void dot(int x,int y,int r,uint32_t c) {box({x-r,y-r,2*r,2*r},c,float(r));}

    // No CPU readback of glyphs. Flush at page boundaries before reusing the DIB.
    void label(Rect r, const wchar_t* str, Font font=Body,uint32_t color=text,UINT align=DT_LEFT,bool wrap=false) {
        if (!str || !*str) return;
        RECT rc{p(r.x),p(r.y),p(r.x+r.w),p(r.y+r.h)};
        auto prev=SelectObject(dc,fonts[font]);
        SetTextColor(dc,rgb(color));
        UINT flags=DT_NOPREFIX|align|(wrap?DT_WORDBREAK:DT_SINGLELINE|DT_VCENTER);
        if (!wrap) {
            SIZE sz{};
            GetTextExtentPoint32W(dc,str,int(wcslen(str)),&sz);
            if (sz.cx>rc.right-rc.left && font!=Small && font!=Tag) {
                SelectObject(dc,fonts[font==Body?Small:Tag]);
#ifdef TURBO_UI_TEST
                ++shrunk;
#endif
            }
        }
#ifdef TURBO_UI_TEST
        RECT measured=rc;
        DrawTextW(dc,str,-1,&measured,flags|DT_CALCRECT);
        if(measured.right>rc.right || measured.bottom>rc.bottom) {
            if (overflow++<12) {
                char utf8[768]{};
                WideCharToMultiByte(CP_UTF8,0,str,-1,utf8,sizeof(utf8),nullptr,nullptr);
                std::printf("overflow [%d,%d] %dx%d / %ldx%ld @%.3f: %s\n",
                    r.x,r.y,r.w,r.h,measured.right-measured.left,measured.bottom-measured.top,double(s),utf8);
            }
        }
#endif
        DrawTextW(dc,str,-1,&rc,flags);
        SelectObject(dc,prev);
    }
};

enum class Icon { Home, Layers, Screen, Chip, Rocket, Network, Tune, Search, Cross, Prev, Next,
                  Check, Download, Upload, Undo, Arrow, Bolt, Sound, Pause, Clock, Pulse, Cube, Code };
inline void icon(Canvas& c, Icon i,int x,int y,uint32_t color) {
    auto d=[&](int a,int b,int m,int n){c.segment(x+a,y+b,x+m,y+n,color);};
    auto path=[&](std::initializer_list<POINT> points) {
        auto it=points.begin();
        for(auto prev=it++;it!=points.end();prev=it++) d(prev->x,prev->y,it->x,it->y);
    };
    switch(i) {
    case Icon::Home:
        for(int a:{1,11}) for(int b:{1,11}) c.box({x+a,y+b,7,7},color,2);
        break;
    case Icon::Layers:
        path({{1,6},{10,1},{19,6},{10,11},{1,6}});
        path({{1,10},{10,15},{19,10}}); path({{1,14},{10,19},{19,14}});break;
    case Icon::Screen:
        path({{2,3},{18,3},{18,15},{2,15},{2,3}});d(10,15,10,18);d(6,18,14,18);break;
    case Icon::Chip:
        path({{4,4},{16,4},{16,16},{4,16},{4,4}});
        for(int a:{7,13}){d(1,a,4,a);d(16,a,19,a);d(a,1,a,4);d(a,16,a,19);}
        c.box({x+8,y+8,4,4},color);break;
    case Icon::Rocket:
        path({{6,10},{12,3},{18,2},{17,8},{10,14},{6,10},{2,10},{6,6},{9,6}});
        path({{10,14},{10,18},{14,14},{14,11}}); d(3,17,6,14);c.dot(x+13,y+7,1,color);break;
    case Icon::Network:
        path({{3,15},{10,4},{17,15},{3,15}});
        c.dot(x+3,y+15,3,color);c.dot(x+10,y+4,3,color);c.dot(x+17,y+15,3,color);break;
    case Icon::Tune:
        for(int a:{4,10,16}) {d(2,a,18,a);c.dot(x+(a==10?14:6),y+a,3,color);} break;
    case Icon::Search: case Icon::Clock: {
        int mid=i==Icon::Search?8:10, radius=mid-1;
        for(int j=0;j<24;j++) {
            const float t=j*.2618f;
            c.segment(x+mid+radius*std::cos(t),y+mid+radius*std::sin(t),
                      x+mid+radius*std::cos(t+.2618f),y+mid+radius*std::sin(t+.2618f),color);
        }
        if(i==Icon::Search)d(13,13,19,19);else path({{10,5},{10,10},{13,12}});break;
    }
    case Icon::Cross:d(4,4,16,16);d(4,16,16,4);break;
    case Icon::Prev:path({{13,4},{7,10},{13,16}});break;
    case Icon::Next:path({{7,4},{13,10},{7,16}});break;
    case Icon::Check:path({{3,10},{8,15},{17,5}});break;
    case Icon::Download:case Icon::Upload:{
        bool up=i==Icon::Upload;
        d(10,2,10,13);d(5,up?7:8,10,up?2:13);d(15,up?7:8,10,up?2:13);
        path({{2,13},{2,18},{18,18},{18,13}});break;
    }
    case Icon::Undo:path({{2,4},{2,10},{8,10}});path({{2,10},{7,4},{14,4},{18,8},{18,13},{14,17},{7,17}});break;
    case Icon::Arrow:d(3,10,17,10);path({{11,4},{17,10},{11,16}});break;
    case Icon::Bolt:path({{11,1},{3,12},{9,12},{8,19},{17,8},{11,8},{11,1}});break;
    case Icon::Sound:path({{2,7},{6,7},{11,3},{11,17},{6,13},{2,13},{2,7}});path({{15,6},{18,10},{15,14}});break;
    case Icon::Pause:d(6,4,6,16);d(14,4,14,16);break;
    case Icon::Pulse:path({{1,11},{5,11},{8,3},{12,17},{15,9},{19,9}});break;
    case Icon::Code:
        path({{6,5},{1,10},{6,15}});d(8,18,12,2);path({{14,5},{19,10},{14,15}});break;
    case Icon::Cube:path({{2,6},{10,1},{18,6},{18,14},{10,19},{2,14},{2,6},{10,11},{18,6}});d(10,11,10,19);break;
    }
}

// A joined pair of slanted G/T strokes, drawn on the same grid as the icons.
inline void mark(Canvas& c,int x,int y) {
    auto d=[&](int a,int b,int m,int n,uint32_t color){
        c.segment(x+a,y+b,x+m,y+n,color,4.7f);
    };
    d(17,3,9,3,accent); d(9,3,2,15,accent); d(2,15,4,19,accent);
    d(4,19,14,19,accent); d(14,19,18,11,accent); d(18,11,12,11,accent);
    d(24,3,38,3,text); d(31,3,23,19,text);
}

} // namespace ui
